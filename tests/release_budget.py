"""Check actual TSF release lengths in the linked time limiter."""
from pathlib import Path
import struct, sys, hashlib
from vmpu_polyphony import Synth, PCM, STRIDE

def trial(path, limit, ms, event, blocks, limited):
    a = Synth(path)
    a.start(limit)
    region = a.get(a.preset+24)
    a.u.mem_write(region+76, struct.pack('<f', ms/1000))
    a.u.mem_write(a.get(a.ts+4), b'\x00\x40'*8192)
    if event == 'group':
        a.put(region+12, 1)
    for i in range(12):
        a.send(0x90, 60+i, 100)
        a.call('VMPU_IsActive')
    assert a.active() == 12
    if event == 'off':
        for i in range(12):
            a.send(0x80, 60+i, 0)
            a.call('VMPU_IsActive')
    elif event == 'cc120':
        a.send(0xb0, 120, 0)
        a.call('VMPU_IsActive')
    n = a.get(a.pool+76+12)
    assert abs(n-24*(ms if ms and event == 'off' else 10)) <= 1, (n, event, ms)
    if limited:
        a.call('VMPU_BeginPeriod', 0, 1)
    pcm = bytearray()
    for b in blocks:
        a.call('VMPU_GenSamples', PCM, b, 48000, 0)
        pcm.extend(a.u.mem_read(PCM, b*4))
    assert any(pcm)
    active, cuts, keep = a.active(), a.count(4), a.count(9)
    print(limit, ms, event, blocks, limited, n, active, cuts, keep, hashlib.sha256(pcm).hexdigest()[:16])
    if not limited:
        return not cuts and active == (12 if n > 144 else int(event == 'group'))
    if n <= 64:
        return cuts == 0 and active == 0
    return cuts == 8 and keep == 4 and active == (4 if n > 144 else 0)

if __name__ == '__main__':
    print('limit ms event blocks limited remaining active stolen selected sha16')
    ok = [trial(Path(sys.argv[1]), l, m, e, b, t)
          for l in (32, 64, 128, 256)
          for m, e in ([(m,'off') for m in (0,1,1.5,5,10,100)] + [(100,'cc120'),(100,'group')])
          for b,t in [([288],False),([288],True),([1,3,23,261],True)]]
    print('passed', sum(ok), 'of', len(ok))
    assert all(ok)
