"""Exercise the linked Geode probe, PCI priority, model names and cleanup."""
from pathlib import Path
import sys
from unicorn import UC_HOOK_CODE, UC_HOOK_INSN
from unicorn.x86_const import UC_X86_INS_IN, UC_X86_INS_OUT
from opl_runtime import AX, SP, Driver

LX = (0x1022, 0x2093)
NS = (0x100b, 0x002e)


def check(path, devices, mode):
    a = Driver(path, pcm_only=True)
    s = a.s
    assert {k for k in s if k.endswith('_sndcard_info')} == {'GEODE_sndcard_info'}
    base = s['aui']
    a.put(base+60, 2048 | int(mode == 'list'))
    a.put(base+124, {'explicit': 1, 'bad-index': 2}.get(mode, 0))
    ids, events, output = [], [], []
    cfg = {0x10: 0x1001, 0x3c: 5, 4: 0x100}
    if mode == 'bad-bar':
        cfg[0x10] = 0x1000
    if mode == 'bad-irq':
        cfg[0x3c] = 0xff
    address = reg = 0
    dm = a.call("calloc", 1, 16)
    assert dm

    def outp(u, port, size, value, _):
        nonlocal address, reg
        assert size == 4
        if port == 0xcf8:
            address = value & 0xff
            assert value == 0x80007b00 | address
        elif port == 0xcfc:
            assert address == 4
            cfg[4] = value
        else:
            assert port == 0x100c and value & 0x80010000 == 0x80010000
            reg = (value >> 24) & 127
            assert reg in (0x7c, 0x7e)
            events.append(reg)

    def inp(u, port, size, _):
        assert size == 4
        if port == 0xcfc:
            return cfg[address]
        if port == 0x100c:
            return 0
        assert port == 0x1008 and cfg[4] == 0x105
        return 0x820000 | (reg << 24) | (0xffff if mode == 'bad-codec' else 0x414c)

    def string(p):
        return bytes(a.u.mem_read(p, 100)).split(b'\0')[0].decode()

    def boundary(u, p, size, name):
        arg = a.get(a.reg(SP)+4)
        result = 0
        if name == 'int86':
            assert arg == 0x1a
            r = a.get(a.reg(SP)+8)
            assert r == a.get(a.reg(SP)+12)
            fn = a.get(r+28, 2)
            if fn == 0xb101:
                a.put(r+12, int(mode == 'no-bios'))
            else:
                assert fn == 0xb102
                pair = a.get(r+20, 2), a.get(r+24, 2)
                ids.append(pair)
                a.put(r+28, 0 if pair in devices else 0x8600)
                a.put(r+16, 0x7b)
        elif name == 'MDma_alloc_cardmem':
            events.append('alloc')
            if mode != 'no-dma':
                result = dm
                a.put(result, 0, 0, 0x200000, 0x200000)
        elif name == 'pds_xms_free':
            events.append('free')
        elif name == 'fputs':
            output.append(string(arg))
        a.set(AX, result)

    # Leave AU_init, PCI search/configuration, GEODE_detect, codec reads,
    # card_info, sprintf and GEODE_close in the actual stripped executable.
    for name in ('int86', 'MDma_alloc_cardmem', '__dpmi_free_physical_address_mapping', 'pds_xms_free',
                 'printf', 'fputs', 'fputc', 'fflush', 'putchar', 'fwrite'):
        p = s[name]
        a.u.mem_write(p, b'\xc3')
        a.u.hook_add(UC_HOOK_CODE, boundary, name, p, p)
    a.u.hook_add(UC_HOOK_INSN, inp, None, 1, 0, UC_X86_INS_IN)
    a.u.hook_add(UC_HOOK_INSN, outp, None, 1, 0, UC_X86_INS_OUT)
    a.call('AU_init', base, s['fm_aui'], s['mpu401_aui'])
    expected = [] if mode in ('no-bios', 'bad-index') else [LX] if LX in devices else [LX, NS]
    assert ids == expected, (mode, ids)
    found = bool({LX, NS}.intersection(devices)) and mode in ('auto', 'explicit', 'list')
    selected = found and mode != 'list'
    assert a.get(base+164) == (s['GEODE_sndcard_info'] if selected else 0)
    assert bool(a.get(base+148) & 1) == selected
    assert bool(a.get(base+168)) == selected
    if found:
        label = 'Geode CS5536' if LX in devices else 'Geode CS5535 (experimental)'
        assert string(a.get('GEODE_sndcard_info')) == label
        assert events[:3] == [0x7c, 0x7e, 'alloc']
        if selected:
            assert cfg[4] == 0x105
            a.call('GEODE_close', base)
        else:
            assert label + ' AC97 at 1000 irq:5, 48kHz S16LE stereo' in output, output
        assert events[-1] == 'free'
    assert not a.get(base+168) and cfg[4] == 0x100
    print('PASS Geode', devices, mode, ids, events, output)


def selection(path):
    for mode in ('auto', 'explicit', 'list', 'bad-bar', 'bad-irq', 'bad-codec', 'no-dma'):
        for pair in (LX, NS):
            check(path, [pair], mode)
    for mode in ('auto', 'no-bios', 'bad-index'):
        check(path, [NS, LX], mode)
    check(path, [(0x8086, 0x2415), (0x100b, 0x2093), (0x1022, 0x002e)], 'auto')


if __name__ == '__main__':
    selection(Path(sys.argv[1]))
