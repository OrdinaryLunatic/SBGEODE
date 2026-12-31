"""Exercise the linked client, TSR, DMA, UART and COMMAND.COM environment in Unicorn."""
import sys
from pathlib import Path

from unicorn import UC_HOOK_CODE, UC_HOOK_INSN
from unicorn.x86_const import UC_X86_INS_OUT
from irq_delivery import IRQDriver, LINES
from opl_runtime import AX, BUF, Driver, IP, SP, STACK, STOP, words


class Resident(IRQDriver):
    def __init__(self, path, irq=5):
        super().__init__(path, irq)
        self.put(self.opt['K'], 48000)
        self.u.mem_write(self.s['MAIN_CPrintf'], b'\xc3')

    def inp(self, u, port, size, data):
        if port in (0x3fd, 0x2fd):
            return getattr(self, 'line_state', 0x60)  # THRE and TEMT
        return super().inp(u, port, size, data)

    def state(self):
        return (self.guard, self.get('SBEMU_IRQ'), self.get('SBEMU_DMA'),
                self.get('SBEMU_HDMA'), bytes(self.u.mem_read(self.s['VDMA_VMask'], 8)),
                self.hd.copy(), self.qpi.copy(), self.get('midi_iobase'))


def shared_pcm(a, mode, ch):
    # A 16-bit DSP block of 288 samples needs 576 byte transfers on low DMA.
    page = {0: 0x87, 1: 0x83, 3: 0x82}[ch]
    address, count = 2*ch, 2*ch+1
    a.change(D=ch, H=ch)
    assert a.mixer(0x81) == 1 << ch
    for port, value in [(11, 0x48 | ch), (12, 0), (address, 0), (address, 0x40),
                        (page, 0xe), (12, 0), (count, 0x3f), (count, 2)]:
        a.io(mode, port, value)
    assert a.call('VDMA_GetAddress', ch) == 0xe4000
    assert a.call('VDMA_GetCounter', ch) == 576
    for value in (0x41, 0xbb, 0x80, 0xd1, 0xb0, 0x10, 0x1f, 1):
        a.io(mode, 0x22c, value)
    a.period(5, 2)
    assert a.call('VDMA_GetIndex', ch) == 576 and not a.get('SBEMU_Started')


def dma(path):
    a = Resident(path)
    pairs = [(d, h) for d in (0, 1, 3) for h in (d, 5, 6, 7)]
    for old in pairs:
        for new in pairs:
            for d, h in (old, new):
                a.change(D=d, H=h)
                assert (a.get('SBEMU_DMA'), a.get('SBEMU_HDMA')) == (d, h)
                assert (a.call('SBEMU_GetDMA') & 255, a.call('SBEMU_GetHDMA') & 255) == (d, h)
                assert a.u.mem_read(a.s['VDMA_VMask'], 8) == bytes(i in (d, h) for i in range(8))
    for bad in [dict(D=2), dict(H=4), dict(H=8), dict(H=1, D=3)]:
        before = a.state()
        a.change(fail=True, **bad)
        assert a.state() == before
    for mode in ('RM', 'PM'):
        a = Resident(path)
        a.mode(mode, int(mode == 'RM'))
        assert a.call('HDPMIPT_Install_IOPortTrap', 0x87, 0x87, a.s['MAIN_VDMA_IODT']+8*19,
                      1, a.s['MAIN_VDMA_IOPT_PM3'])
        for ch in (0, 3, 1):
            shared_pcm(a, mode, ch)
        a.change(H=5)
        assert a.mixer(0x81) == 0x22
        for bits in (8, 16):
            a.pcm(5, bits, False)
    print('PASS 144 DMA transitions, invalid pairs, shared to separate, RM/PM 8/16-bit PCM')


def conflicts(path):
    for physical in LINES:
        irq = 7 if physical == 5 else 5
        a = Resident(path, irq)
        a.put(a.s['aui']+172, physical)
        for bad in (physical, 2, 261):
            before = a.state()
            a.ports.clear()
            a.change(fail=True, I=bad, D=3, A=0x240, MCOM=0x3f8)
            assert not a.ports and a.state() == before
            a.check_line(irq)
        a.io('PM', 0x22c, 0xf2)
        a.period(irq, 1)
    print('PASS IRQ 5/7/9 conflict rejected before port changes, original IRQ still delivered')


