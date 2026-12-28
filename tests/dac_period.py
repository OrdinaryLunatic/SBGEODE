"""Direct DAC must drain into exactly one card period, even at integral ratios."""
from pathlib import Path
import sys
from pcm_switch import Change


def check(path, mode):
    a = Change(path, 5)
    a.mode(mode, int(mode == 'RM'))
    a.put(a.s['aui']+136, 288)

    def batch(data, ports=False):
        if ports:
            for b in data:
                a.dsp(0x10, b)
        else:
            a.u.mem_write(a.s['SBEMU_DirectBuffer'], data)
            a.put(a.s['SBEMU_DirectCount'], len(data))
        a.period(5, 0)
        assert a.get('SBEMU_DirectCount') == 0
        frames = a.get(a.s['aui']+4)//2
        assert frames == 288, (mode, len(data), frames)
        raw = memoryview(a.u.mem_read(a.get('aui'), 1152)).cast('h')
        assert raw[::2].tolist() == raw[1::2].tolist()
        return raw[::2].tolist()

    data = bytes((j*37+11) & 255 for j in range(288))
    ref = batch(data, True)
    assert min(ref) < 0 < max(ref)
    for factor in (2, 3):
        assert batch(b''.join(bytes([x])+b'\x80'*(factor-1) for x in data)) == ref
    for n in (3, 4, 143, 144, 145, 287, 289, 575, 577, 863, 865, 1023, 1024):
        assert batch(bytes([data[0]])*n) == [ref[0]]*288
    assert batch(data, True) == ref
    print('PASS', mode, 'Direct DAC exact period, integral ratios, adjacent lengths, order, stereo and reuse')


if __name__ == '__main__':
    if not __debug__ or len(sys.argv) != 2:
        raise SystemExit('python3 dac_period.py BUILD')
    for mode in ('PM', 'RM'):
        check(Path(sys.argv[1]), mode)
