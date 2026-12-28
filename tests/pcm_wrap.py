"""Wrapping an auto-init DMA ring is transparent inside one stereo DSP block."""
from pathlib import Path
import sys
from irq_delivery import MODES
from pcm_switch import Change
from opl_runtime import SP, UC_HOOK_CODE


def check(path, mode, route):
    a = Change(path, 5)
    a.mode(mode, route)
    base = 0x24000
    reads = []

    def copy(u, addr, size, data):
        src = a.get(a.reg(SP)+8)
        if base <= src < base+4096:
            n = a.get(a.reg(SP)+12)
            assert src+n <= base+len(ring), (src, n, len(ring))
            reads.append((src-base, n))

    entry = a.s['DPMI_LMemcpy']
    a.u.hook_add(UC_HOOK_CODE, copy, None, entry, entry)
    a.u.ctl_flush_tb()

    def run(data):
        nonlocal ring
        ring = data
        reads.clear()
        n = len(data)//unit
        ch, _ = a.begin_pcm(unit*8, True)
        ff, cnt = (12, 3) if unit == 1 else (0xd8, 0xc6)
        for p, v in ((ff, 0), (cnt, (n-1) & 255), (cnt, (n-1) >> 8)):
            a.io(mode, p, v)
        a.dsp(0xc6 if unit == 1 else 0xb6, fmt, 63, 2)
        a.u.mem_write(base, data)
        a.u.mem_write(a.s['MAIN_DCx1'], bytes(8))
        a.u.mem_write(a.s['MAIN_DCy1'], bytes(16))
        a.period(5, unit)
        assert a.get('SBEMU_Pos') == 0
        assert a.call('VDMA_GetIndex', ch) == 576 % n * unit
        assert a.call('VDMA_GetCounter', ch) == (n-576 % n)*unit
        assert a.get(a.s['aui']+4) == 576
        raw = (data*(576//n+1))[:576*unit]
        assert b''.join(data[i:i+k] for i, k in reads) == raw
        return bytes(a.u.mem_read(a.get('aui'), 1152))

    ring = b''
    for unit in (1, 2):
        for fmt in (32, 48):
            for n in (287, 288, 289, 1, 2, 3, 285, 286, 575, 576, 577):
                buf = bytes((j*53+7) & 255 for j in range(n*unit))
                actual = run(buf)
                assert actual == run((buf*(576//n+1))[:576*unit]), (unit, fmt, n)
    print('PASS', mode, route, '44 cyclic stereo boundaries, bounded reads, exact PCM, position and IRQ')


if __name__ == '__main__':
    if not __debug__ or len(sys.argv) != 2:
        raise SystemExit('python3 pcm_wrap.py BUILD')
    for m, r in MODES:
        check(Path(sys.argv[1]), m, r)
