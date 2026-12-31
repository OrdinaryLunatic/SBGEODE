"""A new command replacing a halted stream owns fresh resampler/LPF history."""
from pathlib import Path
import sys
from irq_delivery import MODES
from pcm_switch import Change
from pcm_history import tables


def check(path, mode, route, coeff):
    def trial(bits, idle, filt, action, high):
        a = Change(path, 5)
        a.mode(mode, route)
        for key, data in coeff.items():
            a.u.mem_write(a.s[key], data)
        a.put(a.opt['FILT'], filt)
        ch, _ = a.begin_pcm(bits, True)
        ff, addr, cnt = (12, 2, 3) if bits == 8 else (0xd8, 0xc4, 0xc6)
        cmd, fmt = (0xc6, 0) if bits == 8 else (0xb6, 16)
        a.u.mem_write(0xe4000, (b'\xe0' if bits == 8 else b'\0\x60')*288)
        a.dsp(0x41, 0x2b, 0x11)
        a.period(5, 0)
        if action != 'play':
            a.dsp(0xd0 if bits == 8 else 0xd5)
            if idle:
                a.period(5, 0)
        if action == 'resume':
            a.dsp(0xd4 if bits == 8 else 0xd6)
        elif action != 'play':
            if action == 'reset':
                for v in (1, 0):
                    a.io(mode, 0x226, v)
                assert a.io(mode, 0x22a) == 0xaa
            # The longest 16-bit D6FFh count must still fit below 1 MiB.
            ad = 0xe5000//(bits//8)
            for p, v in ((ff, 0), (addr, ad & 255), (addr, ad >> 8 & 255),
                         (cnt, 255), (cnt, high)):
                a.io(mode, p, v)
            a.u.mem_write(0xe5000, (b'\x80' if bits == 8 else b'\0\0')*288)
            a.dsp(0x41, 0x2b, 0x11, cmd, fmt, 255)
            if idle:
                a.period(5, 0)
                assert a.call('VDMA_GetIndex', ch) == 0
            a.dsp(high)  # D4h/D6h here are length bytes, not continue commands.
        if action in ('play', 'resume'):
            # The DAC hold also advances the DC blocker during an idle IRQ.
            # Match its initial state while keeping resampler and LPF history.
            a.u.mem_write(a.s['MAIN_DCx1'], bytes(8))
            a.u.mem_write(a.s['MAIN_DCy1'], bytes(16))
        a.period(5, 0)
        return (a.call('VDMA_GetIndex', ch)//(bits//8), a.get('MAIN_RSPos', 8),
                bytes(a.u.mem_read(a.get('aui'), 1152)))

    for bits in (8, 16):
        for idle, filt, high in ((1, 2, 15), (0, 2, 0xd4), (0, 1, 0xd6), (1, 0, 15)):
            new, ref, resume, play = [trial(bits, idle, filt, act, high)
                                     for act in ('replace', 'reset', 'resume', 'play')]
            assert new == ref, (bits, idle, filt, new[:2], ref[:2])
            assert new[0] == (69 if filt == 2 else 66)
            assert resume == play, (bits, idle, filt, resume[:2], play[:2])
    print('PASS', mode, route, 'replacement vs reset, resume vs continuous, partial command, D4/D6 data')


if __name__ == '__main__':
    if not __debug__ or len(sys.argv) != 2:
        raise SystemExit('python3 pcm_replace.py BUILD')
    coeff = tables()
    for m, r in MODES:
        check(Path(sys.argv[1]), m, r, coeff)
