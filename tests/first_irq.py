"""First queued SoundFont chord after a missed hardware period."""
from pathlib import Path
import re
import sys
from opl_midi import Mixer
from opl_runtime import AX, DX, IP, UC_HOOK_CODE, words
from vmpu_polyphony import PCM


def render(path, size, voices, mix=False, warm=False, share=10, used=0):
    a = Mixer(path)
    a.put(a.s['MAIN_CPUMHz'], 498)
    a.u.mem_write(a.get(a.ts+4), b'\x00\x01'*8192)
    t = 0xff000000

    def clock(u, addr, n, data):
        if n == 2:
            a.set(AX, t & 0xffffffff)
            a.set(DX, t >> 32)
            a.set(IP, addr+2)

    for m in re.finditer(b'\x0f\x31', bytes(a.u.mem_read(0x2000, 0x60000))):
        x = m.start()+0x2000
        a.u.hook_add(UC_HOOK_CODE, clock, None, x, x)
    a.u.ctl_flush_tb()
    a.call('VMPU_SetIsrShare', share)
    fill = b'\xf0\x02\x0a\xf0'

    def tick(n):
        nonlocal t
        t += n*2988000//288
        if mix:
            a.u.mem_write(PCM, fill*n)
            a.call('VMPU_BeginPeriod', t & 0xffffffff, 2988000)
            if a.call('VMPU_IsActive'):
                t += used
                a.call('VMPU_GenSamples', PCM, n, 48000, 1)
            return bytes(a.u.mem_read(PCM, 4*n))
        a.u.mem_write(a.s['AU_cardbuf_space']+1, words(n*4))
        a.u.ctl_flush_tb()
        a.tick()
        return bytes(a.u.mem_read(a.s['MAIN_PCM'], 4*n))

    tick(288)
    for key in range(voices):
        a.send(0x90, 48+key, 80)
    if warm:
        tick(288)
    block = tick(size)
    used = 0
    cuts = a.count(4)
    rest = tick(288)+tick(288)
    assert not a.requests
    return block, rest, cuts, a.active()


def test(path):
    for mix in (False, True):
        prefix = b'\xf0\x02\x0a\xf0' if mix else bytes(4)
        ref, cont, cuts, active = render(path, 288, 19, mix)
        assert not cuts and active == 19 and ref != prefix*288
        for n in (576, 864, 1152):
            pcm, tail, lost, held = render(path, n, 19, mix)
            print(n, mix, lost, held)
            assert (lost, held) == (0, 19)
            assert pcm == prefix*(n-288) + ref and tail == cont
            # Short periods, a light chord or an already playing synth
            # must continue to use the full buffer, without a silent prefix.
            assert render(path, n, 5, mix)[0][:288*4] != prefix*288
            assert render(path, n, 19, mix, warm=True)[0][:288*4] != prefix*288
        assert render(path, 576, 19, mix, share=4)[2] > 0
    # Captured late first refill. Control the elapsed part of this ISR only.
    block, cont, cuts, active = render(path, 538, 19, True, used=789787)
    print('late 538', cuts, active)
    assert (cuts, active) == (0, 19)
    assert block[:312*4] == prefix*312 and block[312*4:] != prefix*226
    print('PASS delayed first IRQ, existing PCM, continuation, warm mix and limited budget')


if __name__ == '__main__':
    test(Path(sys.argv[1]))
