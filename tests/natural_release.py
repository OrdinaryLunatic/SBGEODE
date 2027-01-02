"""Exercise the linked SoundFont limiter at the natural end of a release."""
import hashlib
import re
import struct
import sys
from pathlib import Path

from opl_runtime import AX, DX, IP, UC_HOOK_CODE
from vmpu_polyphony import Synth, PCM


def render(path, frames, remaining, layers, tails, work, attack=False):
    """Start 12 voices. Allow the first 'tails' layers to run out together."""
    synth = Synth(path)
    synth.start(128)
    first = synth.get(synth.preset + 24)
    synth.put(synth.preset + 28, layers)
    regions = [first + 176 * i for i in range(layers)]
    for region in regions:
        # The voice runs at 24 kHz. Avoid rounding below the integer boundary.
        synth.u.mem_write(region + 76, struct.pack('<f', (remaining + 0.25) / 24000))
    synth.u.mem_write(synth.get(synth.ts + 4), b'\x00\x04' * 8192)
    synth.notes(tails // layers)
    synth.call('tsf_note_off_all', synth.ts)
    if attack:
        for region in regions:
            synth.u.mem_write(region + 48, struct.pack('<f', 24.0))  # attenuation, dB
            synth.u.mem_write(region + 60, struct.pack('<f', 0.05))  # attack, seconds
    synth.notes((12 - tails) // layers, 61)
    assert synth.active() == 12 and synth.get(synth.pool + 88) == remaining

    if work is not None:
        # A deterministic time budget in voice-frames, not a CPU timing test.
        synth.call('VMPU_SetIsrShare', 8)
        period = 6000000
        now = period // 2 - synth.get('vmpu_cost') * work
        assert now >= 0

        def read_clock(u, pc, size, data):
            if size == 2:
                synth.set(AX, now)
                synth.set(DX, 0)
                synth.set(IP, pc + 2)

        for match in re.finditer(b'\x0f\x31', bytes(synth.u.mem_read(0x2000, 0x60000))):
            addr = match.start() + 0x2000
            synth.u.hook_add(UC_HOOK_CODE, read_clock, None, addr, addr)
        synth.call('VMPU_BeginPeriod', 0, period)

    synth.call('VMPU_GenSamples', PCM, frames * 2, 48000, 0)
    pcm = bytes(synth.u.mem_read(PCM, frames * 4))
    assert any(pcm)
    return synth.count(4), synth.active(), hashlib.sha256(pcm).digest()


def check(path):
    cases = 0
    for frames, remaining in [(144, 64), (144, 65), (144, 127), (144, 128),
                              (144, 129), (192, 100), (256, 129), (288, 220), (96, 65)]:
        for layers in (1, 2):
            for tails in (4, 12):
                end = min(frames, ((remaining + 63) // 64) * 64)
                work = frames * (12 - tails) + tails * end
                args = path, frames, remaining, layers, tails
                reference = render(*args, None)
                assert reference[:2] == (0, 12 - tails)
                assert render(*args, work) == reference, args
                cases += 1
    for layers in (1, 2):
        for tails in (4, 8, 10):
            args = path, 144, 120, layers, tails
            work = (12 - tails) * 144 + tails * 128
            reference = render(*args, None, True)
            assert reference[:2] == (0, 12 - tails)
            assert render(*args, work, True) == reference, args
            assert render(*args, work - 1, True)[0] > 0, args
            cases += 1
    print('PASS', cases, 'natural releases, layered voices and quiet attacks')


if __name__ == '__main__':
    check(Path(sys.argv[1]))
