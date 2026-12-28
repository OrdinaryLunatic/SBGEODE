"""Bounded direct DAC batches, exercised through real RM and PM DSP traps."""
from pathlib import Path
import sys
from irq_delivery import IRQDriver


def check(path, mode):
    a = IRQDriver(path, 5)
    a.mode(mode, int(mode == 'RM'))
    a.put(a.s['aui']+136, 288)
    buf = a.s['SBEMU_DirectBuffer']
    data = bytes((i*37+11) & 255 for i in range(1024))

    def send(block):
        for v in block:
            a.io(mode, 0x22c, 0x10)
            a.io(mode, 0x22c, v)

    def pending(expected):
        n = a.get('SBEMU_DirectCount')
        assert n == len(expected), (mode, 'pending', n, len(expected))
        assert bytes(a.u.mem_read(buf, n)) == expected

    def reset():
        for v in (1, 0):
            a.io(mode, 0x226, v)
        assert a.io(mode, 0x22a) == 0xaa
        pending(b'')

    reset()
    for n in range(3):
        if n:
            send(data[n-1:n])
        a.period(5, 0)
        pending(data[:n])
    send(data[2:3])
    a.period(5, 0)
    pending(b'')
    send(data[:-1])
    pending(data[:-1])
    send(data[-1:])
    pending(data)
    send(b'\xff')
    pending(data)  # also stops a pre-fix run before attempting any invalid read
    send(b'\x00'*8)
    pending(data)
    a.period(5, 0)
    pending(b'')
    assert any(a.u.mem_read(a.get('aui'), 288*4))
    send(b'abc')
    pending(b'abc')
    reset()
    a.begin_pcm(8, False)
    send(data+b'xyz')
    a.period(5, 1)
    pending(data)
    a.period(5, 0)
    pending(b'')
    send(data)
    reset()
    send(b'xyz')
    a.period(5, 0)
    pending(b'')
    print('PASS', mode, 'direct DAC 0/1/2/3, 1023/1024, saturated FIFO, deferred drain, reset and reuse')


if __name__ == '__main__':
    if not __debug__ or len(sys.argv) != 2:
        raise SystemExit('python3 direct_dac.py BUILD')
    for mode in ('PM', 'RM'):
        check(Path(sys.argv[1]), mode)

