"""Do not reprogram the running DSP until the last parameter arrives."""
from pathlib import Path
import sys
from irq_delivery import MODES
from pcm_switch import Change


def check(path, mode, route):
    a = Change(path, 5)
    a.mode(mode, route)

    def active():
        a.begin_pcm(8, True)
        for p, v in [(12, 0), (3, 255), (3, 3)]:
            a.io(mode, p, v)
        a.dsp(0xc6, 0, 255, 3)
        a.u.mem_write(0x24000, b'\x81'*1024)

    def state():
        return tuple(a.call('SBEMU_Get'+k) for k in ('Bits', 'Channels', 'Auto', 'SampleBytes')) + (
            a.get('SBEMU_Pos'), a.get('SBEMU_Started'))

    active()
    a.period(5, 0)
    a.dsp(0xb0, 0x30, 127)
    assert state() == (8, 1, 1, 1024, 288, 1), state()
    a.period(5, 0)
    assert state() == (8, 1, 1, 1024, 576, 1)
    assert a.call('VDMA_GetIndex', 1) == 576
    a.dsp(0)
    assert state() == (16, 2, 0, 256, 0, 1)

    for cmd in (0xb0, 0xb4, 0xb6, 0xc0, 0xc4, 0xc6):
        for fmt in (0, 0x10, 0x20, 0x30):
            for n in (0, 255, 256, 65535):
                active()
                before = state()
                for v in (cmd, fmt, n & 255):
                    a.dsp(v)
                    assert state() == before, (cmd, fmt, n, state())
                a.dsp(n >> 8)
                width = 2 if cmd < 0xc0 else 1
                assert state() == (width*8, 1+bool(fmt & 32), int(bool(cmd & 4)),
                                   (n+1)*width, 0, 1)
                assert bool(a.call('SBEMU_IsSigned')) == bool(fmt & 16)
    active()
    a.dsp(0xb6, 0xff, 0xff, 0xff)
    assert state() == (16, 2, 1, 131072, 0, 1)
    for cmd, bits in ((0x14, 8), (0x48, 8), (0x16, 2), (0x17, 2),
                      (0x74, 4), (0x75, 4), (0x76, 3), (0x77, 3)):
        active()
        before = state()
        a.dsp(cmd, 7)
        assert state() == before
        a.dsp(1)
        assert state() == (bits, 1, 0, 264, 0, int(cmd != 0x48))
    for k in (1, 2, 3):
        active()
        a.dsp(*(0xb0, 0x30, 127)[:k])
        for v in (1, 0):
            a.io(mode, 0x226, v)
        assert a.io(mode, 0x22a) == 0xaa
        assert state() == (8, 1, 0, 1, 0, 0)
        active()
        assert state() == (8, 1, 1, 1024, 0, 1)
    print('PASS', mode, route, 'partial command across ISR, 96 SB16 lengths/formats, legacy, ADPCM and reset')


if __name__ == '__main__':
    if not __debug__ or len(sys.argv) != 2:
        raise SystemExit('python3 dsp_pending.py BUILD')
    for mode, route in MODES:
        check(Path(sys.argv[1]), mode, route)

