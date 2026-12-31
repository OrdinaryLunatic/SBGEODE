"""Exercise SB16 virtual IRQs in a linked DJGPP build using Unicorn.

Run the driver's mixer, DSP, DMA, audio ISR, virtual PIC and resident controls.
Stop at the DPMI real-mode dispatch request or at the protected-mode INT, then
simulate the game's ACK and EOIs through the guest's actual I/O traps. No DOS
installation, hardware timing, or physical port access is involved.
"""
import struct
import sys
from pathlib import Path

from unicorn import UC_HOOK_CODE, UC_HOOK_INSN
from unicorn.x86_const import UC_X86_REG_EBX as BX, UC_X86_INS_IN, UC_X86_INS_OUT
from opl_runtime import Driver, STACK, STOP, AX, CX, DX, SI, FLAGS, IP, SP, CW, words

# Mixer 80h, vector, master/slave in-service registers.
LINES = {5: (2, 0x0d, (32, 0)), 7: (4, 0x0f, (128, 0)), 9: (1, 0x71, (4, 2))}
MODES = [('RM', 0), ('RM', 1), ('PM', 0), ('PM', 1)]
PIC = {0x20, 0x21, 0xa0, 0xa1}
GUARD = 0x900  # Below the flat EXE image. 16000h overlaps GEODE_stop.