# Keep mock DOS segments above the linked image, including the FIFO16 build.
ENV = 0xeb000
OLD = b'BLASTER=A220 I5 D1 T6 H5 P330'
DEFAULT = b'PATH=C:\\DOS\0' + OLD + b'\0\0'


class Client(Driver):
    """Run a second executable with a simulated PSP and bridge AMIS to the resident."""
    def __init__(self, path, resident, env=DEFAULT, capacity=512, fail_read=False):
        super().__init__(path)
        self.resident = resident
        self.result = None
        self.trace = []
        self.fail_read = fail_read
        self.capacity = capacity
        assert len(env) <= capacity and capacity % 16 == 0
        self.put(0xea016, 0xea00)  # self-parented command interpreter
        self.put(0xea02c, ENV >> 4)
        self.put(ENV-13, capacity >> 4)
        self.u.mem_write(ENV, env)
        self.u.mem_write(0xe5000, b'Crazii  SBEMU   Sound Blaster emulation on AC97\0')
        for key, value in [('DPMI_Init', 0), ('QEMM_GetVersion', 0x703), ('HDPMIPT_Detect', 1),
                           ('__main', 0), ('MAIN_CPrintf', 0), ('putchar', 0), ('getenv', 0),
                           ('printf', 0), ('puts', 0), ('fputc', 0)]:
            if key in self.s:
                self.u.mem_write(self.s[key], b'\xb8'+words(value)+b'\xc3')
        p = self.s['__dpmi_simulate_real_mode_interrupt']
        self.u.mem_write(p, b'\xc3')
        self.u.hook_add(UC_HOOK_CODE, self.host, None, p, p)
        p = self.s['exit']
        self.u.hook_add(UC_HOOK_CODE, self.leave, None, p, p)
        self.u.hook_add(UC_HOOK_INSN, self.unexpected_out, None, 1, 0, UC_X86_INS_OUT)

    def unexpected_out(self, u, port, size, value, data):
        raise AssertionError(f'foreground client wrote to port {port:x}')

    def leave(self, u, p, size, data):
        self.result = self.get(self.reg(SP)+4)
        u.emu_stop()

    def host(self, u, p, size, data):
        sp = self.reg(SP)
        vector, r = self.get(sp+4, 1), self.get(sp+8)
        self.set(AX, 0)
        if vector == 0x21:
            assert self.get(r+29, 1) == 0x62
            self.trace.append('env')
            self.put(r+16, 0xea00)
            return
        assert vector == 0x2d and self.get(r+29, 1) == 1
        fn = self.get(r+28, 1)
        if not fn:
            self.put(r+28, 0x1ff)
            self.put(r+20, 0xe500)
            self.put(r, 0)
            return
        assert fn in (1, 2)
        self.trace.append(fn)
        if self.fail_read and self.trace == [1, 'env', 2, 1]:
            self.set(AX, 1)  # host failure without a guest carry flag
            return
        a = self.resident
        dest, length = self.get(r+16), self.get(r+24)
        assert length == 0x230
        if fn == 2:
            a.u.mem_write(BUF, bytes(u.mem_read(dest, length)))
        regs = a.s['MAIN_TSRREG']
        a.put(regs+16, BUF, 0, length, 0x100+fn, 1)
        a.call('MAIN_TSR_Interrupt')
        if fn == 1:
            u.mem_write(dest, bytes(a.u.mem_read(BUF, length)))
        self.put(r+32, a.get(regs+32, 2) & 1)

    def run(self, *args, fail=False):
        argv = ['SBGEODE.EXE', *args]
        ptrs = [BUF+128+i*80 for i in range(len(argv))]
        for p, arg in zip(ptrs, argv):
            self.u.mem_write(p, arg.encode()+b'\0')
        self.put(BUF, *ptrs, 0)
        self.set(SP, STACK-4)
        self.put(STACK-4, STOP, len(argv), BUF)
        self.u.emu_start(self.s['main'], STOP, count=1500000)
        if self.result is None and self.reg(IP) == STOP:
            # Early CLI errors return from main. Pass its result to DJGPP exit
            # as the startup code would, using the same exit hook as usual.
            self.set(SP, STACK-4)
            self.put(STACK-4, STOP, self.reg(AX))
            self.u.emu_start(self.s['exit'], STOP, count=500000)
        assert self.result is not None and bool(self.result) == fail, (args, self.result, self.trace)
        return bytes(self.u.mem_read(ENV, self.capacity))


