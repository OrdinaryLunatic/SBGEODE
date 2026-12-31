"""A polling MPU client must be able to terminate an oversized SysEx."""
import sys
from pathlib import Path
from opl_midi import Mixer


def check(path):
    a = Mixer(path)

    def ready():
        return not a.call('VMPU_MPU', 0x331, 0, 0) & 64

    def checked(data):
        for i, b in enumerate(data):
            if not ready():
                for _ in range(4):
                    a.tick()
                    if ready():
                        break
                assert ready(), ('stuck BUSY', i, a.get('midi_ptr'))
            a.send(b)
            if i % 256 == 255:
                a.tick()

    for size in (4091, 4092, 4093, 8194):
        checked(bytes([240, 125]) + bytes([1]) * (size - 3) + bytes([247]))
        a.tick(2)
        assert ready() and not a.get('midi_ptr')
        checked([0x90, 60, 100])
        a.tick()
        assert a.active()
        checked([0x80, 60, 0])
        a.tick(8)
        assert not a.active()
        print('PASS polling SysEx', size, 'and subsequent Note Off')

    # A completed prefix can still drain. Do not discard it to make room.
    a.send(0x90, 60, 100, 0xf0, 125, *([1] * 4087))
    assert a.get('midi_ptr') == 4092 and not ready()
    a.tick()
    assert ready() and a.active() and a.get('midi_ptr') == 4089
    a.send(1, 2, 3)
    assert ready() and a.get('midi_ptr') == 4092
    checked([0xf8, 0x80, 60, 0])
    assert a.get('midi_available_ptr') == 3
    a.tick(8)
    assert ready() and not a.active()
    a.send(0xf0, *([1] * 4091))
    assert ready()
    a.call('VMPU_MPU', 0x331, 0xff, 1)
    assert a.call('VMPU_MPU', 0x330, 0, 0) & 255 == 254
    assert ready() and not a.get('midi_ptr')
    print('PASS completed prefix, interrupting status, realtime and reset')


if __name__ == '__main__':
    check(Path(sys.argv[1]))
