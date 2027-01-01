"""Light OPL/MIDI overlap and the heavy-load guard. Synthetic TSC only."""
import sys,math,struct
from pathlib import Path
from opl_midi import Mixer
from opl_runtime import AX,DX,IP
from unicorn import UC_HOOK_CODE
def machine(p,high=False):
    import re
    a=Mixer(p)
    t=[0,0]
    def clock(u,addr,n,d):
        if n==2:
            t[0]+=900000 if high else 100
            a.set(AX,t[0]&0xffffffff)
            a.set(DX,0)
            a.set(IP,addr+n)
    for m in re.finditer(b'\x0f\x31',bytes(a.u.mem_read(0x2000,0x60000))):
        x=m.start()+0x2000
        a.u.hook_add(UC_HOOK_CODE,clock,None,x,x)
    return a

def series(p,fm,midi,high=False):
    a=machine(p,high)
    if fm:a.note(True)
    if midi:
        wave=a.get(a.ts+4)
        a.u.mem_write(wave,struct.pack('<8192h',*(int((15000 if midi==2 else 0)*math.sin(2*math.pi*i/48)) for i in range(8192))))
        a.send(0x90,60,120)
    samples=[]
    for i in range(8):
        a.tick()
        samples.extend(memoryview(a.u.mem_read(a.get('aui'),1152)).cast('h'))
    return samples,a.query(30)
p=Path(sys.argv[1])
fm,_=series(p,1,0)
midi,_=series(p,0,2)
assert any(fm) and any(midi)
for high in (False,True):
    for tone in (1,2):
        y,skipped=series(p,1,tone,high)
        e=[(m if tone==2 else 0)+(f if not high else 0) for m,f in zip(midi,fm)]
        print('busy',high,'tone',tone==2,'max',max(map(abs,y)),'suppressed',skipped,'error',max(abs(r-z) for r,z in zip(y,e)))
        assert y==e and skipped==8*high
for keys,want in ((2,0),(3,0),(4,0),(5,1),(8,1)):
    a=machine(p)
    a.note(True)
    for i in range(1,keys): a.reg_write(0xb0+i,0x31)
    a.send(0x90,60,120)
    a.tick()
    print('melodic keys',keys,'skipped',a.query(30),'expected',want)
    assert a.query(30)==want
for mhz,want in ((349,1),(350,1),(449,1),(450,0)):
    a=machine(p)
    a.put(a.s['MAIN_CPUMHz'],mhz)
    a.note(True)
    for i in range(1,4): a.reg_write(0xb0+i,0x31)
    a.send(0x90,60,120)
    a.tick()
    assert a.query(30)==want
a=machine(p)
a.reg_write(0xbd,0x31)
a.send(0x90,60,120)
a.tick()
assert a.query(30)==1
print('PASS light mix, silence, TSC guard, key limit and percussion')
