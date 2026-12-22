"""Check the linked VDMA_Write through its default OUT handler in Unicorn."""
from pathlib import Path
import sys

from unicorn import UC_HOOK_INSN
from unicorn.x86_const import UC_X86_INS_OUT
from opl_runtime import Driver


def check(path, baseline=False):
    d = Driver(path, pcm_only=True)
    writes = []
    d.u.hook_add(UC_HOOK_INSN, lambda u,p,n,v,_: writes.append((p,n,v)),
                 None, 1, 0, UC_X86_INS_OUT)
    for ch in (1,5):
        d.call('VDMA_Virtualize',ch,1)

    def send(port, value):
        writes.clear()
        d.call('VDMA_Write',port,value)
        # v1.0 forwards the normalized index for every upper-controller port.
        expected = (port-0xc0)//2 if baseline and port>=0xc0 else port
        assert writes==[(expected,1,value)], (hex(port),value,writes)

    ports = list(range(16)) + list(range(0xc0,0xe0,2))
    ports += [0x81,0x82,0x83,0x87,0x89,0x8a,0x8b,0x8f]
    table = d.s['MAIN_VDMA_IODT']
    assert sorted(d.get(table+i*8,2) for i in range(40))==sorted(ports)
    for port in ports:
        send(port,port)

    # Program DMA5 in words while a DMA1 address is half written. The two
    # controllers must keep independent byte pointers and virtual registers.
    for port,value in [(0x0c,0),(0x83,3),(2,0x34),
                       (0xd4,5),(0xd6,0x59),(0x8b,6),(0xd8,0),
                       (0xc4,0),(0xc4,0x10),(0xd8,0),(0xc6,0xff),(0xc6,7),
                       (0xdc,0),(0xd4,1),(2,0x12),(3,0xff),(3,3)]:
        send(port,value)
    assert d.call('VDMA_GetAddress',1)==0x31234
    assert d.call('VDMA_GetCounter',1)==1024
    assert d.call('VDMA_GetAddress',5)==0x62000
    assert d.call('VDMA_GetCounter',5)==4096
    assert d.call('VDMA_GetAuto',5)
    print('PASS VDMA:', 'reproduced 16 misdirected ports in v1.0' if baseline else
          '40 original ports and byte values, interleaved DMA1/DMA5')


if __name__=='__main__':
    if not __debug__ or len(sys.argv) not in (2,3):
        raise SystemExit('python3 vdma_ports.py BUILD [V1_BUILD]')
    if len(sys.argv)==3:
        check(Path(sys.argv[2]),baseline=True)
    check(Path(sys.argv[1]))
