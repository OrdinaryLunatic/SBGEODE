"""Exercise the GEO1 OPL/MIDI counters in a linked driver, including RM and PM writes."""
import sys
from pathlib import Path

from opl_runtime import words
from vmpu_polyphony import Synth


class Mixer(Synth):
    def __init__(self, path):
        super().__init__(path)
        self.boot(1)
        self.start(128)
        self.put(self.s['aui']+136, 288)

    def query(self, selector, valid=True, geode=True):
        r = self.s['MAIN_TSRREG']
        fn = self.get('MAIN_TSR_INT_FNO') << 8
        self.put(r+16, selector, 0, 0, fn+3, int(valid))
        # Use a dummy card only for AMIS. Keep real port I/O disabled in the ISR.
        a = self.s['aui']
        saved = bytes(self.u.mem_read(a+164, 8))
        self.put(a+164, self.s['GEODE_sndcard_info'] if geode else 0, 0x1a0000)
        self.call('MAIN_TSR_Interrupt')
        self.u.mem_write(a+164, saved)
        assert (self.get(r+32, 2) & 1) == int(not valid), selector
        if valid:
            assert self.get(r+20) == 0x47454f31
            return self.get(r+28)

    def check_mix(self, *expected):
        current = tuple(self.query(i) for i in range(30, 39))
        assert current == expected, (current, expected)
        assert current[0] == sum(current[1:4])

    def tick(self, n=1):
        for _ in range(n):
            self.call('MAIN_Interrupt.part.0')

    def reg_write(self, reg, value, mode='PM', base=0x388):
        self.io(mode, base, reg)
        self.io(mode, base+1, value)


def windows(path):
    a = Mixer(path)
    a.put(a.s["MAIN_CPUMHz"], 300)  # Force the protected MIDI-only path.
    assert a.query(0) == 2
    for i in range(1, 30):
        a.query(i)
    for i in (39, 255, 65535):
        a.query(i, valid=False)
    a.query(30, valid=False, geode=False)
    a.note(True)
    a.tick()
    a.check_mix(*([0]*9))
    a.send(0x90, 60, 100)
    a.tick(3)
    a.check_mix(3, 3, 0, 0, 864, 1, 0, 0, 0)
    a.reg_write(0xb0, 0x32)  # same gate, different frequency
    a.reg_write(0xb0, 0x11, 'RM', 0x220)
    a.tick(2)
    a.check_mix(5, 3, 2, 0, 1440, 1, 0, 1, 0)
    # Re-key twice without letting a mixer interrupt run in between.
    for mode, base in [('RM', 0x388), ('PM', 0x228)]:
        a.reg_write(0xb0, 0x31, mode, base)
        a.reg_write(0xb0, 0x11, mode, base)
    a.check_mix(5, 3, 2, 0, 1440, 1, 2, 3, 2)
    a.reg_write(0xb8, 0x31, 'PM', 0x38a)
    a.tick()
    a.reg_write(0xb8, 0x11, 'RM', 0x38a)
    a.check_mix(6, 4, 2, 0, 1728, 2, 3, 4, 3)
    a.change(VMPU=0)
    a.reg_write(0xb1, 0x31)
    a.tick()
    a.check_mix(6, 4, 2, 0, 1728, 2, 3, 4, 3)
    print('PASS GEO1 old/new selectors, RM/PM, SB aliases, high bank, re-key, held and tail, disable')


def rhythm(path):
    a = Mixer(path)
    a.put(a.s["MAIN_CPUMHz"], 300)  # Force the protected MIDI-only path.
    a.send(0x90, 60, 100)
    a.tick()
    a.check_mix(*([0]*9))  # MIDI alone
    a.reg_write(0xbd, 0x20)
    a.tick()
    a.check_mix(1, 0, 0, 1, 288, 0, 0, 0, 0)
    a.reg_write(0xbd, 0x3f)
    a.reg_write(0xbd, 0xff)  # only depth bits changed
    a.tick(2)
    a.reg_write(0xbd, 0x1f)  # rhythm off, all five triggers released
    a.tick()
    a.check_mix(4, 2, 1, 1, 1152, 5, 5, 5, 5)
    a.reg_write(0xb2, 0x31)
    a.change(FMQ=1)
    a.tick()
    a.reg_write(0xb2, 0x11)
    a.check_mix(4, 2, 1, 1, 1152, 5, 6, 5, 5)
    a.reg_write(0xb2, 0x31)
    a.tick()
    a.check_mix(5, 3, 1, 1, 1152, 6, 7, 5, 5)
    print('PASS rhythm mode alone, percussion edges, OPL reset, totals and longest run retained')


def boundaries(path):
    a = Mixer(path)
    a.put(a.s["MAIN_CPUMHz"], 300)  # Force the protected MIDI-only path.
    a.send(0x90, 60, 100)
    a.tick()
    a.reg_write(0xb0, 0x31)
    a.reg_write(0xb0, 0x11)
    a.tick()
    a.check_mix(0, 0, 0, 0, 0, 0, 1, 1, 1)
    # Control the AU stub's available bytes, including an empty service.
    for frames in (13, 0, 97):
        a.u.mem_write(a.s['AU_cardbuf_space']+1, words(4*frames))
        a.u.ctl_flush_tb()
        a.reg_write(0xb1, 0x31)
        a.tick()
    a.check_mix(2, 2, 0, 0, 110, 1, 2, 1, 1)
    a.send(0x80, 60, 0)
    for _ in range(10):
        a.tick()
        if not a.active():
            break
    assert not a.active()
    a.tick()
    snapshot = [a.query(i) for i in range(30, 39)]
    a.reg_write(0xb1, 0x11)
    a.tick()
    a.check_mix(*snapshot)
    assert not a.requests
    print('PASS sub-period pulse, variable and empty periods, natural release, no allocation')


if __name__ == '__main__':
    for test in (windows, rhythm, boundaries):
        test(Path(sys.argv[1]))
