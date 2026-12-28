"""Check a new format inside an IRQ and history-only resampling periods."""
from pathlib import Path
import sys
from irq_delivery import IRQDriver


class Change(IRQDriver):
    switch = False

    def dsp(self, *values):
        for value in values:
            self.io(self.client, 0x22c, value)

    def guest(self, irq, status):
        super().guest(irq, status)
        if self.switch:
            self.begin_pcm(16, True)
            self.dsp(0xb6, 0x30, 0x3f, 2)
            self.u.mem_write(0x24000, b'\x00\x30\x00\xd0'*144)


def check(path, mode):
    a = Change(path, 5)
    a.mode(mode, int(mode == 'RM'))
    a.switch = True
    a.begin_pcm(8, True)
    a.u.mem_write(0x24000, b'\x80'*288)
    a.dsp(0xc6, 0, 143, 0)
    a.period(5, 1)
    assert a.call('VDMA_GetIndex', 1) == 144
    assert a.call('VDMA_GetIndex', 5) == 0 and a.get('SBEMU_Pos') == 576
    x = memoryview(a.u.mem_read(a.get('aui'), 1152)).cast('h')
    assert not any(x[:288]) and x[288] > 0 > x[289]
    print('PASS', mode, 'D1 mono to H5 stereo, first new frame', tuple(x[288:290]))
    for cmd in (0x41, 0x42):
        for rate in (0, 1, 100, 167, 11025, 44100):
            a = Change(path, 5)
            a.mode(mode, int(mode == 'RM'))
            a.begin_pcm(8, True)
            a.u.mem_write(0x24000, b'\xc0'*288)
            a.put(a.opt['FILT'], 0)
            a.dsp(cmd, rate >> 8)
            assert a.call('SBEMU_GetSampleRate') == 48000
            a.dsp(rate & 255)
            assert a.call('SBEMU_GetSampleRate') == (rate or 48000)
            consumed = 0
            for period in range(1, 6):
                need = ((period*288-1)*(rate or 48000))//48000 + 1
                a.period(5, int(need//288 != consumed//288))
                assert a.get(a.s['aui']+4) == 576
                assert a.call('VDMA_GetIndex', 1) == need % 288
                assert a.get('SBEMU_Pos') == need % 288
                assert any(a.u.mem_read(a.get('aui'), 1152))
                consumed = need
        print('PASS', mode, hex(cmd), 'partial rate, zero, low rates and 11/44 kHz progress')


if __name__ == '__main__':
    if not __debug__ or len(sys.argv) != 2:
        raise SystemExit('python3 pcm_switch.py BUILD')
    for mode in ('PM', 'RM'):
        check(Path(sys.argv[1]), mode)
