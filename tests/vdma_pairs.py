"""Exercise the controller byte pointer through the linked RM and PM traps."""
from pathlib import Path
import sys
from pcm_switch import Change
from irq_delivery import MODES
from opl_runtime import SP, UC_HOOK_CODE


def check(path, mode, route, unit):
    a = Change(path, 5)
    a.mode(mode, route)
    ch, length = a.begin_pcm(unit*8, False)
    ff, addr, cnt, status, mask, reset = ((12, 2, 3, 8, 10, 13) if unit == 1
                                          else (0xd8, 0xc4, 0xc6, 0xd0, 0xd4, 0xda))

    def io(p, v=None):
        return a.io(mode, p, v)

    def available():
        return a.call('VDMA_GetAvailable', ch)

    a.dsp(0xc0 if unit == 1 else 0xb0, 0, 63, 2)
    a.period(5, 0)
    assert not available() and a.get('SBEMU_Pos') == length

    def guard(u, pc, size, data):
        src = a.get(a.reg(SP)+8)
        assert not 0xe4000 <= src < 0xf0000, ('unexpected copy', hex(src))

    entry = a.s['DPMI_LMemcpy']
    hook = a.u.hook_add(UC_HOOK_CODE, guard, None, entry, entry)
    a.u.ctl_flush_tb()
    io(ff, 0)
    assert io(cnt) == 255
    io(cnt, 0)
    a.period(5, 0)
    assert not available()
    other = 5 if unit == 1 else 1
    a.call('VDMA_ToggleComplete', other)
    io(reset, 0)
    assert io(status) & 2 == 0
    assert io(0xd0 if unit == 1 else 8) & 2
    io(mask, 1)
    for low, high in [(addr, cnt), (cnt, addr), (cnt, cnt)]:
        io(ff, 0)
        io(low, 0x77)
        if low == high:
            io(ff, 0)
            io(cnt)  # read cannot complete an abandoned low write
        io(high, 0x12)
        assert not available() and a.call('VDMA_GetAddress', ch) == 0xe4000
        assert a.call('VDMA_GetIndex', ch) == length
        a.period(5, 0)
    io(ff, 0)
    io(cnt, 0x40)
    io(reset, 0)
    io(cnt, 0)
    io(mask, 1)
    assert not available()
    a.u.hook_del(hook)
    for n in (1, 255, 256, 257, 65535, 65536, 1024):
        io(ff, 0)
        io(cnt, (n-1) & 255)
        io(0xd8 if unit == 1 else 12, 0)
        io(cnt, (n-1) >> 8)
        assert available() == n*unit
    for port in (cnt, addr):
        def move(k):
            a.call('VDMA_SetIndexCounter', ch, k*unit, (1024-k)*unit)

        def value(k):
            return (1023-k if port == cnt else 0xe4000//unit+k) & 65535

        move(0)
        io(ff, 0)
        lo = io(port)
        move(288)
        assert lo + (io(port) << 8) == value(0)
        for k in (0, 255, 256, 257, 288, 576, 864):
            move(k)
            io(ff, 0)
            assert io(port) == value(k) & 255
        io(ff, 0)
        assert io(port) + (io(port) << 8) == value(864)
    io(ff, 0)
    io(cnt, 0xab)
    a.call('VDMA_SetIndexCounter', ch, 0, 99*unit)
    io(cnt, 1)
    assert available() == 0x1ac*unit
    io(ff, 0)
    io(cnt, 0)
    a.call('VDMA_Virtualize', ch, 0)
    a.call('VDMA_Virtualize', ch, 1)
    io(cnt, 7)
    assert available() == 0x1ac*unit
    print('PASS', mode, route, unit, 'mixed byte pairs, TC, flip-flop, snapshots and rearm')


if __name__ == '__main__':
    if not __debug__ or len(sys.argv) != 2:
        raise SystemExit('python3 vdma_pairs.py BUILD')
    for m, r in MODES:
        for width in (1, 2):
            check(Path(sys.argv[1]), m, r, width)
