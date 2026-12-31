"""Verify the CS5536-only selection path in the linked DOS image."""
from pathlib import Path
import sys
from unicorn import UC_HOOK_CODE
from opl_runtime import AX, SP, Driver


def selection(path):
    for case in ('no-bios', 'other-card', 'cs5535', 'auto', 'explicit', 'list', 'bad-index'):
        a = Driver(path, pcm_only=True)
        s = a.s
        drivers = {k for k in s if k.endswith('_sndcard_info')}
        assert drivers == {'GEODE_sndcard_info'}, drivers
        base = s['aui']
        a.put(base+60, 2048 | int(case == 'list'))  # silent, optional TESTCARD
        a.put(base+124, {'explicit': 1, 'bad-index': 2}.get(case, 0))
        detected = case in ('auto', 'explicit', 'list')
        events, ids = [], []

        def boundary(u, p, size, name):
            if name == 'int86':
                assert a.get(a.reg(SP)+4) == 0x1a
                r = a.get(a.reg(SP)+8)
                assert r == a.get(a.reg(SP)+12)
                fn = a.get(r+28, 2)
                if fn == 0xb101:
                    a.put(r+12, int(case == 'no-bios'))
                else:
                    assert fn == 0xb102
                    pair = a.get(r+20, 2), a.get(r+24, 2)
                    ids.append(pair)
                    available = (0x100b, 0x2e) if case == 'cs5535' else (0x8086, 0x2415)
                    assert pair != available, (case, pair)
                    a.put(r+28, 0x8600)
            else:
                events.append(name)
            a.set(AX, int(name == 'GEODE_detect'))

        # Keep the real detect path for absent devices. Model only the
        # successful device callback when checking selection/list cleanup.
        hooks = ['int86', 'printf', 'GEODE_card_info', 'GEODE_close']
        if detected:
            hooks.append('GEODE_detect')
        for name in hooks:
            p = s[name]
            a.u.mem_write(p, b'\xc3')
            a.u.hook_add(UC_HOOK_CODE, boundary, name, p, p)
        a.call('AU_init', base, s['fm_aui'], s['mpu401_aui'])
        assert ids == ([(0x1022, 0x2093)] if case in ('other-card', 'cs5535') else []), (case, ids)
        assert events.count('GEODE_detect') == int(detected)
        assert events.count('GEODE_card_info') == events.count('GEODE_close') == int(case == 'list')
        selected = case in ('auto', 'explicit')
        assert a.get(base+164) == (s['GEODE_sndcard_info'] if selected else 0)
        assert not a.get(base+168)
        assert bool(a.get(base+148) & 1) == selected
        print('PASS CS5536', case, ids, events)


if __name__ == '__main__':
    selection(Path(sys.argv[1]))
