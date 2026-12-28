"""Linked TSR reconfiguration during PCM and failures of the resident Geode restart."""
from pathlib import Path
import sys

from unicorn import UC_HOOK_CODE
from opl_runtime import AX, BUF, IP, SP, Driver
from tsr_rollback import Host
from tsr_reconfigure import Client, DEFAULT

# Keep the card and its ring away from the shared AMIS buffer.
IO, CARD, DM, TABLE = 0x1000, 0x1a0000, 0x1a1000, 0x1a2000
RING, SIZE = TABLE+72, 4608


class Audio(Host):
    def __init__(self, path):
        super().__init__(path)
        self.aui = a = self.s['aui']
        raw = Driver(path, pcm_only=True)
        # Restore the actual AU layer that the DSP-only tests stub out.
        for name in ('AU_setrate', 'AU_prestart', 'AU_start', 'AU_setmixer_one'):
            p = self.s[name]
            self.u.mem_write(p, bytes(raw.u.mem_read(p, 6)))
        self.put(a+164, self.s['GEODE_sndcard_info'], CARD, 11)
        self.put(a+112, RING)
        self.put(a+56, 1, 0, 1)
        self.put(CARD, IO, 11)
        self.put(CARD+20, DM, TABLE, RING, SIZE, 1152, 1, 0x802048)
        self.put(DM+8, 0x802000, TABLE)
        self.ready, self.cmd, self.regno = True, 1, 0
        self.codec = {}
        self.card_writes = []
        self.starts = self.prds = self.busy = 0
        self.errors = []
        for name in ('AU_setrate', 'AU_start', 'OPL3EMU_Init', 'AU_close', 'AU_init'):
            if name in self.s:
                p = self.s[name]
                self.u.hook_add(UC_HOOK_CODE, self.watch, name, p, p)

    def fault(self, name):
        if self.errors and self.errors[0] == name:
            self.errors.pop(0)
            return True
        return False

    def watch(self, u, p, size, name):
        assert name not in ('AU_init', 'AU_close')
        assert self.masks[0xa1] & 8
        if self.fault(name):
            self.set(AX, 0)
            self.set(IP, self.get(self.reg(SP)))
            self.set(SP, self.reg(SP)+4)

    def inp(self, u, port, size, data):
        if port == IO+8:
            return (0x800000 if self.ready else 0) | 0x20000 | self.regno << 24 | self.codec.get(self.regno, 0)
        if port == IO+12:
            if self.busy:
                self.busy -= 1
                return 0x10000
            return 0
        if port == IO+32:
            return self.cmd
        if port == IO+33:
            return 0
        return super().inp(u, port, size, data)

    def out(self, u, port, size, value, data):
        if IO <= port < IO+0x80:
            self.card_writes.append((port, value))
        if port == IO+12:
            self.regno = value >> 24 & 127
            if not value & 0x80000000:
                self.codec[self.regno] = value & 65535
            if self.fault('codec'):
                self.busy = 1000
        elif port == IO+32:
            if not value and self.fault('stop'):
                return
            if value:
                self.starts += 1
            self.cmd = 0 if value and self.fault('BM0') else value
        elif port == IO+36:
            assert value == 0x802040
            self.prds += 1
        else:
            super().out(u, port, size, value, data)

    def running(self):
        a = self.aui
        assert self.cmd == 1 and self.get(CARD+40) == 1 and self.get(a+64) & 1
        assert self.get(a+20) == 48000 and self.get(a+76) == SIZE and self.get(a+136) == 288
        assert self.get(a+112) == RING and self.get(a+168) == CARD and self.get(a+172, 1) == 11
        assert self.get(self.opt['R']) == 0 and not self.errors and not self.masks[0xa1] & 8

    def restarted(self):
        self.running()
        # The AU input fields describe the last hardware setup.
        assert self.get(self.aui+56) == self.get(self.opt['O'])
        assert self.get(self.aui+16) == self.get(self.opt['K'])


