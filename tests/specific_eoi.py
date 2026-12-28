"""Observe guest PIC reads and refill the next DMA block from a simulated ISR."""
import hashlib
import sys
from pathlib import Path

from irq_delivery import IRQDriver, LINES, MODES, PIC, GUARD

PORTS = (0x20, 0xa0)
BASE = 0x24000


def probe(a, mode, irq, specific):
    def read():
        return tuple(a.io(mode, p) for p in PORTS)

    def select():
        for p in PORTS:
            a.io(mode, p, 0x0b)
        return read()

    def write(i, value):
        a.io(mode, PORTS[i], value)
        direct = read()
        assert direct == read()
        fresh = select()
        assert fresh == read()
        trace.append((PORTS[i], value, direct, fresh))
        return direct, fresh

    state = list(LINES[irq][2])
    trace = []
    assert select() == read() == tuple(state)
    for i in (1, 0):
        # IRR selection must survive a wrong EOI. The other PIC stays in ISR.
        other = state[1-i]
        a.io(mode, PORTS[i], 0x0a)
        a.io(mode, PORTS[i], 0x60)
        assert read()[i] == 0 and read()[1-i] == other
        assert select() == tuple(state)
        a.io(mode, PORTS[i], 0x08)  # OCW3 with RR clear
        assert read() == tuple(state)
        for line in range(8):
            if state[i] == 1 << line:
                continue
            direct, fresh = write(i, 0x60 | line)
            assert fresh == direct == tuple(state)
        if state[i]:
            line = state[i].bit_length()-1
            state[i] = 0
            direct, fresh = write(i, 0x60 | line if specific else 0x20)
            assert fresh == tuple(state), trace
            assert direct[i] == 0 and direct[1-i] == other
    return trace


def refill(a, bits, index):
    # Deterministic, different non-silent data per period.
    a.u.mem_write(BASE, bytes((17*i+index*37) & 255 for i in range(288*(bits//8))))


class Stream(IRQDriver):
    def inp(self, u, port, size, data):
        value = super().inp(u, port, size, data)
        return 255 if port == 0x20 else value

    def guest(self, irq, status):
        assert self.target == (self.dispatch, LINES[irq][1])
        assert PIC <= self.qpi and PIC <= self.pm_ports()
        assert self.get('VIRQ_Irq') == irq and self.get(GUARD+4, 1)
        assert self.masks == {0x21: 255, 0xa1: 255}
        n = len(self.ports)
        mode = self.dispatch
        self.io(mode, 0x224, 0x82)
        assert self.io(mode, 0x225) & 3 == status
        self.io(mode, 0x22e if status == 1 else 0x22f)
        assert self.io(mode, 0x225) & 3 == 0
        if self.index:
            assert tuple(self.io(mode, p) for p in PORTS) == LINES[irq][2]
        self.trace = probe(self, mode, irq, self.specific)
        assert len(self.ports) == n
        refill(self, status*8, self.index+1)


def capture(a, bits, index):
    ch = 1 if bits == 8 else 5
    assert a.call('VDMA_GetIndex', ch) == 0
    assert a.call('VDMA_GetCounter', ch) == 288*(bits//8)
    assert a.get('SBEMU_Started') and a.writes == index+1
    assert a.get(a.s['aui']+4) == 576
    pcm = bytes(a.u.mem_read(a.get('aui'), 1152))
    assert any(pcm)
    return hashlib.sha256(pcm).hexdigest()


def run(path, irq, client, virq, bits, specific):
    a = Stream(path, irq)
    a.mode(client, virq)
    a.specific = specific
    # Host returns all ones. Cascade bit is hidden only for a host ISR read.
    a.io('PM', 0x20, 0x0a)
    a.begin_pcm(bits, True)
    refill(a, bits, 0)
    hashes = []
    for a.index in range(6):
        a.period(irq, bits//8)
        assert a.io('PM', 0x20) == 255
        hashes.append(capture(a, bits, a.index))
    a.io('PM', 0x20, 0x0b)
    a.io('PM', 0x20, 0x62)
    assert a.ports[-1] == ('out', 0x20, 0x62)
    assert a.io('PM', 0x20) == 251
    assert len(set(hashes)) == len(hashes)
    return hashes, a.trace


def check(path):
    for bits in (8, 16):
        reference = None
        for irq in LINES:
            for client, virq in MODES:
                for specific in (False, True):
                    hashes, _ = run(path, irq, client, virq, bits, specific)
                    reference = reference or hashes
                    assert hashes == reference
        print(f'PASS {bits}-bit PCM: 144 refills, both EOIs, wrong lines, OCW3, repeated reads')


if __name__ == '__main__':
    if not __debug__ or len(sys.argv) != 2:
        raise SystemExit('python3 specific_eoi.py BUILD')
    check(Path(sys.argv[1]))
