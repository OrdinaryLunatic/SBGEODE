"""Unicorn tests for VMPU on a linked DJGPP build. No external bank or audio device.

Use the real DJGPP allocator, MIDI parser, synth, limiter, TSR and ISR. Supply a
silent two-region preset at the SF2 file boundary. Structure offsets are those
of the 32-bit tsf.h build. All generated samples stay in the guest.
"""
from pathlib import Path
import struct
import sys

from unicorn import UC_HOOK_CODE
from opl_runtime import Driver, AX, SP, STACK, STOP, IP, BUF, words

PCM = 0x150000
STRIDE = 364
CAPACITY = 256


class Synth(Driver):
    def __init__(self, path):
        super().__init__(path)
        self.requests = []
        self.deny = None
        for key in ('realloc', 'malloc'):
            self.u.hook_add(UC_HOOK_CODE, self.allocate, key, self.s[key], self.s[key])

    def event(self, u, addr, size, name):
        if name == 'DPMI_LStricmp' and self.get(self.reg(SP)+4) == BUF+2048:
            # A client requests a different SoundFont in the rollback test.
            self.set(AX, 1)
            self.set(IP, self.get(self.reg(SP)))
            self.set(SP, self.reg(SP)+4)
            return
        super().event(u, addr, size, name)

    def allocate(self, u, p, size, key):
        sp = self.reg(SP)
        n = self.get(sp + (8 if key == 'realloc' else 4))
        self.requests.append((key, n))
        if self.deny == key:
            self.set(AX, 0)
            self.set(SP, sp+4)
            self.set(IP, self.get(sp))

    def parse(self, voices, share=None):
        for name, result in (('DPMI_Init', 0), ('QEMM_GetVersion', 0x703),
                             ('HDPMIPT_Detect', 1), ('getenv', 0), ('MAIN_CPrintf', 0),
                             ('putchar', 0), ('puts', 0), ('printf', 0), ('__main', 0)):
            if name in self.s:
                self.u.mem_write(self.s[name], b'\xb8'+words(result)+b'\xc3')
        args = ['SBGEODE.EXE']
        if share is not None:
            args.append('/MSHARE='+str(share))
        if voices is not None:
            args.append('/VMPU'+('' if voices == '' else '='+str(voices)))
        ptrs = [BUF+128+i*80 for i in range(len(args))]
        for p, arg in zip(ptrs, args):
            self.u.mem_write(p, arg.encode()+b'\0')
        self.put(BUF, *ptrs, 0)
        self.put(STACK-4, STOP, len(args), BUF)
        self.set(SP, STACK-4)
        self.u.hook_add(UC_HOOK_CODE, lambda u,*_:u.emu_stop(), None, STOP, STOP)
        end = self.s['MAIN_TSR_InstallationCheck']
        self.u.emu_start(self.s['main'], end, count=1000000)
        if self.reg(IP) == STOP:
            assert self.reg(AX) != 0
            return None
        assert self.reg(IP) == end
        return self.get(self.opt['VMPU']), self.get(self.opt['MSHARE'])

    def start(self, limit, deny=None):
        def block(n):
            p = self.call('malloc', n)
            assert p
            self.u.mem_write(p, bytes(n))
            return p
        self.ts = block(132000)
        self.preset = block(32)
        regions = block(2*176)
        wave = block(16384)
        self.put(self.ts, self.preset, wave, 0, 0, 1, 0, 0)
        self.put(self.preset+24, regions, 1)
        for r in [regions, regions+176]:
            self.put(r, 1, 24000, 0x7f007f00, 0, 0, 6000, 0, 4096, 0, 0, 60, 100)
            self.put(r+72, 0x3f800000)
            self.put(r+124, 13500)
        self.u.mem_write(self.s['tsf_load_filename'], b'\xb8'+words(self.ts)+b'\xc3')
        self.put(self.opt['VMPU'], limit)
        self.deny = deny
        result = self.call('VMPU_Init', 0x330, self.opt['VMPU'], 48000, self.get(self.opt['VMSF']))
        self.deny = None
        if deny:
            assert not result and not self.get('tsfrenderer'), (deny,self.requests)
            return
        assert result and self.get('tsfrenderer') == self.ts
        assert self.get(self.ts+20) == limit and self.get(self.ts+24) == CAPACITY
        assert [n for kind,n in self.requests if kind=='realloc'] == [STRIDE*CAPACITY]
        self.pool = self.get(self.ts+8)
        assert self.pool and self.get(self.ts+12)
        self.requests.clear()

    def active(self):
        return self.call('tsf_active_voice_count', self.ts)

    def count(self, i):
        assert self.call('VMPU_Telemetry', i, BUF+1024)
        return self.get(BUF+1024)

    def notes(self, n, key=60):
        for _ in range(n):
            assert self.call('tsf_note_on', self.ts, 0, key, 0x3f800000)

    def send(self, *data):
        for v in data:
            self.call('VMPU_MPU', 0x330, v, 1)

    def resize(self, n):
        assert self.call('VMPU_Reset', 0x330, n, 48000, 0)
        assert self.get(self.ts+8) == self.pool and self.get(self.ts+24) == CAPACITY
        assert self.get(self.ts+20) == n and not self.requests


