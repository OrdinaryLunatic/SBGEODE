"""Charge stereo interpolation once after a single voice precedes a burst."""
from pathlib import Path
import sys,re
from vmpu_polyphony import Synth,PCM
from opl_runtime import AX,DX,IP,UC_HOOK_CODE
from unicorn import UC_HOOK_MEM_WRITE
a=Synth(Path(sys.argv[1]))
a.start(32)
a.put(a.preset+28,1)
a.notes(1)
a.put(a.s['vmpu_cost'],1)
a.call('VMPU_SetIsrShare',8)
t=0xffffe000
def read(u,pc,n,d):
    if n==2:
        a.set(AX,t&0xffffffff)
        a.set(DX,t>>32)
        a.set(IP,pc+n)
def elapsed(u,access,addr,n,value,amount):
    global t
    t+=amount
for m in re.finditer(b'\x0f\x31',bytes(a.u.mem_read(0x2000,0x60000))):
    x=m.start()+0x2000
    a.u.hook_add(UC_HOOK_CODE,read,None,x,x)
for address,amount in ((a.s['vmpu_half'],14400),(PCM,21600)):
    a.u.hook_add(UC_HOOK_MEM_WRITE,elapsed,amount,address,address)
a.u.ctl_flush_tb()
start=t
a.call('VMPU_BeginPeriod',t&0xffffffff,3000000)
a.call('VMPU_GenSamples',PCM,288,48000,0)
print('single',t-start,'cost',a.count(8))
assert t-start==36000
a.notes(11)
assert a.active()==12
a.call('VMPU_BeginPeriod',t&0xffffffff,2*(14400*12+21600))
a.call('VMPU_GenSamples',PCM,288,48000,0)
print('kept',a.count(9),'stolen',a.count(4))
assert a.count(9)==12 and not a.count(4)
