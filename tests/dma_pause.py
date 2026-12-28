"""Only the matching halt/continue pair can pause and restart a DMA block."""
from pathlib import Path
import sys
from irq_delivery import MODES
from pcm_switch import Change


def check(path, mode, route):
    a = Change(path, 5)
    a.mode(mode, route)

    def reset():
        for v in (1, 0):
            a.io(mode, 0x226, v)
        assert a.io(mode, 0x22a) == 0xaa

    def state(running, paused=False):
        pair = (a.get('SBEMU_Started'), a.get('SBEMU_Paused'))
        assert pair == (running, paused), (mode, route, pair, running, paused)

    for width, halt, resume in ((8, 0xd0, 0xd4), (16, 0xd5, 0xd6)):
        reset()
        a.dsp(resume)
        state(False)
        for auto in (False, True):
            ch, size = a.begin_pcm(width, auto)
            a.dsp(resume, halt ^ 5)
            state(True)
            a.dsp(halt, halt, resume ^ 2, halt ^ 5)
            state(False, True)
            a.period(5, 0)
            assert a.call('VDMA_GetIndex', ch) == 0
            assert a.call('VDMA_GetCounter', ch) == size
            a.dsp(resume, resume)
            state(True)
            a.period(5, width//8)
            state(auto)
            if not auto:
                a.dsp(halt, resume)
                state(False)
            a.begin_pcm(width, True)
            a.dsp(halt)
            reset()
            a.dsp(resume)
            state(False)
        a.begin_pcm(width, True)
        a.dsp(halt, 0x48, 127, 0, resume)
        state(False)
        a.begin_pcm(width, True)
        a.dsp(halt)
        a.begin_pcm(24-width, True)
        a.dsp(halt, resume)
        state(True)
        assert a.call('SBEMU_GetBits') == 24-width
    for cmd in (0x16, 0x74, 0x76):
        reset()
        a.dsp(cmd, 255, 0, 0xd5)
        state(True)
        a.dsp(0xd0, 0xd6)
        state(False, True)
        a.dsp(0xd4)
        state(True)
    print('PASS', mode, route, 'DMA halt/continue, other width, repeats, reset, completion, replace, ADPCM')


if __name__ == '__main__':
    if not __debug__ or len(sys.argv) != 2:
        raise SystemExit('python3 dma_pause.py BUILD')
    for mode, route in MODES:
        check(Path(sys.argv[1]), mode, route)