def compatibility(path):
    def sequence(change):
        a = Audio(path)
        a.send(R=1, OPL=1, VOL=25)
        a.restarted()
        a.note(True)
        ring = bytes(range(256)) * (SIZE//256)
        a.u.mem_write(RING, ring)
        a.card_writes.clear()
        count = len(a.init)
        pcm = bytearray()
        for args, k, o in [(('/K4000',), 4000, 1), (('/O0',), 4000, 0),
                           (('/K:192000', '/O'), 192000, 1), (('/K=192000', '/O=1'), 192000, 1)]:
            if change:
                c = Client(path, a)
                assert c.run(*args).startswith(DEFAULT) and c.trace == [1, 2, 1]
                assert (a.get(a.opt['K']), a.get(a.opt['O'])) == (k, o)
            a.running()
            assert not a.card_writes and a.starts == a.prds == 1
            assert a.u.mem_read(RING, SIZE) == ring and len(a.init) == count
            assert a.call('OPL3EMU_IsActive') and a.call('OPL3EMU_GenSamples', BUF, 288) == 576
            pcm.extend(a.u.mem_read(BUF, 1152))
        assert any(pcm)
        if change:
            a.send(K=8000, O=0, VOL=50)
            assert a.codec[2] == a.codec[4] == 0x1010 and a.starts == 1 and len(a.init) == count
            Client(path, a).run('/K=44100', '/O=1', '/R')
            a.restarted()
            assert a.starts == a.prds == 2 and len(a.init) == count+1
            assert not any(a.u.mem_read(RING, SIZE))
        return pcm

    assert sequence(True) == sequence(False)
    print('PASS Geode /K and /O readback, no card writes, unchanged DMA ring and held FM, /VOL and /R')


def restart(path):
    a = Audio(path)
    a.send(R=1, K=44100, O=0, FMQ=1, VOL=73)
    assert a.init[-1] == (48000, 1, 500) and a.starts == a.prds == 1
    a.restarted()
    volume = a.codec[2]
    for count in (2, 3):
        Client(path, a).run('/R')
        a.restarted()
        assert a.starts == a.prds == count and a.codec[2] == volume
    Client(path, a).run('/SFXVOL=90')
    assert a.starts == 3 and a.get(a.opt['SFXVOL']) == 90
    for k in (4000, 192000, 48000):
        a.send(K=k)
        a.running()
    for opts in (dict(K=3999), dict(K=192001), dict(O=2), dict(R=2), dict(FMQ=3)):
        a.change(fail=True, **opts)
    assert a.starts == 3
    print('PASS one-shot /R, real AU + Geode, 24 ms ring, volume, K bounds and fixed 48 kHz')


def rollback(path):
    a = Audio(path)
    a.send(R=1, K=44100, VOL=82)
    volume = a.codec[2]
    opts = dict(R=1, O=0, K=32000, FMQ=1, I=7, D=3, A=0x240, VOL=55, PM=0)
    a.errors = ['stop', 'stop']
    count = a.prds
    a.send(fail=True, **opts)
    assert a.prds == count+1  # only rollback may rewrite the ring
    a.running()
    for err in ('AU_setrate', 'codec', 'AU_start', 'BM0', 'OPL3EMU_Init'):
        before = a.state_now()
        a.errors = [err]
        a.send(fail=True, **opts)
        assert a.state_now() == before and a.codec[2] == volume
        assert not a.get('OPL3EMU_Half')
        a.restarted()
        a.send(**opts)
        a.restarted()
        a.send(R=1, O=1, K=44100, FMQ=0, I=5, D=1, A=0x220, VOL=82, PM=1)
    a.ready = False
    count = a.starts
    assert Client(path, a).run('/R', '/I7', fail=True).startswith(DEFAULT)
    assert a.starts == count and a.get('SBEMU_IRQ') == 5
    a.ready = True
    a.errors = ['OPL3EMU_Init']
    a.send(fail=True, FMQ=1, I=7, D=3)
    assert a.starts == count and not a.get('OPL3EMU_Half')
    a.send(FMQ=1, I=7, D=3)
    assert a.get('OPL3EMU_Half')
    a.running()
    print('PASS stop, rate, codec, start, BM0, OPL and absent device, preserved BLASTER and retry')


def recovery(path):
    a = Audio(path)
    a.errors = ['BM0', 'BM0', 'AU_setrate']
    a.send(fail=True, masked=True, R=1, K=44100, I=9)
    assert not a.cmd and not a.get(a.aui+64) & 1
    a.send(fail=True, masked=True, VOL=80)
    assert not a.cmd and not a.errors
    a.send(VOL=80)
    a.running()
    assert a.get('SBEMU_IRQ') == 5 and a.get(a.opt['K']) == 48000
    a.send(R=1, K=44100, I=9)
    a.restarted()
    print('PASS persistent restart failure, IRQ held masked, deferred recovery and same request')


def active(path):
    for mode in ('RM', 'PM'):
        for bits in (8, 16):
            for auto in (False, True):
                a = Audio(path)
                a.mode(mode, int(mode == 'RM'))
                a.put(a.aui+136, 288)
                ch = 1 if bits == 8 else 5
                period = a.period

                def first_period(irq, status):
                    a.period = period
                    assert a.get('SBEMU_Started') and status == bits//8
                    before = a.state_now()
                    for opt in (dict(I=7), dict(D=3), dict(H=7), dict(A=0x240), dict(T=4),
                                dict(FIXTC=0), dict(RM=0), dict(PM=0), dict(OPL=1),
                                dict(VIRQ=int(mode != 'RM')), dict(K=44100, R=1), dict(O=0, I=7),
                                dict(R=1), dict(D=3, VOL=70, MCOM=9, P=0x300)):
                        a.send(fail=True, **opt)
                        assert a.state_now() == before and not a.starts
                        assert a.call('VDMA_GetCounter', ch) == 288*status
                        assert not a.call('VDMA_GetIndex', ch)
                    assert Client(path, a).run('/I7', fail=True).startswith(DEFAULT)
                    for opts in (dict(K=44100), dict(O=0), dict(K=4000, O=1)):
                        a.send(**opts)
                        assert not a.card_writes and a.get('SBEMU_Started')
                        assert a.call('VDMA_GetCounter', ch) == 288*status
                        assert not a.call('VDMA_GetIndex', ch)
                    a.send(VOL=86, SFXVOL=75, D=1, H=5)
                    a.io(mode, 0x22c, 0xd0 if bits == 8 else 0xd5)
                    assert not a.get('SBEMU_Started')
                    a.send(fail=True, D=3)
                    a.io(mode, 0x22c, 0xd4 if bits == 8 else 0xd6)
                    period(irq, status)

                a.period = first_period
                a.pcm(5, bits, auto)
                if auto:
                    a.io(mode, 0x22c, 0xda if bits == 8 else 0xd9)
                    a.send(fail=True, D=3)
                    a.period(5, bits//8)
                assert not a.get('SBEMU_Started')
                a.send(D=3)
    print('PASS 8 RM/PM PCM streams, 24 live K/O updates, 112 rejections, pause/resume, single and auto IRQ, retry')


def direct(path):
    a = Audio(path)
    a.put(a.aui+136, 288)
    for v in (0x80, 0xa0, 0xc0):
        a.io('PM', 0x22c, 0x10)
        a.io('PM', 0x22c, v)
    a.send(K=44100, O=0)
    a.send(fail=True, R=1)
    a.period(5, 0)
    a.send(R=1)
    a.restarted()
    a.pcm(5, 16, True)
    a.io('PM', 0x22c, 0xd5)
    a.send(fail=True, I=7)
    for value in (1, 0):
        a.io('PM', 0x226, value)
    assert a.io('PM', 0x22a) == 0xaa
    a.send(I=7)
    print('PASS direct DAC drained before restart, paused DMA released by DSP reset')


if __name__ == '__main__':
    for test in (compatibility, restart, rollback, recovery, active, direct):
        test(Path(sys.argv[1]))
