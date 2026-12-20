"""Exercise a linked DJGPP SBGEODE ISR in a flat 32-bit x86 address space.

The matching linker map locates the LTO functions. No DOS, DPMI startup,
hardware timing or actual interrupt delivery is simulated. This checks frame
counts and synth continuity, not the frequency response of the resampler.
"""
import argparse
import hashlib
import re
import struct
from pathlib import Path

from unicorn import Uc, UC_ARCH_X86, UC_MODE_32, UC_HOOK_INTR, UC_HOOK_CODE
from unicorn.x86_const import (UC_X86_REG_EAX, UC_X86_REG_EBX, UC_X86_REG_ESP,
                               UC_X86_REG_EIP, UC_X86_REG_FPCW)

STACK, STOP = 0x380000, 0x3f0000
TSF, PRESET, REGION, VOICE, WAVE = range(0x180000, 0x185000, 0x1000)
PCM, SCRATCH = 0x190000, 0x191000
RELEASE = '97df10a4661b36ec2347fcc2c1f4e9d7c592177dde708ff06089febbb1b384f4'


def words(*values):
    return struct.pack('<' + 'I' * len(values), *values)


class Driver:
    def __init__(self, exe, symbols, midi, filt, card=6):
        self.sym = symbols
        u = self.u = Uc(UC_ARCH_X86, UC_MODE_32)
        u.mem_map(0, 0x400000)
        # DJGPP's MZ stub precedes a COFF executable with zero-filled BSS.
        coff = exe.index(b'\x4c\x01\x03\x00', 512)
        sections = coff + 20 + struct.unpack_from('<H', exe, coff + 16)[0]
        for i, expected in enumerate((b'.text', b'.data')):
            name, _, va, size, offset = struct.unpack_from('<8sIIII', exe, sections + i*40)
            assert name.rstrip(b'\0') == expected
            u.mem_write(va, exe[coff+offset:coff+offset+size])
        u.hook_add(UC_HOOK_INTR, self.interrupt)
        self.fault = None
        self.irqs = self.writes = self.consumed = 0
        # Stub only the boundaries with DJGPP, hardware and the game's ISR.
        for name, result in [('AU_cardbuf_space', 288*4), ('AU_setmixer_one', 0),
                             ('pds_delay_10us', 0), ('UntrappedIO_OUT', 0),
                             ('MAIN_InvokeIRQ', 0), ('AU_writedata', 0), ('DPMI_LMemcpy', 0)]:
            u.mem_write(symbols[name], b'\xb8' + words(result) + b'\xc3')
        for name in ('MAIN_InvokeIRQ', 'AU_writedata', 'DPMI_LMemcpy'):
            u.hook_add(UC_HOOK_CODE, self.observe, name, symbols[name], symbols[name])
        u.reg_write(UC_X86_REG_FPCW, 0x027f)
        u.mem_write(symbols['aui'] + 20, words(48000))
        self.card = card
        options = {b'/OPL': 0, b'/T': card, b'/FILT': filt, b'/VMPU': 64 if midi else 0}
        for addr in range(symbols['MAIN_Options'], symbols['MAIN_Options']+16*40, 16):
            key = bytes(u.mem_read(self.read(addr), 12)).split(b'\0')[0]
            if key in options:
                u.mem_write(addr+8, words(options.pop(key)))
            if not options:
                break
        assert not options
        ext = symbols['MAIN_SbemuExtFun']
        u.mem_write(ext, words(0, 0, symbols['VDMA_WriteData'], symbols['VDMA_GetCounter']))
        self.call('SBEMU_Init', 5, 1, 5, {5: 0x302, 6: 0x405}[card], 1, ext)
        self.call('VDMA_Virtualize', 1, 1)
        for value in (1, 0):
            self.call('SBEMU_DSP_Reset', 0x226, value)
        assert self.call('SBEMU_DSP_Read', 0x22a) & 255 == 0xaa
        if midi:
            self.note_on()

    def note_on(self):
        # One synthetic instrument in the DJGPP layout of sbemu/tsf.h.
        # Skip SF2 parsing and allocation, use the driver's note and render code.
        put = self.u.mem_write
        put(self.sym['tsfrenderer'], words(TSF))
        put(TSF, words(PRESET, WAVE, VOICE, 0, 1, 1, 1))
        put(PRESET+24, words(REGION, 1))
        put(REGION, words(0, 24000, 0x7f007f00, 0, 0, 1023, 0, 0, 0, 0, 60, 100))
        put(REGION+72, struct.pack('<f', 1.0))  # ampenv.sustain
        put(REGION+124, words(13500))  # initialFilterFc
        put(VOICE, words(0xffffffff))
        put(WAVE, struct.pack('<hh', 8192, -4096)*512)
        self.call('tsf_set_output', TSF, 0, 24000, 0)
        assert self.call('tsf_note_on', TSF, 0, 60, 0x3f800000) == 1
        assert self.call('tsf_active_voice_count', TSF) == 1

    def read(self, address):
        return int.from_bytes(self.u.mem_read(address, 4), 'little')

    def observe(self, u, addr, size, name):
        if name == 'DPMI_LMemcpy':
            dst, src, n = struct.unpack('<III', u.mem_read(u.reg_read(UC_X86_REG_ESP)+4, 12))
            assert src == 0x1000 + self.consumed
            self.consumed += n
            u.mem_write(dst, bytes(u.mem_read(src, n)))
        elif name == 'MAIN_InvokeIRQ':
            assert u.reg_read(UC_X86_REG_EAX) & 255 == 5  # LTO regparm
            self.irqs += 1
        else:
            self.writes += 1

    def interrupt(self, u, vector, data):
        ip = u.reg_read(UC_X86_REG_EIP)
        self.fault = (vector, hex(ip), u.mem_read(ip, 2).hex(), u.reg_read(UC_X86_REG_EBX))
        u.emu_stop()

    def call(self, name, *args):
        assert self.fault is None, self.fault
        u = self.u
        u.mem_write(STACK, words(STOP, *args))
        u.reg_write(UC_X86_REG_ESP, STACK)
        try:
            u.emu_start(self.sym[name], STOP, count=500000)
        except Exception as e:
            raise RuntimeError(f'{name} at {u.reg_read(UC_X86_REG_EIP):#x}') from e
        if not self.fault:
            assert u.reg_read(UC_X86_REG_EIP) == STOP, name
        return u.reg_read(UC_X86_REG_EAX)

    def telemetry(self, index):
        assert self.call('VMPU_Telemetry', index, SCRATCH) == 1
        return self.read(SCRATCH)

    def start(self, command, n, hz):
        self.u.mem_write(0x1000, bytes(range(100, 100+n)))
        for port, value in [(12, 0), (11, 0x49), (2, 0), (2, 16), (0x83, 0),
                            (3, n-1), (3, 0)]:
            self.call('VDMA_Write', port, value)
        rate = (0x40, {11025: 0xa5, 22050: 0xd2}[hz]) if self.card == 5 else (0x41, hz >> 8, hz & 255)
        for value in (*rate, 0xd1, command, n-1, 0):
            self.call('SBEMU_DSP_Write', 0x22c, value)
        assert self.call('VDMA_GetCounter', 1) == n
        assert self.call('SBEMU_GetSampleBytes') == n
        assert self.read(self.sym['SBEMU_SampleRate']) == hz
        self.length = n

    def period(self, consumed, frames, expect_de):
        prev_writes = self.writes
        cost = self.telemetry(8)
        render = self.telemetry(2)
        self.call('MAIN_Interrupt.part.0')
        done = consumed == self.length
        assert self.read(self.sym['VDMA_Index']+4) == self.consumed == consumed
        assert self.read(self.sym['VDMA_CurCounter']+4) == (65536 if done else self.length-consumed)
        assert self.read(self.sym['SBEMU_Pos']) == (0 if done else consumed)
        assert self.read(self.sym['SBEMU_Started']) == int(not done)
        assert self.irqs == int(done)
        if expect_de:
            # Actual release instruction is DIV EBX with a zero divisor.
            assert self.fault == (0, '0x42ffc', 'f7f3', 0), self.fault
            assert self.writes == prev_writes
            return
        assert self.fault is None, self.fault
        assert self.writes == prev_writes + 1
        assert self.read(self.sym['aui']+4) == 2*frames
        assert self.u.reg_read(UC_X86_REG_FPCW) == 0x027f
        if frames == 0:
            assert self.telemetry(8) == cost and self.telemetry(2) == render


