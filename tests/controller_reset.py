"""Verify controller reset on a sounding and a subsequent SoundFont note."""
from pathlib import Path
import math
import struct
import sys

from vmpu_polyphony import PCM, Synth


def check(path, ch, wheel, method, custom):
    a = Synth(path)
    a.start(128)
    a.put(a.get(a.preset+24)+28, 4031)  # 84 complete cycles, inclusive loop end
    wave = struct.pack('<8192h', *(round(4000*math.sin(i*math.pi/24)) for i in range(8192)))
    a.u.mem_write(a.get(a.ts+4), wave)
    p = a.get(a.ts+12) + 12 + 44*ch
    other = (ch+1) % 16
    q = a.get(a.ts+12) + 12 + 44*other
    def render():
        a.call('VMPU_GenSamples', PCM, 288, 48000, 0)
        return struct.unpack('<576h', bytes(a.u.mem_read(PCM, 1152)))[::2]
    def freq():
        data = sum((render() for _ in range(6)), ())
        peaks = [i for i in range(1, len(data)) if data[i-1] <= 0 < data[i]]
        return round(48000*(len(peaks)-1)/(peaks[-1]-peaks[0]), 1)
    cc = 0xb0 + ch
    a.send(0xe0+other, 10, 42, cc, 7, 89, 10, 30)
    if custom:
        a.send(cc, 101, 0, 100, 0, 6, 12, 100, 2, 6, 65)
    a.send(0x90+ch, 60, 100)
    render()
    original = freq()
    a.send(0xe0+ch, wheel & 127, wheel >> 7)
    render()
    before = freq()
    old = bytes(a.u.mem_read(p+6, 4))
    if method == 'reset':
        a.send(cc, 121, 0)
    else:
        a.call('VMPU_MPU', 0x331, 5, 1)
    render()
    after = freq()
    a.send(0x80+ch, 60, 0)
    for _ in range(4):
        render()
    assert not a.active()
    a.send(0x90+ch, 60, 100)
    render()
    new = freq()
    bend = a.get(p+4, 2)
    pitch = struct.unpack('<ff', bytes(a.u.mem_read(p+28, 8)))
    print(ch, wheel, method, custom, original, before, after, new, bend, pitch)
    assert abs(before-original) > 20 and not a.requests
    assert bytes(a.u.mem_read(p+6, 4)) == old
    assert a.get(p+12, 2) == 65535
    assert a.get(q+4, 2) == (8192 if method == 'stop' else 5386)
    assert bend == 8192 and pitch == ((12, 1) if custom else (2, 0))
    assert max(abs(new-original), abs(after-original)) < 2


def run(path):
    bad = []
    for ch in range(16):
        for custom in (False, True):
            for method in ('reset', 'stop'):
                try:
                    check(path, ch, 16383 if ch % 2 else 0, method, custom)
                except AssertionError:
                    bad.append((ch, method, custom))
    assert not bad, (len(bad), 'failures out of 64', bad[:2])
    print('PASS 64 controller resets, all channels, current and new notes')


if __name__ == '__main__':
    run(Path(sys.argv[1]))
