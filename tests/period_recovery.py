"""A delayed IRQ straddling two averaging windows must not reduce polyphony forever."""
import re
import sys
from pathlib import Path
from opl_midi import Mixer
from opl_runtime import AX, DX, IP, UC_HOOK_CODE
from vmpu_polyphony import PCM


def run(path, mhz, mode):
    a = Mixer(path)
    a.put(a.s['MAIN_CPUMHz'], mhz)
    t = 0xff000000
    def clock(u, addr, size, data):
        if size == 2:
            a.set(AX, t & 0xffffffff)
            a.set(DX, t >> 32)
            a.set(IP, addr+2)
    for m in re.finditer(b'\x0f\x31', bytes(a.u.mem_read(0x2000, 0x60000))):
        x = m.start()+0x2000
        a.u.hook_add(UC_HOOK_CODE, clock, None, x, x)
    a.u.ctl_flush_tb()

    def tick(us, count=1):
        nonlocal t
        for _ in range(count):
            t += us*mhz
            a.tick()

    us = 5976
    tick(us, 32)
    # No elapsed time lost. Only the position of one IRQ is different.
    shift = 0 if mode == 'reference' else us-3000
    tick(us+shift)
    tick(us-shift)
    tick(us, 31)
    old = a.query(21)
    assert old == (us*32-shift)*mhz//32
    for j in range(8):
        if mode == 'stall' and j == 4:
            tick(150000)
        tick(5900 if mode == 'faster' and j == 2 else us, 32)
        if j < 7:
            assert a.query(21) == old
    mid = a.query(21)
    if mode == 'stall':
        assert mid == old
        tick(us, 128)
    final = a.query(21)
    if mode == 'cap':
        tick(5000, 32)
        for group in range(2):
            tick(us, 7 * 32)
            assert a.query(21) == 5000*mhz + group*(6000*mhz//64)
            tick(us, 32)
            assert a.query(21) == 5000*mhz + (group+1)*(6000*mhz//64)
        return True
    if mode == 'down':
        tick(5600, 32)
        return a.query(21) == 5600*mhz
    a.notes(12)
    a.call('VMPU_SetIsrShare', 8)
    a.call('VMPU_BeginPeriod', 0, final)
    t = us*mhz//16*8 - a.get('vmpu_cost')*12*144
    assert t >= 0
    a.call('VMPU_GenSamples', PCM, 288, 48000, 0)
    kept = a.get('vmpu_t_after')
    print(mhz, mode, old, mid, final, 'kept', kept, 'stolen', a.count(4))
    if mode == 'faster':
        return final == 5900*mhz
    return final == us*mhz and kept == 12 and a.count(4) == 0


if __name__ == '__main__':
    ok = [run(Path(sys.argv[1]), mhz, mode) for mhz in (350, 498, 500)
          for mode in ('reference', 'delayed', 'stall', 'faster', 'down', 'cap')]
    print(sum(ok), 'of', len(ok))
    assert all(ok)
    print('PASS sustained IRQ period recovery and polyphony')
