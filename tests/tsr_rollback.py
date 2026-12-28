"""Fault injection at the AMIS, QPI, HDPMI and DPMI boundaries of a linked EXE."""
from pathlib import Path
import sys
from unicorn import UC_HOOK_CODE
from opl_runtime import AX, BUF, CW, CX, DX, FLAGS, IP, SI, SP, STOP, Driver, words
from tsr_reconfigure import Resident, Client, DEFAULT, LINES

PM = (0, 0x81, 0x87, 0xc0, 0x89, 0x8f, 0x20, 0xa0)
QUERY, ADD, REMOVE = 0x1a08, 0x1a09, 0x1a0a


class Host(Resident):
    def __init__(self, path):
        self.faults = []
        self.events = []
        self.locked = True
        self.foreign_rm = set()
        self.testing = False
        super().__init__(path)
        s = self.s
        for i, port, key in [(19, 0x87, 'VDMA'), (39, 0x8f, 'VHDMA')]:
            assert self.call('HDPMIPT_Install_IOPortTrap', port, port, s['MAIN_VDMA_IODT']+8*i,
                             1, s['MAIN_'+key+'_IOPT_PM3'])
        self.rm_dma = {self.get(s['MAIN_VDMA_IODT']+8*i, 2) for i in range(40)}
        assert len(self.rm_dma) == 40 and self.rm_dma <= self.qpi
        self.put(s['MAIN_IRQRoutingLocked'], 1)
        # GCC also inlines HDPMI function 0Eh at the guard switch.
        code = bytes(self.u.mem_read(0x2000, s['MAIN_Options']-0x2000))
        far = b'\xff\x1d'+words(s['HDPMIPT_Entry'])
        pos = code.find(far)
        while pos >= 0:
            p = pos+0x2000
            if b'\xb8'+words(14) in code[pos-16:pos] and not (
                    s['HDPMIPT_LockIRQRouting'] <= p < s['HDPMIPT_LockIRQRouting']+64):
                self.u.hook_add(UC_HOOK_CODE, self.routing, None, p, p)
            pos = code.find(far, pos+1)
        # Restore the real PIC routines stubbed by the generic OPL harness.
        raw = Driver(path, pcm_only=True)
        for key in ('PIC_MaskIRQ', 'PIC_UnmaskIRQ'):
            p = s[key]
            self.u.mem_write(p, bytes(raw.u.mem_read(p, 6)))
            self.u.hook_add(UC_HOOK_CODE, self.pic, key, p, p)
        for manager in ('QEMM', 'HDPMIPT'):
            for op in ('Read', 'Write'):
                p = s[manager+'_UntrappedIO_'+op]
                self.u.mem_write(p, b'\xc3')
                self.u.hook_add(UC_HOOK_CODE, self.untrapped, op, p, p)
        self.events.clear()

    def untrapped(self, u, p, size, op):
        port = self.get(self.reg(SP)+4, 2)
        if op == 'Read':
            self.set(AX, self.inp(u, port, 1, None))
        else:
            self.out(u, port, 1, self.get(self.reg(SP)+8, 1), None)

    def out(self, u, port, size, value, data):
        super().out(u, port, size, value, data)
        if port == 0xa1 and not value & 8 and getattr(self, 'pause_irq', False):
            self.pause_irq = False
            u.emu_stop()

    def pic(self, u, p, size, key):
        if self.testing:
            assert self.get(self.reg(SP)+4, 1) == 11
            self.events.append(key)
            if key == 'PIC_UnmaskIRQ':
                assert self.masks[0xa1] & 8 and self.reg(CW) == 0x27f
                self.at_unmask = self.state_now()

    def reject(self, event):
        if self.testing:
            assert self.masks[0xa1] & 8, event
            self.events.append(event)
        if self.faults and self.faults[0] == event:
            self.faults.pop(0)
            return True
        return False

    def host(self, u, p, size, key):
        if key.startswith('DPMI_'):
            event = 'remove' if 'Uninstall' in key else 'install'
            if self.testing:
                assert not self.locked
            if self.reject(event):
                self.set(AX, 1)
                self.set(IP, p+5)
                return
        return super().host(u, p, size, key)

    def routing(self, u, p, size, data):
        if self.reg(AX) == 14:
            lock = bool(self.reg(CX))
            assert lock != self.locked
            if self.reject('lock' if lock else 'unlock'):
                self.set(FLAGS, self.reg(FLAGS) | 1)
                self.set(IP, p+size)
                return
            self.locked = lock
        return super().routing(u, p, size, data)

    def event(self, u, p, size, key):
        if key == '__dpmi_simulate_real_mode_procedure_retf':
            r = self.get(self.reg(SP)+4)
            cmd, port = self.get(r+28, 2), self.get(r+20, 2)
            if self.reject((cmd, port)):
                self.set(AX, 1)
                return
        return super().event(u, p, size, key)

    def vendor(self, u, p, size, cmd):
        base = self.reg(SI) if cmd == 6 else self.hd[self.reg(DX)][0]
        if self.reject((cmd, base)):
            self.failure = (cmd, base)
        return super().vendor(u, p, size, cmd)

    def state_now(self):
        s = self.s
        return (bytes(self.u.mem_read(s['MAIN_Options'], 0x230)), self.guard, self.locked,
                self.get('IRQGUARD_DOSMEM'), self.get('midi_iobase'), self.get('SBEMU_IRQ'),
                self.get('SBEMU_DMA'), self.get('SBEMU_HDMA'), self.get('SBEMU_DSPVER', 2),
                bytes(self.u.mem_read(s['VDMA_VMask'], 8)), self.get('UntrappedIO_OUT_Handler'),
                self.get('UntrappedIO_IN_Handler'), self.qpi.copy(), sorted(self.hd.values()),
                self.get('QEMM_WrapperInstalled'))

    def send(self, *faults, fail=False, masked=False, **opts):
        r = self.s['MAIN_TSRREG']
        self.put(r+16, BUF, 0, 0x230, 0x101, 1)
        self.call('MAIN_TSR_Interrupt')
        before = bytes(self.u.mem_read(BUF, 0x230))
        for k, v in opts.items():
            self.put(BUF+self.opt[k]-self.s['MAIN_Options'], v)
        self.put(r+16, BUF, 0, 0x230, 0x102, 1)
        self.faults = list(faults)
        self.at_unmask = None
        self.events.clear()
        self.testing = True
        self.call('MAIN_TSR_Interrupt')
        self.testing = False
        assert not self.faults and not self.failure, (self.faults, opts)
        assert bool(self.get(r+32, 2) & 1) == fail, (opts, faults)
        assert self.events[0] == 'PIC_MaskIRQ'
        assert bool(self.masks[0xa1] & 8) == masked
        if masked:
            assert self.at_unmask is None
        else:
            assert self.events[-1] == 'PIC_UnmaskIRQ'
            assert self.at_unmask == self.state_now()
            self.check(self.foreign_rm)
        self.put(r+16, BUF, 0, 0x230, 0x101, 1)
        self.call('MAIN_TSR_Interrupt')
        assert not self.get(r+32, 2) & 1
        if fail:
            assert self.u.mem_read(BUF, 0x230) == before
        else:
            # /R is consumed once and always reads back as zero.
            assert all(self.get(BUF+p-self.s['MAIN_Options']) == (0 if k == 'R' else opts[k])
                       for k, p in self.opt.items() if k in opts)