def arguments(path):
    for v in (None, '', 0, 1, 32, 33, 48, 64, 96, 128, 255, 256, -1, 2, 31, 257, 'xyz'):
        expected = 0 if v in (None,0) else 128 if v in ('',1) else v
        valid = isinstance(expected,int) and (expected == 0 or 32 <= expected <= 256)
        assert Synth(path).parse(v) == ((expected,10) if valid else None), v
    for s in range(3,16):
        assert Synth(path).parse(32,s) == ((32,s) if 4 <= s <= 14 else None)
    print('PASS /VMPU and /VMPU=1 select 128, explicit limits, /MSHARE default 10 and boundaries')


def limits(path):
    for n in (32, 48, 64, 96, 128, 255, 256):
        a = Synth(path)
        a.start(n)
        a.notes(n)
        assert a.active() == n
        a.notes(1,61)
        assert a.active() == n and a.count(10) == a.count(11) == 1
        a.call('tsf_note_off', a.ts, 0, 60)
        a.notes(1,61)
        assert a.active() == n and a.count(10) == 1
        assert sum(a.get(a.pool+i*STRIDE+4)==61 for i in range(n)) == 1
        assert not a.requests
    a = Synth(path)
    a.start(256)
    a.notes(256)
    # A quiet voice in the last usable slot must participate in selection.
    a.u.mem_write(a.pool+255*STRIDE+44,struct.pack('<f', -90.0))
    a.resize(255)
    assert a.active() == 255 and a.get(a.pool+255*STRIDE) == 0xffffffff
    assert all(a.get(a.pool+i*STRIDE+44) != 0xc2b40000 for i in range(255))
    a.resize(32)
    assert a.active() == 32
    a.resize(256)
    assert a.active() == 32
    a.notes(224)
    assert a.active() == 256
    print('PASS 256 reserved slots, hard limits, release reuse, last slot and resize')


def layers(path):
    a = Synth(path)
    a.start(33)
    a.put(a.preset+28, 2)
    a.notes(16)
    assert a.active() == 32
    a.notes(1,61)
    assert a.active() == 32 and a.count(10) == 1 and a.count(11) == 2
    a.call('tsf_note_off', a.ts, 0, 60)
    a.notes(1,61)
    assert a.active() == 32 and a.count(10) == 1
    a.resize(256)
    a.notes(112)
    assert a.active() == 256
    a.resize(33)
    assert a.active() == 32
    from collections import Counter
    idx = Counter(a.get(a.pool+i*STRIDE+64) for i in range(32))
    assert len(idx) == 16 and set(idx.values()) == {2}
    print('PASS stereo groups preserved on admission, release reuse and reduction')


def telemetry(path):
    a = Synth(path)
    a.start(33)
    a.put(a.preset+28, 2)
    a.notes(17)
    a.call('VMPU_GenSamples', PCM, 288, 48000, 0)
    # card_handler offset in the 32-bit au_cardinfo_s used by this driver.
    a.put(a.s['aui']+164, a.s['GEODE_sndcard_info'])
    regs = a.s['MAIN_TSRREG']
    fn = a.get('MAIN_TSR_INT_FNO') << 8
    for sel, expected in [(0x13, 32), (0x1b, 32), (0x1c, 1), (0x1d, 2)]:
        a.put(regs+16, sel, 0, 0, fn+3, 1)
        a.call('MAIN_TSR_Interrupt')
        assert not a.get(regs+32, 2)&1 and a.get(regs+20) == 0x47454f31
        assert a.get(regs+28) == expected, sel
    print('PASS Geode TSR voice peaks and rejected notes/layers')


def failures(path):
    for deny in ('realloc','malloc'):
        a = Synth(path)
        a.start(64,deny)
        a.requests.clear()
        a.send(0x90,60,110)
        a.call('VMPU_GenSamples',PCM,288,48000,0)
        assert not a.call('VMPU_IsActive') and not a.requests
    print('PASS voice and channel allocation failures, no lazy ISR allocation')

    a = Synth(path).boot(1)
    a.start(64)
    a.notes(1)
    for invalid in (dict(VMPU=31), dict(VMPU=257), dict(MSHARE=3), dict(MSHARE=15)):
        a.change(fail=True, **invalid)
    a.u.mem_write(BUF+2048, b'BAD.SF2\0')
    a.put(BUF+2100, 64)
    a.u.mem_write(BUF+2104, bytes(64))
    a.change(fail=True, VMSF=BUF+2048, VMSFBF=BUF+2100)
    assert a.get('tsfrenderer') == a.ts and a.active() == 1
    assert a.get(a.ts+8) == a.pool and a.get(a.ts+20) == 64
    a.change(VMPU=0)
    a.failure = (6, 0x330)
    a.change(fail=True, VMPU=64)
    assert not a.get('tsfrenderer') and 0x330 not in a.pm_ports() | a.qpi
    a.change(VMPU=64)
    assert a.get('tsfrenderer') == a.ts and not a.active()
    print('PASS invalid resident limits, bad SoundFont and PM port rollback')


