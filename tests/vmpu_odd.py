"""Half-rate output across odd block boundaries, on the linked synth."""
from pathlib import Path
import struct
import sys
from opl_runtime import CW
from vmpu_polyphony import PCM, Synth

def start(limit, end=0, sign=1):
    a = Synth(Path(sys.argv[1]))
    a.start(limit)
    r = a.get(a.preset+24)
    if end:
        a.put(r, 0)
        a.put(r+20, end)
    a.u.mem_write(a.get(a.ts+4), struct.pack('<h', sign*16384)*8192)
    a.notes(1, 61)
    a.set(CW, 0x27f)
    return a

def render(a, n, mix=0):
    a.u.mem_write(PCM, struct.pack('<h', mix)*(2*n)+b'END!')
    a.call('VMPU_GenSamples', PCM, n, 48000, int(bool(mix)))
    assert a.reg(CW) == 0x27f and a.u.mem_read(PCM+4*n, 4) == b'END!'
    return struct.unpack('<'+'hh'*n, a.u.mem_read(PCM, 4*n))

for limit in (128, 256):
    for sign in (1, -1):
        a = start(limit, sign=sign)
        render(a, 1)
        assert a.get('vmpu_has_carry')
        a.notes(11)
        a.call('VMPU_BeginPeriod', 0, 1)
        before = [a.count(i) for i in (2, 4, 8, 9)]
        render(a, 0)
        assert a.get('vmpu_has_carry')
        out = render(a, 1, sign*30000)
        assert out == (32767 if sign > 0 else -32768,)*2
        after = [a.count(i) for i in (2, 4, 8, 9)]
        print(limit, sign, 'render/steals/cost/selected', before, after)
        assert before == after and a.active() == 12 and not a.get('vmpu_has_carry')
        render(a, 2)
        assert a.count(4) == 8  # genuine synthesis still enforces the budget
    ref = render(start(limit, 4), 12)
    assert ref[14] and ref[16] and not any(ref[18:])
    for parts in ((7, 1, 4), (7, 5), (8, 4), (1,)*12):
        a = start(limit, 4)
        out = ()
        for n in parts:
            out += render(a, n) if a.call('VMPU_IsActive') else (0,)*(2*n)
        assert out == ref, (parts, out, ref)
        assert not a.active() and not a.call('VMPU_IsActive')
    a = start(limit, 4)
    render(a, 7)
    a.resize(limit)
    assert a.call('VMPU_IsActive')  # changing the limit keeps the bank live
    a.call('VMPU_Disable', 0)
    assert not a.call('VMPU_IsActive')
    a.resize(limit)
    assert not a.call('VMPU_IsActive')
    assert not any(render(a, 4))
    print('PASS', limit, 'end of note, idle and reset')
