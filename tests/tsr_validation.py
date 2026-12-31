"""Compare the CLI and AMIS 02h in the linked DJGPP image, including the return path."""
import sys
from pathlib import Path

from amis_callback import Callback, DosClient, DEFAULT, SIZE
from opl_runtime import BUF
from tsr_reconfigure import ENV


def resident(path):
    a = Callback(path)
    # COM1/2 valid, COM3 absent, COM4 misaligned.
    a.put(a.s['_go32_info_block']+0x1a, 8)
    a.put(0x400, 0x02f803f8, 0x03f90000)
    return a


def raw(a, carry, **changes):
    assert not a.invoke(0x101, 1)
    for key, value in changes.items():
        a.put(BUF+a.opt[key]-a.s['MAIN_Options'], value & 0xffffffff)
    return a.invoke(0x102, carry)


def snapshot(a):
    assert not a.invoke(0x101, 1)
    return (bytes(a.u.mem_read(BUF, SIZE)), a.state(), a.masks.copy(),
            a.get('VIRQ_RealModeVector'), a.get('dbg_iobase'))


def rejected(path):
    a = resident(path)
    before = snapshot(a)
    bad = dict(A=[0x210,0x230,0x250,0x10220], I=[2,6,0x105], D=[2,4], H=[8],
               T=[0,7], R=[2], O=[2], VOL=[-1,101], SFXVOL=[-1,101],
               FILT=[-1,3], SWAP=[-1,3], FMQ=[-1,3], VIRQ=[-1,2], NOVCPI=[-1,2],
               K=[3999,192001], MSHARE=[3,15], VMPU=[31,257], XMSLOW=[2],
               P=[-1,0xffff,0x10000,0x10300,0x10330], MCOM=[5,0xff,0x3f9,0xffff,0x10000],
               DBG=[5,9,0x3f9,0xffff], MDBG=[3], SC=[2,9], SCFM=[1], SCMPU=[1], SCL=[2])
    decimal = {'VOL','SFXVOL','FILT','SWAP','FMQ','VIRQ','NOVCPI','K','MSHARE','VMPU','XMSLOW'}
    count = 0
    for key, values in bad.items():
        for value in values:
            arg = f'/{key}=' + (str(value) if key in decimal else f'{value:X}')
            a.ports.clear()
            c = DosClient(path, a, count & 1)
            env = bytes(c.u.mem_read(ENV, c.capacity))
            assert c.run('/I7', arg, fail=True) == env, arg
            assert c.result == 1 and not c.trace, (arg, c.trace)
            for carry in (0, 1):
                packet = {'I': 7, key: value}
                assert raw(a, carry, **packet) == 1, (arg, carry)
                assert snapshot(a) == before and not a.ports, arg
            count += 1
    print(f'PASS {count} CLI numeric refusals and {count*2} AMIS refusals, no state or BLASTER changes')


def endpoints(path):
    a = resident(path)
    before = snapshot(a)
    a.ports.clear()
    for packet in [dict(H=4), dict(VMPU=1, P=0), dict(DBG=3), dict(DBG=4),
                   dict(MCOM=3), dict(MCOM=4), dict(P=0,VMPU=128,MCOM=1)]:
        assert raw(a, 0, I=7, **packet) == 1
        assert snapshot(a) == before and not a.ports
    # The CLI normalizes shared DMA and VMPU aliases. AMIS takes resolved values.
    for key in ('/VMPU', '/VMPU=1'):
        c = DosClient(path, a, 1)
        assert b'D3 T6 H3 P0' in c.run('/D3', '/H4', '/P0', key)
        assert a.get(a.opt['VMPU']) == 128 and a.get(a.opt['H']) == 3
    assert not raw(a, 1, VMPU=0, D=1, H=5, P=0x330, MCOM=9)
    for port in (0xfffe, 0x301, 0x300, 0x330):
        c = DosClient(path, a, 1)
        assert f'P{port:x}'.encode() in c.run(f'/P:{port:X}')
        assert a.get(a.opt['P']) == port
        assert {port, port+1} <= a.pm_ports() & a.qpi
    assert not {0xfffe,0xffff,0x300,0x301,0x302} & (a.qpi | a.pm_ports())
    for base in (0x100,0xfff8,0x3f8,0):
        assert not raw(a, 1, MCOM=base)
        assert a.get('midi_iobase') == base
    assert not raw(a, 1, OPL=2, PM=2, RM=2)
    assert all(a.get(a.opt[k]) == 1 for k in ('OPL','PM','RM'))
    print('PASS UART, BIOS, MPU end ports and cleanup, shared DMA, VMPU aliases and legacy switches')


if __name__ == '__main__':
    path = Path(sys.argv[1])
    rejected(path)
    endpoints(path)