def runtime(path):
    a = Synth(path).boot(1)
    a.start(64)
    a.note()
    a.send(0x90,60,100)
    assert a.call('VMPU_IsActive') and a.active() == 1
    a.change(VMPU=32, MSHARE=4)
    assert a.get('vmpu_isr_share') == 4 and a.get(a.ts+20)==32 and a.active()==1
    a.change(VMPU=128, MSHARE=14)
    assert a.get('vmpu_isr_share') == 14 and a.get(a.ts+20)==128
    a.call('VMPU_GenSamples', PCM, 1, 48000, 0)
    assert a.get('vmpu_has_carry')
    a.send(0x90,60,100,0xf0,0x7e)
    assert a.get('midi_ptr') and a.get('midi_available_ptr')
    assert not a.requests
    a.change(VMPU=0)
    assert not a.call('VMPU_IsActive') and not a.get('tsfrenderer')
    assert all(not a.get(k) for k in ('midi_ptr','midi_available_ptr','vmpu_has_carry'))
    assert not a.get('vmpu_prev') and not a.get('vmpu_carry')
    a.change(VMPU=64, MSHARE=10)
    assert a.get('tsfrenderer') == a.ts and not a.active()
    assert a.get(a.ts+8)==a.pool and a.get(a.ts+20)==64
    assert 0x330 in a.pm_ports() and 0x330 in a.qpi
    a.requests.clear()
    for ch in range(16):
        a.send(0xb0+ch,121,0,0x90+ch,60,100)
    a.call('VMPU_GenSamples',PCM,288,48000,0)
    assert not a.requests and 0 < a.count(9) <= 64
    print('PASS resident settings, disable, clear queue, cached bank and 16 channels')


def queue_budget(path):
    """A deep queue may get extra time, but must leave room for synthesis.

    Give each RDTSC in the parser a fixed 10000-cycle step across a wrap.
    Check the amount consumed relative to the normal path, not wall time.
    """
    import re
    from unicorn.x86_const import UC_X86_REG_EDX

    def first_batch(limit, size):
        a = Synth(path)
        a.start(limit)
        ticks = [0]
        def advance(u, addr, length, _):
            assert length == 2
            a.set(AX, ticks[0] & 0xffffffff)
            a.set(UC_X86_REG_EDX, 0)
            a.set(IP, addr + length)
            ticks[0] += 10000

        start, end = a.s['VMPU_Process_Messages'], a.s['VMPU_IsActive']
        assert 0 < end - start < 0x4000
        for m in re.finditer(b'\x0f\x31', bytes(a.u.mem_read(start, end - start))):
            ip = start + m.start()
            a.u.hook_add(UC_HOOK_CODE, advance, None, ip, ip)

        # Seed a complete queue. Two-byte messages position the boundary.
        programs = (-size) % 3
        data = bytes([0xc0, 0])*programs + bytes([0x90, 60, 90])*((size - 2*programs)//3)
        assert len(data) == size
        a.u.mem_write(a.s['midi_buffer'], data)
        a.put(a.s['midi_ptr'], size)
        a.put(a.s['midi_available_ptr'], size)
        batches = []
        while a.get('midi_ptr'):
            before = a.get('midi_ptr')
            ticks[0] = 0xffff0000
            a.call('VMPU_BeginPeriod', ticks[0], 3000000)
            a.call('VMPU_IsActive')
            left = a.get('midi_ptr')
            assert left == a.get('midi_available_ptr') and 0 <= left < before and left % 3 == 0
            if left:
                assert bytes(a.u.mem_read(a.s['midi_buffer'], left)) == data[-left:]
            assert a.active() <= limit and not a.requests
            batches.append(before - left)
            assert len(batches) < 200
        assert a.count(3) == size and a.count(6) == len(batches) - 1
        return batches[0]

    for limit in (128, 256):
        low, edge, high, full = [first_batch(limit, n) for n in (2047, 2048, 2049, 4092)]
        assert abs(low - edge) <= 4 and high == full
        assert edge < high <= edge * 5 // 4, (limit, low, edge, high, full)
    print('PASS VMPU bounded catch-up, 2048-byte boundary, full queue and TSC wrap')


if __name__ == '__main__':
    if not __debug__ or len(sys.argv) != 2:
        raise SystemExit('python3 vmpu_polyphony.py BUILD')
    for check in (arguments, limits, layers, telemetry, failures, runtime, queue_budget):
        check(Path(sys.argv[1]))