def matrix(path):
    a = Host(path)
    n = 0
    for key, ports, operations in [('PM', PM, [(7, 0), (6, 1)]),
                                   ('RM', sorted(a.rm_dma), [(REMOVE, 0), (QUERY, 1), (ADD, 1)])]:
        for cmd, enable in operations:
            for port in ports:
                if a.get(a.opt[key]) == enable:
                    a.send(**{key: 1-enable})
                args = {key: enable}
                before = a.state_now()
                other = a.qpi.copy() if key == 'PM' else a.hd.copy()
                a.send((cmd, port), fail=True, **args)
                assert a.state_now() == before, (key, port)
                a.send(**args)
                assert other == (a.qpi if key == 'PM' else a.hd)
                if key == 'PM':
                    assert all((p in a.pm_ports()) == enable for p in PM)
                else:
                    assert a.qpi & a.rm_dma == (a.rm_dma if enable else set())
                n += 1
    assert n == 136
    print('PASS 136 DMA/PIC host failures, old state restored and same-command retry successful')


def guards(path):
    a = Host(path)
    for irq in (7, 9):
        for fault in ('unlock', 'remove', 'install', 'lock'):
            args = dict(I=irq, D=3, H=6, T=4, A=0x240, RM=0, MCOM=0x3f8, P=0x300)
            before = a.state_now()
            a.send(fault, fail=True, **args)
            assert a.state_now() == before
            a.check_line(5)
            a.io('PM', 0x22c, 0xf2)
            a.period(5, 1)
            a.send(**args)
            assert a.guard == LINES[irq][1] and a.locked
            assert a.get('SBEMU_DSPVER', 2) == 0x302
            assert a.get('midi_iobase') == 0x3f8
            a.send(I=5, D=1, H=5, T=6, A=0x220, RM=1, MCOM=0, P=0x330)
    a.send(D=3, H=7)
    assert a.events == ['PIC_MaskIRQ', 'PIC_UnmaskIRQ']
    a.masks[0xa1] |= 8
    a.send(I=7, masked=True)
    a.send('install', fail=True, I=5, masked=True)
    assert a.guard == 15 and a.locked
    a = Host(path)
    a.put(a.s['MAIN_IRQRoutingLocked'], 0)
    a.locked = False
    a.send(I=9)
    assert a.guard == 0x71 and not a.locked and 'unlock' not in a.events
    print('PASS IRQGUARD and route failures, preserved PIC mask, routing without HDPMI')


