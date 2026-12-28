"""SB16 auto-init continuation through the actual DSP port traps."""
from pathlib import Path
import sys
from irq_delivery import IRQDriver


def check(path, mode, bits):
    a = IRQDriver(path, 5)
    a.mode(mode, int(mode == 'RM'))
    stop, resume, pause, restart = ((0xd9, 0x47, 0xd5, 0xd6) if bits == 16
                                    else (0xda, 0x45, 0xd0, 0xd4))

    def send(cmd):
        a.io(mode, 0x22c, cmd)

    def state(active, auto):
        assert bool(a.get('SBEMU_Started')) == active
        assert a.call('SBEMU_GetAuto') == auto

    def reset():
        for value in (1, 0):
            a.io(mode, 0x226, value)
        assert a.io(mode, 0x22a) == 0xaa
        send(resume)
        state(False, False)

    reset()
    a.begin_pcm(bits, True)
    send(stop ^ 3)  # other width
    for _ in range(32):
        send(resume)
    state(True, True)
    send(pause)
    send(resume)
    state(False, True)
    send(restart)
    a.call('SBEMU_SetPos', 8)
    send(stop)
    send(resume ^ 2)
    state(True, False)
    send(resume)
    assert a.get('SBEMU_Pos') == 8
    state(True, True)
    a.call('SBEMU_SetPos', 0)
    send(stop)
    a.period(5, bits//8)
    state(False, False)
    send(resume ^ 2)
    state(False, False)
    send(resume)
    for _ in range(3):
        a.period(5, bits//8)
        state(True, True)
    send(stop)
    a.begin_pcm(bits, False)
    a.period(5, bits//8)
    send(resume)
    state(False, False)
    a.begin_pcm(bits, True)
    send(stop)
    reset()
    assert a.call('SBEMU_GetUnknownCommands') == 0
    send(0x03)
    assert a.call('SBEMU_GetUnknownCommands') == 1
    print(f'PASS {mode} {bits}-bit: exit, resume, repeated commands, pause, reset, single, S18')


if __name__ == '__main__':
    if not __debug__ or len(sys.argv) != 2:
        raise SystemExit('python3 dsp_auto.py BUILD')
    for mode in ('RM', 'PM'):
        for bits in (8, 16):
            check(Path(sys.argv[1]), mode, bits)