def environment(path):
    a = Resident(path)
    a.put(a.s['aui']+172, 7)
    for args in [('/I7',), ('/I9', '/RM0', '/PM0'), ('/I9', '/A240')]:
        if '/A240' in args:
            a.failure = (6, 0x244)
        c = Client(path, a)
        assert c.run(*args, fail=True).startswith(DEFAULT)
        assert c.trace == [1, 'env', 2] and a.get('SBEMU_IRQ') == 5 and not a.failure
    c = Client(path, a, fail_read=True)
    assert c.run('/I9').startswith(DEFAULT.replace(b'I5', b'I9'))
    assert c.trace == [1, 'env', 2, 1, 1] and a.get('SBEMU_IRQ') == 9
    # A retry with the same IRQ must still repair the environment.
    c = Client(path, a, capacity=64)
    assert c.run('/I9').startswith(DEFAULT.replace(b'I5', b'I9'))
    assert c.trace == [1, 'env', 2, 1]
    tail = b'\0PATH=C:\\DOS\0\0\x01\0C:\\COMMAND.COM\0'
    c = Client(path, a, OLD.lower()+tail, 64)
    assert c.run('/P300').startswith(b'BLASTER=A220 I9 D1 T6 H5 P300'+tail)
    assert a.get(a.opt['P']) == 0x300
    c = Client(path, a, b'\0\0', 32)
    assert c.run('/T5').startswith(b'BLASTER=A220 I9 D1 P300 T4\0\0')
    tiny = b'PATH=C:\\DOS\0\0'
    c = Client(path, a, tiny, 16)
    assert c.run('/I5', fail=True).startswith(tiny) and a.get('SBEMU_IRQ') == 9
    assert c.trace == [1, 'env'] and c.result == 1
    c = Client(path, a)
    assert c.run('/VOL=90').startswith(DEFAULT) and 'env' not in c.trace
    Client(path, a).run('/T6', '/D3', '/H3')
    assert b'D3 T6 H3' in Client(path, a).run('/H3')
    assert b'D3 T6 H6' in Client(path, a).run('/H6')
    print('PASS BLASTER confirmation, rejection, retry, /P, shared DMA, type, capacity and DOS tail')


def uart(path):
    a = Resident(path)
    # DJGPP's _dos_ds selector and the four BIOS COM base words.
    a.put(a.s['_go32_info_block']+0x1a, 8)
    a.put(0x400, 0x02f803f8, 0)
    for option, base in [(9, 0), ('3F8', 0x3f8), (9, 0), (0, 0), (1, 0x3f8),
                         (2, 0x2f8), ('2F8', 0x2f8), (0, 0), (9, 0)]:
        c = Client(path, a)
        c.run('/MCOM='+str(option))
        assert c.trace == [1, 2, 1]
        assert a.get(a.opt['MCOM']) == int(str(option), 16)
        assert a.get('midi_iobase') == base
        for mode, host in [('RM', a.qpi), ('PM', a.pm_ports())]:
            assert (host & {0x330, 0x331}) == ({0x330, 0x331} if option else set())
            if option:
                a.ports.clear()
                a.io(mode, 0x330, 0xfe)
                lcr = [('in', base+3)]
                expected = lcr + [('out',base,0xfe)] if base else []
                assert a.ports == expected, (mode, option, a.ports, expected)
        if base:
            for bad in (3, 4, 5, 0xff, 0x10000, 0xffffffff):
                before = a.state()
                a.ports.clear()
                a.change(fail=True, MCOM=bad, A=0x240)
                assert a.state() == before and not a.ports
            a.line_state = 0x20
            a.change(fail=True, MCOM=9, P=0x300)
            assert a.get('midi_iobase') == base and not a.ports
            a.line_state = 0x60
            a.failure = (6, 0x300)
            a.change(fail=True, MCOM=9, P=0x300)
            assert a.get('midi_iobase') == base and not a.ports
    print('PASS /MCOM interface only, off, COM bases, rejection, trap rollback and RM/PM UART writes')