def recovery(path):
    for faults, opts in [
            (['install', 'install'], dict(I=9)),
            (['lock', 'lock'], dict(I=7)),
            (['lock', 'remove'], dict(I=7)),
            ([(7, 0x87), (6, 0)], dict(PM=0)),
            ([(6, 0x244), (6, 0x224)], dict(A=0x240)),
            ([(REMOVE, 2), (ADD, 0), (ADD, 0)], dict(RM=0))]:
        a = Host(path)
        before = a.state_now()
        a.send(*faults, fail=True, masked=True, **opts)
        assert a.state_now() != before
        a.send(VOL=91)
        assert a.state_now()[1:] == before[1:]
        a.send(**opts)
    a = Host(path)
    a.send(PM=0)
    a.send((6, 0x81), (7, 0), fail=True, masked=True, PM=1)
    a.send((7, 0), fail=True, masked=True, I=9)
    a.send(PM=1)
    assert all(p in a.pm_ports() for p in PM) and a.guard == 13
    a = Host(path)
    a.send(RM=0)
    before = a.state_now()
    a.send((ADD, 2), (REMOVE, 0), (REMOVE, 0), fail=True, masked=True, RM=1)
    assert a.qpi == {0}
    a.send(VOL=95)
    assert a.state_now()[1:] == before[1:]
    a.qpi.add(1)  # owned by a different QPI client
    a.foreign_rm.add(1)
    a.send(RM=1)
    a.send(RM=0)
    assert a.qpi == {1}
    print('PASS failed rollback, persistent refusals, deferred recovery and prior QPI owner')


def combined(path):
    a = Host(path)
    a.send(OPL=1, MCOM=9)
    for mode in ('PM', 'RM'):
        for target in (0, 1):
            if a.get(a.opt[mode]) == target:
                a.send(**{mode: 1-target})
            cmd = (6 if target else 7) if mode == 'PM' else (ADD if target else REMOVE)
            for port in (0x220, 0x388, 0x330):
                before = a.state_now()
                a.send((cmd, port), fail=True, **{mode: target})
                assert a.state_now() == before
            a.send(**{mode: target})
    before = a.state_now()
    a.send(I=9, A=0x240, P=0x300, PM=0, VMPU=64, fail=True)  # no bank
    assert a.state_now() == before
    a.send((6, 0x300), (6, 0x330), P=0x300, fail=True, masked=True)
    a.send(VOL=92)
    assert a.state_now()[1:] == before[1:]
    a = Host(path)
    for fault in ((0x1a07, 0), (REMOVE, 0x83)):
        a.send(fault, fail=True, RM=0)
    a.send(RM=0)
    for fault in ((0x1a06, 0), (0x1a07, 0)):
        a.send(fault, fail=True, RM=1)
    a.send(RM=1)
    a.faults = ['install']
    c = Client(path, a)
    assert c.run('/I7', fail=True).startswith(DEFAULT) and not a.faults
    assert c.trace == [1, 'env', 2] and a.guard == 13
    print('PASS sound/MPU controls, late bank failure, QPI callback and BLASTER on guard refusal')


def pending_irq(path):
    # Stop on the real PIC_UnmaskIRQ port write. Service a queued F2h
    # on an independent stack before the TSR can execute another instruction.
    for mode in ('RM', 'PM'):
        for fail in (False, True):
            a = Host(path)
            a.mode(mode, int(mode == 'RM'))
            a.io(mode, 0x22c, 0xf2)
            r = a.s['MAIN_TSRREG']
            a.put(r+16, BUF, 0, 0x230, 0x101, 1)
            a.call('MAIN_TSR_Interrupt')
            for k, v in dict(I=7, D=3, H=6, T=4).items():
                a.put(BUF+a.opt[k]-a.s['MAIN_Options'], v)
            a.put(r+16, BUF, 0, 0x230, 0x102, 1)
            if fail:
                a.faults = ['install']
            a.put(0x318000, STOP)
            a.set(SP, 0x318000)
            a.pause_irq = True
            a.u.emu_start(a.s['MAIN_TSR_Interrupt'], STOP, count=500000)
            resume = a.reg(IP)
            assert not a.pause_irq and not a.faults and not a.masks[0xa1] & 8 and resume != STOP
            assert a.reg(CW) == 0x27f and bool(a.get(r+32, 2) & 1) == fail
            irq, low, high = (5, 1, 5) if fail else (7, 3, 6)
            assert a.locked and a.guard == LINES[irq][1]
            assert a.get('SBEMU_IRQ') == a.get(a.opt['I']) == irq
            assert a.get('SBEMU_DMA') == a.get(a.opt['D']) == low
            assert a.get('SBEMU_HDMA') == a.get(a.opt['H']) == high
            assert a.u.mem_read(a.s['VDMA_VMask'], 8) == bytes(i in (low, high) for i in range(8))
            ctx = a.u.context_save()
            a.period(irq, 1)
            a.u.context_restore(ctx)
            if resume != STOP:
                a.u.emu_start(resume, STOP, count=10000)
            assert a.reg(IP) == STOP
    print('PASS queued F2h on first unmasked instruction: IRQ 7 on success, IRQ 5 on rollback, RM/PM')


if __name__ == '__main__':
    for test in (pending_irq, combined, matrix, guards, recovery):
        test(Path(sys.argv[1]))