class IRQDriver(Driver):
    def __init__(self, path, irq):
        super().__init__(path)
        self.masks = {0x21: 0x98, 0xa1: 0x56}
        self.ports = []
        self.route = []
        self.guard = None
        self.target = None
        self.context = self.s['MAIN_IntContext']
        self.u.hook_add(UC_HOOK_INSN, self.inp, None, 1, 0, UC_X86_INS_IN)
        self.u.hook_add(UC_HOOK_INSN, self.out, None, 1, 0, UC_X86_INS_OUT)

        # Host memory and interrupt-vector services. The driver still owns
        # IRQGUARD installation, interrupt masking and the HDPMI route cache.
        for name, result in [('XMS_AllocUMB', GUARD >> 4), ('pds_delay_10us', 0),
                             ('DPMI_InstallRealModeISR_Direct', 0),
                             ('DPMI_UninstallRealModeISR_Direct', 0),
                             ('__dpmi_simulate_real_mode_interrupt', 0)]:
            p = self.s[name]
            self.u.mem_write(p, b'\xb8'+words(result)+b'\xc3')
            if 'RealModeISR' in name or name.startswith('__dpmi'):
                self.u.hook_add(UC_HOOK_CODE, self.host, name, p, p)
        for name in ('GetIRQRoutedHandler', 'InstallIRQRoutedHandler', 'LockIRQRouting'):
            p = self.s['HDPMIPT_'+name]
            p += bytes(self.u.mem_read(p, 400)).index(b'\xff\x1d'+words(self.s['HDPMIPT_Entry']))
            self.u.hook_add(UC_HOOK_CODE, self.routing, None, p, p)

        self.call('VIRQ_Init')
        self.boot(0)
        # boot() already installs RM DMA, PM DMA ports 0..15 and SB ports.
        for start, end, index, count, handle in [
                (0x81, 0x83, 16, 3, 'VDMA_IOPT_PM2'),
                (0xc0, 0xde, 20, 16, 'VHDMA_IOPT_PM1'),
                (0x89, 0x8b, 36, 3, 'VHDMA_IOPT_PM2'),
                (0x20, 0x21, 0, 2, 'VIRQ_IOPT_PM1'),
                (0xa0, 0xa1, 2, 2, 'VIRQ_IOPT_PM2')]:
            table = 'MAIN_VIRQ_IODT' if handle.startswith('VIRQ') else 'MAIN_VDMA_IODT'
            assert self.call('HDPMIPT_Install_IOPortTrap', start, end,
                             self.s[table]+8*index, count, self.s['MAIN_'+handle])
        for ch in (1, 5):
            self.call('VDMA_Virtualize', ch, 1)
        self.put(self.s['aui']+172, 11)  # physical card_irq
        for key, val in dict(I=irq, T=6, D=1, H=5).items():
            self.put(self.opt[key], val)
        self.call('SBEMU_Init', irq, 1, 5, 0x405, 1, self.s['MAIN_SbemuExtFun'])
        assert self.call('IRQGUARD_Install', irq)
        self.mode('PM', 1)

    def inp(self, u, port, size, _):
        self.ports.append(('in', port))
        return self.masks.get(port, 0)

    def out(self, u, port, size, value, _):
        self.ports.append(('out', port, value))
        if port in self.masks:
            self.masks[port] = value

    def host(self, u, p, size, name):
        arg = self.get(self.reg(SP)+4) & 255
        if name.startswith('__dpmi'):
            self.target = ('RM', arg)
            self.set(AX, 0)
            self.set(IP, p+5)  # resume at the stub's RET
            u.emu_stop()
        elif name == 'DPMI_InstallRealModeISR_Direct':
            self.guard = arg
            handle = self.get(self.reg(SP)+16)
            u.mem_write(handle+6, struct.pack('<HH', 0x100+arg, 0x1234))
        else:
            self.guard = None

    def routing(self, u, p, size, _):
        cmd, irq = self.reg(AX), self.reg(SI)
        if cmd == 13:
            self.route.append(('get', irq))
            self.set(CX, 8)
            self.set(DX, 0x44000+irq)
            self.set(BX, 0x23450000+irq)
        elif cmd == 11:
            self.route.append(('set', irq, self.reg(CX), self.reg(DX), self.reg(BX)))
        else:
            assert cmd == 14  # lock or unlock
        self.set(FLAGS, self.reg(FLAGS) & ~1)
        self.set(IP, p+size)

    def interrupt(self, u, vector, data):
        if bytes(u.mem_read(self.reg(IP)-2, 2)) != bytes([0xcd, vector]):
            return super().interrupt(u, vector, data)
        self.target = ('PM', vector)
        u.emu_stop()

    def mode(self, client, virq):
        self.client = client
        self.dispatch = 'RM' if client == 'RM' or virq else 'PM'
        self.put(self.context+8, 0x20000 if client == 'RM' else 0)
        if self.get(self.opt['VIRQ']) != virq:
            self.change(VIRQ=virq)
        assert self.get('VIRQ_RealModeVector') == virq

    def mixer(self, index, value=None):
        self.io(self.client, 0x224, index)
        return self.io(self.client, 0x225, value)

    def check_line(self, irq):
        mask, vector, _ = LINES[irq]
        assert self.guard == vector and self.get('IRQGUARD_IRQ', 1) == irq
        assert self.mixer(0x80) == mask and self.mixer(0x81) == 0x22
        assert self.call('SBEMU_GetIRQ') & 255 == irq

    def guest(self, irq, status):
        mode = self.dispatch

        def isr(port):
            self.io(mode, port, 0x0b)
            return self.io(mode, port)

        _, vector, (master, slave) = LINES[irq]
        assert self.target == (mode, vector), (irq, self.target)
        assert PIC <= self.qpi and PIC <= self.pm_ports()
        assert self.get('VIRQ_Irq') == irq and self.get(GUARD+4, 1) == 1
        assert self.masks == {0x21: 255, 0xa1: 255}
        n = len(self.ports)
        assert (isr(0x20), isr(0xa0)) == (master, slave)
        self.io(mode, 0x224, 0x82)
        assert self.io(mode, 0x225) & 3 == status
        self.io(mode, 0x22e if status == 1 else 0x22f)
        assert self.io(mode, 0x225) & 3 == 0
        if slave:
            self.io(mode, 0xa0, 0x20)
            assert (isr(0x20), isr(0xa0)) == (master, 0)
        self.io(mode, 0x20, 0x20)
        assert (isr(0x20), isr(0xa0)) == (0, 0)
        assert len(self.ports) == n  # no EOI escaped to the host PIC

    def period(self, irq, status):
        # Pause the driver at dispatch. Use a separate stack for nested I/O
        # through Driver.io(), then resume with the interrupted CPU context.
        self.route.clear()
        self.ports.clear()
        self.target = None
        old = self.get('MAIN_VirtualIRQCount')
        masks = self.masks.copy()
        sp = STACK-0x10000
        self.put(sp, STOP)
        self.set(SP, sp)
        self.u.emu_start(self.s['MAIN_Interrupt.part.0'], STOP, count=1000000)
        if status:
            assert self.target, (irq, self.client, self.dispatch)
            ctx = self.u.context_save()
            self.guest(irq, status)
            self.u.context_restore(ctx)
            self.target = None
            self.u.emu_start(self.reg(IP), STOP, count=1000000)
            assert self.route == [('get', irq), ('set', irq, 0, 0, 0),
                                  ('set', irq, 8, 0x44000+irq, 0x23450000+irq)]
        else:
            assert not self.route and not any(p in PIC for _, p, *_ in self.ports)
        assert not self.target and self.reg(IP) == STOP and self.reg(CW) == 0x27f
        assert self.get('MAIN_VirtualIRQCount') == old+bool(status)
        assert self.masks == masks and self.get('VIRQ_Irq') == 0xffffffff
        assert not PIC & self.qpi and not self.get(GUARD+4, 1)

    def begin_pcm(self, bits, auto):
        mode = self.client
        high = bits == 16
        ch = 5 if high else 1
        n = 288  # one 6 ms period of mono PCM at 48 kHz
        length = n*(bits//8)
        # Keep guest DMA clear of the linked TSR dispatch code at 24000h.
        base = 0xe4000
        self.u.mem_write(base, bytes(length))
        ctrl, ff, addr, cnt, page = ((0xd6, 0xd8, 0xc4, 0xc6, 0x8b) if high
                                     else (11, 12, 2, 3, 0x83))
        ad = (base//(bits//8)) & 65535
        for port, val in [(ctrl, 0x59 if auto else 0x49), (ff, 0), (addr, ad & 255),
                          (addr, ad >> 8), (page, base >> 16), (ff, 0),
                          (cnt, (n-1) & 255), (cnt, (n-1) >> 8)]:
            self.io(mode, port, val)
        assert self.call('VDMA_GetAddress', ch) == base
        assert self.call('VDMA_GetCounter', ch) == length
        assert self.call('VDMA_GetAuto', ch) == (16 if auto else 0)
        cmd = (0xb0 if high else 0xc0)+(6 if auto else 0)
        for val in (0x41, 0xbb, 0x80, 0xd1, cmd, 0x10 if high else 0, (n-1) & 255, (n-1) >> 8):
            self.io(mode, 0x22c, val)
        assert self.call('SBEMU_GetBits') == bits
        assert self.call('SBEMU_GetSampleBytes') == length
        return ch, length

    def pcm(self, irq, bits, auto):
        ch, length = self.begin_pcm(bits, auto)
        for _ in range(3 if auto else 1):
            self.period(irq, bits//8)
            assert self.call('VDMA_GetIndex', ch) == (0 if auto else length)
            assert self.call('VDMA_GetCounter', ch) == (length if auto else 65536*(bits//8))
            assert bool(self.get('SBEMU_Started')) == auto
        if not auto:
            self.period(irq, 0)


def matrix(path):
    for irq in LINES:
        for client, virq in MODES:
            a = IRQDriver(path, irq)
            a.mode(client, virq)
            a.check_line(irq)
            a.mixer(0x80, 2 if irq == 9 else 1)
            a.check_line(irq)
            a.mixer(0, 1)
            a.check_line(irq)
            for cmd in (0xf2, 0xf3):
                a.io(client, 0x22c, cmd)
                assert a.call('SBEMU_IRQTriggered')
                a.period(irq, cmd-0xf1)
                assert not a.call('SBEMU_IRQTriggered')
            for bits in (8, 16):
                for auto in (False, True):
                    for v in (1, 0):
                        a.io(client, 0x226, v)
                    assert a.io(client, 0x22a) == 0xaa
                    a.check_line(irq)
                    a.pcm(irq, bits, auto)
            assert a.get('MAIN_VirtualIRQCount') == 10
        print(f'PASS IRQ {irq}: 40 DSP/PCM events, vector {LINES[irq][1]:02X}h, PIC and EOI')


def detection_wait(path):
    """F2/F3 and tiny DMA must not acknowledge BM0 or deliver the IRQ here."""
    class Detection(IRQDriver):
        def inp(self, u, port, size, data):
            if 0x6000 <= port < 0x6080:
                assert port == 0x6012 and size == 2
                self.reads += 1
                return 4 if self.reads == self.ready else self.idle
            return super().inp(u, port, size, data)

    for client, route in MODES:
        a = Detection(path, 9)
        a.mode(client, route)
        card = 0x1a0000
        h = a.s['aui']+164
        assert not a.get('MAIN_SbemuExtFun')
        a.put(a.s['MAIN_SbemuExtFun'], a.s['aui'])
        delay = a.s['pds_delay_10us']
        waits = []
        def pit(u, p, size, _):
            waits.append(a.get(a.reg(SP)+4))
        a.u.hook_add(UC_HOOK_CODE, pit, None, delay, delay)
        for ready, idle in [(1, 0), (2, 3), (1000, 8), (1001, 0), (0, 65535)]:
            a.put(h, a.s['GEODE_sndcard_info'], card)
            a.put(card, 0x6000)
            a.put(card+40, 1)
            a.ready, a.idle = ready, idle
            for cmd in (0xf2, 0xf3):
                waits.clear()
                a.reads = 0
                a.io(client, 0x22c, cmd)
                assert a.reads == min(ready or 1001, 1000)
                assert waits == [5]*min((ready or 1001)-1, 1000), waits[:5]
                assert a.call('SBEMU_IRQTriggered')
                a.put(h, 0, 0)
                a.period(9, cmd-0xf1)
                assert not a.call('SBEMU_IRQTriggered')
                a.put(h, a.s['GEODE_sndcard_info'], card)
        for handler, private, running, base in [
                (0, card, 1, 0x6000), (1, 0, 1, 0x6000),
                (1, card, 0, 0x6000), (1, card, 1, 0)]:
            a.put(h, handler*a.s['GEODE_sndcard_info'], private)
            a.put(card, base)
            a.put(card+40, running)
            waits.clear()
            a.reads = 0
            a.io(client, 0x22c, 0xf2)
            assert waits == [5000] and not a.reads
            a.put(h, 0, 0)
            a.period(9, 1)
        a.put(card, 0x6000)
        a.ready, a.idle = 3, 8
        for n, block in [(4, 4), (32, 32), (33, 32), (32, 33), (33, 33)]:
            for v in (1, 0):
                a.io(client, 0x226, v)
            assert a.io(client, 0x22a) == 0xaa
            for port, val in [(11, 0x49), (12, 0), (2, 0), (2, 0x40), (0x83, 2),
                              (12, 0), (3, n-1), (3, 0)]:
                a.io(client, port, val)
            assert a.call('VDMA_GetCounter', 1) == n
            a.put(h, a.s['GEODE_sndcard_info'], card)
            waits.clear()
            a.reads = 0
            for v in (0xd1, 0x40, 0xd3, 0x14, block-1):
                a.io(client, 0x22c, v)
            assert not waits and not a.reads
            a.io(client, 0x22c, 0)
            small = max(n, block) <= 32
            assert a.reads == 3*small and waits == [5, 5]*small
            a.put(h, 0, 0)
            if n == block:
                a.period(9, 1)
        print('PASS', client, route, 'BM0 detection, timeout, F2/F3, 4/32/33 bytes')


def resident(path):
    for client, virq in MODES:
        a = IRQDriver(path, 5)
        a.mode(client, virq)
        for irq in (7, 9, 5, 9, 7, 5):
            a.change(I=irq)
            a.check_line(irq)
            a.io(client, 0x22c, 0xf2)
            a.period(irq, 1)
    print('PASS 24 resident IRQ changes across real and protected mode')


def invalid(path):
    a = IRQDriver(path, 5)
    reg = a.s['SBEMU_MixerRegs']+0x80
    for mask in range(256):
        a.u.mem_write(reg, bytes([mask]))
        assert a.call('SBEMU_GetIRQ') & 255 == {1: 9, 2: 5, 4: 7}.get(mask, 255)
    for irq in (0, 2, 10, 16, 255, 261):
        a.call('SBEMU_Init', irq, 1, 5, 0x405, 1, a.s['MAIN_SbemuExtFun'])
        assert a.mixer(0x80) == 0 and a.call('SBEMU_GetIRQ') & 255 == 255
        a.io('PM', 0x22c, 0xf2)
        a.period(irq, 0)
    for irq in (0, 2, 10, 16, 255):
        a.set(AX, irq)  # DJGPP LTO passes MAIN_InvokeIRQ's argument in AL
        a.call('MAIN_InvokeIRQ')
        a.call('VIRQ_Invoke', irq, a.context+12, 0)
        assert not a.get('MAIN_VirtualIRQCount') and not a.route and not a.target
        assert not any(p in PIC for _, p, *_ in a.ports)
    print('PASS all 256 mixer masks, invalid IRQs blocked before routing and counting')


if __name__ == '__main__':
    if not __debug__ or len(sys.argv) != 2:
        raise SystemExit('python3 irq_delivery.py BUILD')
    for check in (matrix, resident, invalid, detection_wait):
        check(Path(sys.argv[1]))