def serial_recovery(path):
    from opl_midi import Mixer

    class UART(Resident):
        def __init__(self):
            self.lcr = 3
            self.sent = bytearray()
            self.active = False
            super().__init__(path)

        def inp(self, u, port, size, data):
            if self.active and port == 0x3fb:
                return self.lcr
            return super().inp(u, port, size, data)

        def out(self, u, port, size, value, data):
            if self.active and port == 0x3f8:
                assert not (self.lcr & 0x80) and self.line_state == 0x60
                self.sent.append(value & 255)
            super().out(u, port, size, value, data)

    for mode in ('RM', 'PM'):
        a = UART()
        a.change(MCOM=0x3f8)
        a.active = True
        a.line_state = 0x60
        msg = b'\x90\x3c\x41\x80\x3c\x00'
        for b in msg[:-1]:
            assert a.io(mode, 0x330, b) == b
        a.line_state = 0
        assert a.io(mode, 0x330, msg[-1]) == msg[-1]
        assert a.sent == msg[:-1]
        a.change(fail=True, MCOM=9)
        for a.line_state, a.lcr in ((0, 3), (255, 3), (0x60, 0x83)):
            a.call('ser_service')
            assert a.sent == msg[:-1] and Mixer.query(a, 0x44) == 1
        a.lcr = 3
        a.call('ser_service')
        assert a.sent == msg and Mixer.query(a, 0x44) == 0
        a.line_state = 0
        packet = bytes([0xf0, 0x7d, 1, 0xf8, 2, 0xf7])
        for b in packet:
            assert a.io(mode, 0x330, b) == b
        assert a.io(mode, 0x331) & 0x40
        a.line_state = 0x60
        for _ in packet:
            a.call('ser_service')
        assert not (a.io(mode, 0x331) & 0x40)
        assert a.sent == msg + packet and Mixer.query(a, 0x43) == 0
        a = UART()
        # A clock can split two running-status Note Off data bytes. Even if
        # the client ignores BUSY and loses that clock at capacity, preserve
        # the final velocity when room becomes available.
        a.change(MCOM=0x3f8)
        a.active = True
        a.line_state = 0
        packet = b'\xf8' * 4089 + b'\x90\x3c\x41\x80\x3d\x00\x3c'
        for b in packet:
            a.io(mode, 0x330, b)
        a.io(mode, 0x330, 0xf8)
        assert Mixer.query(a, 0x43) == 1 and Mixer.query(a, 0x44) == 4096
        a.line_state = 0x60
        a.call('ser_service')
        a.io(mode, 0x330, 0)
        for _ in range(2049):
            a.call('ser_service')
        assert a.sent == packet + b'\0'
        assert Mixer.query(a, 0x43) == 1 and Mixer.query(a, 0x44) == 0
        a = UART()
        a.change(DBG=0x3f8, MDBG=2, MCOM=9)
        a.active = True
        a.line_state, a.lcr = 0x60, 0x83
        for b in msg:
            a.io(mode, 0x330, b)
        assert not a.sent and Mixer.query(a, 0x4c) == 18
        a.lcr = 3
        for _ in range(18):
            a.call('ser_service')
        assert a.sent == b'90 3c 41 80 3c 00 ' and Mixer.query(a, 0x4c) == 0
    print('PASS RM/PM serial BUSY, Note Off, SysEx, DLAB and debug recovery')


if __name__ == '__main__':
    path = Path(sys.argv[1])
    dma(path)
    conflicts(path)
    environment(path)
    uart(path)
    serial_recovery(path)
