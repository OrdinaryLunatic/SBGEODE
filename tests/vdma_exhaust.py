"""Terminal count is read-to-clear. A completed single transfer stays stopped."""
import sys
from pathlib import Path
from pcm_switch import Change
from irq_delivery import MODES
from opl_runtime import SP, UC_HOOK_CODE


def check(path, mode, route, unit):
    a = Change(path, 5)
    a.mode(mode, route)
    ch, length = a.begin_pcm(8*unit, False)
    ff, addr, cnt, status, mask = ((12, 2, 3, 8, 10) if unit == 1
                                   else (0xd8, 0xc4, 0xc6, 0xd0, 0xd4))
    a.dsp(0xc0 if unit == 1 else 0xb0, 0, 63, 2)  # DSP needs 576 samples
    a.period(5, 0)
    assert a.get('SBEMU_Pos') == length
    allowed = []

    def copy(u, addr, size, data):
        src, n = a.get(a.reg(SP)+8), a.get(a.reg(SP)+12)
        if 0x24000 <= src < 0x30000:
            assert allowed and allowed.pop(0) == (src, n), ('unexpected DMA read', hex(src), n)

    entry = a.s['DPMI_LMemcpy']
    a.u.hook_add(UC_HOOK_CODE, copy, None, entry, entry)
    a.u.ctl_flush_tb()

    def idle():
        a.period(5, 0)
        assert a.get('SBEMU_Pos') == length and a.get('SBEMU_Started')

    def out(port, val):
        a.io(mode, port, val)

    idle()
    assert a.io(mode, status) & 2
    assert not a.io(mode, status) & 2
    out(ff, 0)
    assert a.io(mode, cnt) == a.io(mode, cnt) == 255
    out(mask, 5)
    out(mask, 1)
    idle()
    base = 0x2a000
    out(ff, 0)
    out(addr, base//unit & 255)
    out(addr, base//unit >> 8 & 255)
    out(cnt, 31)
    idle()  # low byte alone cannot restart a completed channel
    out(mask, 5)
    out(cnt, 1)
    idle()
    out(mask, 1)
    allowed.append((base, length))
    a.period(5, unit)
    assert not allowed and not a.get('SBEMU_Started')
    assert a.get('MAIN_VirtualIRQCount') == 1
    a.period(5, 0)
    a.period(5, 0)
    # A programmed FFFF is valid even though TC also displays FFFF.
    a.begin_pcm(unit*8, False)
    out(ff, 0)
    out(cnt, 255)
    out(cnt, 255)
    out(ff+3*unit, 2)
    a.period(5, 0)
    out(ff+2*unit, 0)
    allowed.append((0x24000, length))
    a.period(5, unit)
    assert not allowed and a.call('VDMA_GetCounter', ch) == (65536-288)*unit
    a.begin_pcm(unit*8, True)
    for _ in range(2):
        allowed.append((0x24000, length))
        a.period(5, unit)
        assert not allowed and a.call('VDMA_GetIndex', ch) == 0
    print('PASS', mode, route, unit*8, 'TC, status, masks, partial rearm, FFFF and auto-init')


if __name__ == '__main__':
    if not __debug__ or len(sys.argv) != 2:
        raise SystemExit('python3 vdma_exhaust.py BUILD')
    for m, r in MODES:
        for width in (1, 2):
            check(Path(sys.argv[1]), m, r, width)
