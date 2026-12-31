"""PCM pause/reset across ISR boundaries. Use the real coefficient builders."""
from pathlib import Path
import hashlib
import subprocess
import sys
import tempfile
from irq_delivery import MODES
from pcm_switch import Change


def tables():
    # The small IRQ fixture skips startup. Build the tables as in filters.sh
    # and compare them to the linked 48 kHz startup captured in audit 121.
    main = (Path(__file__).resolve().parents[1]/'src/main.c').read_text()
    start = main.index('static inline int16_t MAIN_Sat16')
    end = main.index('static DPMI_ISR_HANDLE MAIN_IntHandlePM', start)
    source = '''#include <stdint.h>
#include <stdio.h>
#include <math.h>
#include <string.h>
#define SBEMU_CHANNELS 2
''' + main[start:end] + '''
int main(void) {
    MAIN_LPF_Build(48000);
    MAIN_Resample_Build();
    fwrite(MAIN_RSTab, 1, sizeof MAIN_RSTab, stdout);
    fwrite(MAIN_LPFCoef, 1, sizeof MAIN_LPFCoef, stdout);
}
'''
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp)/'tables'
        subprocess.run(['gcc', '-O2', '-std=gnu17', '-x', 'c', '-', '-lm', '-o', exe],
                       input=source.encode(), check=True)
        raw = subprocess.check_output([exe])
    rs, lp = raw[:1025*16], raw[1025*16:]
    assert hashlib.sha256(rs).hexdigest() == 'be33c238233d05b275dad87bea8c4249d9de94d2828754a7edcd5076d4b66fad'
    assert hashlib.sha256(lp).hexdigest() == '716ab20d3ce201d84c921d10f3ec11f96b5ba259d524b0338665d972eddae933'
    return dict(MAIN_RSTab=rs, MAIN_LPFCoef=lp)


def check(path, mode, route, coefficients):
    a = Change(path, 5)
    a.mode(mode, route)
    for k, v in coefficients.items():
        a.u.mem_write(a.s[k], v)

    def reset():
        for v in (1, 0):
            a.io(mode, 0x226, v)
        assert a.io(mode, 0x22a) == 0xaa

    def start(bits, rate, filt, silence=False):
        a.begin_pcm(bits, True)
        a.put(a.opt['FILT'], filt)
        ff, cnt = (12, 3) if bits == 8 else (0xd8, 0xc6)
        for p, v in [(ff, 0), (cnt, 255), (cnt, 31)]:
            a.io(mode, p, v)
        n = 8192*bits//8
        a.u.mem_write(0xe4000, b'\x80'*n if silence else bytes(range(256))*(n//256))
        a.dsp(0x41, rate >> 8, rate & 255, 0xc6 if bits == 8 else 0xb6,
              0 if bits == 8 else 0x10, 255, 31)

    def stream(bits, rate, filt, pause):
        reset()
        start(bits, rate, filt)
        ch = 1 if bits == 8 else 5
        for i in range(12):
            if i and pause:
                index = a.call('VDMA_GetIndex', ch)
                a.dsp(0xd0 if bits == 8 else 0xd5)
                a.period(5, 0)
                assert a.call('VDMA_GetIndex', ch) == index
                a.dsp(0xd4 if bits == 8 else 0xd6)
            a.period(5, 0)
            assert a.get(a.s['aui']+4) == 576
            assert any(a.u.mem_read(a.get('aui'), 1152))
        return a.call('VDMA_GetIndex', ch)//(bits//8), a.get('MAIN_RSPos', 8)

    for bits in (8, 16):
        for rate in ((11025, 44100, 47949, 47950, 47999, 48000, 48001, 48050, 48051) if mode=="PM" and not route else (11025, 44100, 48000)):
            for filt in ((0, 1, 2) if mode == 'PM' and route == 0 else (2,)):
                uninterrupted = stream(bits, rate, filt, False)
                paused = stream(bits, rate, filt, True)
                assert paused == uninterrupted, (mode, route, bits, rate, filt, uninterrupted, paused)
                expected = (3456-1)*rate//48000+1 + (3 if filt == 2 and rate != 48000 else 0)
                assert paused[0] == expected, (rate,bits,filt,paused[0], expected)
    for filt in (0, 1, 2):
        for idle in (0, 1):
            reset()
            start(8, 11025, filt)
            a.period(5, 0)
            reset()
            if idle:
                a.period(5, 0)
            start(8, 11025, filt, True)
            a.period(5, 0)
            assert a.call('VDMA_GetIndex', 1) == (69 if filt == 2 else 66)
            assert not any(a.u.mem_read(a.s['MAIN_RSHist'], 32))
    print('PASS', mode, route, '8/16-bit pauses preserve DMA and phase, reset with/without idle clears history')


if __name__ == '__main__':
    if not __debug__ or len(sys.argv) != 2:
        raise SystemExit('python3 pcm_history.py BUILD')
    coefficients = tables()
    for mode, route in MODES:
        check(Path(sys.argv[1]), mode, route, coefficients)

