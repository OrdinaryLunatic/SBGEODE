"""A partial AU write must keep the exact pre-mix DAC remainder."""
from pathlib import Path
import sys
from pcm_switch import Change
from opl_runtime import words


def check(path, mode):
    a = Change(path, 5)
    a.mode(mode, int(mode == 'RM'))
    a.put(a.s['aui']+136, 288)

    def send(block):
        for b in block:
            a.dsp(0x10, b)

    def step(space, status=0):
        a.u.mem_write(a.s['AU_cardbuf_space'], b'\xb8'+words(space*4)+b'\xc3')
        a.u.ctl_flush_tb()
        writes = a.writes
        a.period(5, status)
        if not space:
            assert a.writes == writes
            return b''
        n = a.get(a.s['aui']+4)//2
        assert a.writes == writes+1 and 0 < n <= space, (mode, space, n)
        return bytes(a.u.mem_read(a.get('aui'), 4*n))

    first = bytes((i*37+11) & 255 for i in range(288))
    second = bytes(255-b for b in first)
    send(first)
    ref = step(288)
    send(second)
    ref2 = step(288)
    assert len(ref) == len(ref2) == 1152 and ref != ref2
    for n in (1, 2, 143, 144, 145, 287, 288, 289, 432):
        send(first)
        assert not step(0) and a.get('SBEMU_DirectCount') == 288
        head = step(n)
        assert head == ref[:4*n]
        if n < 288:
            assert a.call('SBEMU_PCMInUse')
            assert head + step(288) == ref
        assert not a.call('SBEMU_PCMInUse')
    send(first)
    out = step(144)
    send(second)
    out += step(432)
    assert out == ref+ref2
    send(first)
    out = step(1)
    send(second)
    out += step(143) + step(144) + step(144) + step(144)
    assert out == ref+ref2
    send(first)
    assert step(1) == ref[:4]
    a.begin_pcm(8, False)
    step(288, 1)
    assert step(288) == ref[4:]  # DMA has priority, tail survives
    send(first)
    step(287)
    for value in (1, 0):
        a.io(mode, 0x226, value)
    assert a.io(mode, 0x22a) == 0xaa and not a.call('SBEMU_PCMInUse')
    send(second)
    assert step(288) == ref2
    print('PASS', mode, 'Direct DAC split writes, zero space, order, DMA priority, reset')


if __name__ == '__main__':
    if not __debug__ or len(sys.argv) != 2:
        raise SystemExit('python3 dac_space.py BUILD')
    for mode in ('RM', 'PM'):
        check(Path(sys.argv[1]), mode)