def cases():
    # Each period specifies cumulative DMA bytes consumed and stereo frames out.
    for hz, first in ((11025, 5), (22050, 3)):
        for n in (1, 2, 3, 4):
            yield 5, 0x14, n, hz, 2, [(n, 0 if n < 4 else first)]
    for cmd, decoded in ((0x17, 4), (0x77, 3), (0x75, 2)):
        yield 5, cmd, 1, 11025, 2, [(1, 0)]
        for hz in (22050, 48000):
            yield 6, cmd, 1, hz, 2, [(1, 0)]
            second = decoded if hz == 48000 else (3 if decoded == 4 else 0)
            yield 6, cmd, 2, hz, 2, [(1, 0), (2, second)]
    for hz, first in ((11025, 5), (22050, 3), (44100, 2)):
        for n in (1, 2, 3, 4):
            yield 6, 0x14, n, hz, 2, [(n, 0 if n < 4 else first)]
        for filt in (0, 1):
            yield 6, 0x14, 1, hz, filt, [(1, first)]
    for n in (1, 2, 3, 4, 32):
        yield 6, 0x14, n, 48000, 2, [(n, n)]


def continuity(exe, symbols, insert_empty):
    d = Driver(exe, symbols, True, 2)
    output = bytearray()
    for n in (1, 0, 2, 3, 288):
        if n == 0:
            if not insert_empty:
                continue
            # A queued three-byte aftertouch message must be serviced even
            # when no sound is requested. Keep the pending half-rate frame.
            for byte in (0xa0, 60, 64):
                d.call('VMPU_MPU', 0x330, byte, 1)
            assert d.telemetry(3) == 0
            cost, render = d.telemetry(8), d.telemetry(2)
            before = d.u.mem_read(PCM, 16)
        d.call('VMPU_GenSamples', PCM, n, 48000, 0)
        assert not d.fault, d.fault
        assert d.u.reg_read(UC_X86_REG_FPCW) == 0x027f
        if n == 0:
            assert d.telemetry(3) == 3
            assert d.telemetry(8) == cost and d.telemetry(2) == render
            assert d.u.mem_read(PCM, 16) == before
        output.extend(d.u.mem_read(PCM, 4*n))
    assert any(output)
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    parser.add_argument('--expect-v1-fault', action='store_true',
                        help='require the published v1.0 binary and its exact divide errors')
    args = parser.parse_args()
    if not __debug__:
        parser.error('assertions are required, run without -O')
    exe = (args.build/'SBGEODE.EXE').read_bytes()
    digest = hashlib.sha256(exe).hexdigest()
    print('SHA256', digest)
    if args.expect_v1_fault:
        assert digest == RELEASE
    symbols = {}
    for line in (args.build/'link.map').read_text().splitlines():
        m = re.fullmatch(r'\s+0x([0-9a-f]+)\s+([\w.]+)\s*', line)
        if m:
            symbols[m[2].split('.lto_priv.')[0]] = int(m[1], 16)
    total = errors = 0
    for card, command, n, hz, filt, periods in cases():
        for midi in (False, True):
            d = Driver(exe, symbols, midi, filt, card)
            d.start(command, n, hz)
            total += 1
            print(f'T={card} DSP={command:02X} bytes={n} rate={hz} FILT={filt} MIDI={int(midi)}', end=' ')
            for consumed, frames in periods:
                d.period(consumed, frames, args.expect_v1_fault and midi and frames == 0)
                if d.fault:
                    errors += 1
                    print('#DE at', d.fault[1], 'DIV EBX, EBX=0', end=' ')
                    break
                print(f'frames={frames}', end=' ')
            print(f'DMA={d.consumed} IRQ={d.irqs}')
    stream = continuity(exe, symbols, False)
    if not args.expect_v1_fault:
        assert continuity(exe, symbols, True) == stream
        print('PASS empty render, MIDI queue, x87, cost and carry')
    print('Synth PCM SHA256', hashlib.sha256(stream).hexdigest())
    print(f'{total} cases, {errors} divide errors, {total-errors} completed')


if __name__ == '__main__':
    main()
