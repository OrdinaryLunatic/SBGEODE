"""A stereo frame may cross either the programmed DMA or DSP boundary."""
from pathlib import Path
import sys
from irq_delivery import MODES
from pcm_switch import Change
from opl_runtime import SP, UC_HOOK_CODE


def check(path, mode, route):
    a = Change(path, 5)
    a.mode(mode, route)
    transfers = []

    def copy(u, addr, size, data):
        src = a.get(a.reg(SP)+8)
        if 0xe4000 <= src < 0xe5000:
            n = a.get(a.reg(SP)+12)
            assert src+n <= limit, (mode, route, bits, dma, dsp, hex(src), n, hex(limit))
            transfers.append((src, n))

    entry = a.s['DPMI_LMemcpy']
    a.u.hook_add(UC_HOOK_CODE, copy, None, entry, entry)
    a.u.ctl_flush_tb()
    for bits in (8, 16):
        size = bits//8
        for signed in (False, True):
            for dma, dsp in ((1, 1), (1, 2), (2, 1), (2, 2), (3, 3), (5, 3),
                             (287, 288), (288, 287), (289, 289), (575, 575), (576, 576)):
                transfers.clear()
                n = min(dma, dsp)
                limit = 0xe4000+n*size
                ch, _ = a.begin_pcm(bits, False)
                ff, cnt = (12, 3) if size == 1 else (0xd8, 0xc6)
                for p, v in [(ff, 0), (cnt, (dma-1) & 255), (cnt, (dma-1) >> 8)]:
                    a.io(mode, p, v)
                a.dsp(0xc0 if size == 1 else 0xb0, 0x30 if signed else 0x20,
                      (dsp-1) & 255, (dsp-1) >> 8)
                # Exercise every tail using a clean DC history and non-silent data.
                a.u.mem_write(a.s['MAIN_DCx1'], bytes(8))
                a.u.mem_write(a.s['MAIN_DCy1'], bytes(16))
                sample = ((0x40 if signed else 0xc0) << (bits-8)).to_bytes(size, 'little')
                a.u.mem_write(0xe4000, sample*576)
                a.period(5, size if dsp <= dma else 0)
                assert transfers == [(0xe4000, n*size)], transfers
                assert a.call('VDMA_GetIndex', ch) == n*size
                assert a.get('SBEMU_Pos') == (0 if dsp <= dma else n*size)
                assert a.get('SBEMU_Started') == (dsp > dma)
                assert a.get(a.s['aui']+4) == 2*((n+1)//2)
                if n == 1:
                    assert a.get(a.get('aui'), 2) > 0
                    assert a.get(a.get('aui')+2, 2) == 0
    print('PASS', mode, route, '44 PCM stereo DMA/DSP boundaries, signed/unsigned 8/16, IRQ, silence padding')


if __name__ == '__main__':
    if not __debug__ or len(sys.argv) != 2:
        raise SystemExit('python3 pcm_tail.py BUILD')
    for mode, route in MODES:
        check(Path(sys.argv[1]), mode, route)

