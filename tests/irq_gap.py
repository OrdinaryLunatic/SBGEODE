"""Model missing audio IRQs and a TSC wrap without changing a video mode."""
from pathlib import Path
import re
import sys
from opl_midi import Mixer
from opl_runtime import AX,DX,IP
from unicorn import UC_HOOK_CODE

def check(p,mhz,gap):
    a=Mixer(p)
    a.put(a.s['MAIN_CPUMHz'],mhz)
    step=5976*mhz
    t=0xff000000
    def clock(u,addr,n,d):
        if n==2:
            a.set(AX,t & 0xffffffff)
            a.set(DX,t >> 32)
            a.set(IP,addr+n)
    for m in re.finditer(b'\x0f\x31',bytes(a.u.mem_read(0x2000,0x60000))):
        x=m.start()+0x2000
        a.u.hook_add(UC_HOOK_CODE,clock,None,x,x)
    for i in range(33):
        t+=gap*mhz if i==11 else step
        a.tick()
    interim=a.query(21)
    for i in range(32):
        t+=step
        a.tick()
    final=a.query(21)
    print(mhz,gap,'us interim',interim,'stable',final,'nominal',step)
    return interim in (step,6000*mhz) and final==step

if __name__=='__main__':
    checks=[check(Path(sys.argv[1]),f,g) for f in (350,500) for g in (0,24000,100000,156000,260000)]
    assert all(checks)
    print('PASS IRQ gap isolation, recovery and TSC wrap')
