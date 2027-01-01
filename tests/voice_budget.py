"""Test exact voice-frame budgets for the linked limiter, including release work."""
from pathlib import Path
import re,sys
from vmpu_polyphony import Synth,PCM
from opl_runtime import AX,DX,IP,UC_HOOK_CODE
def test(p,frames,keep,delta):
    a=Synth(p)
    a.start(32)
    a.put(a.preset+28,1)
    a.notes(12)
    assert a.call('tsf_active_voice_count',a.ts)==12
    a.call('VMPU_SetIsrShare',8)
    cost=a.get('vmpu_cost')
    left=cost*(keep*frames+(12-keep)*min(64,frames))+delta
    time=1500000-left
    def read(u,pc,size,d):
        if size==2:
            a.set(AX,time&0xffffffff)
            a.set(DX,0)
            a.set(IP,pc+2)
    for m in re.finditer(b'\x0f\x31',bytes(a.u.mem_read(0x2000,0x60000))):
        x=m.start()+0x2000
        a.u.hook_add(UC_HOOK_CODE,read,None,x,x)
    a.call('VMPU_BeginPeriod',0,3000000)
    a.call('VMPU_GenSamples',PCM,frames*2,48000,0)
    actual=a.get('vmpu_t_after')
    expect=max(4,keep-(delta<0))
    print('frames',frames,'left',left,'expected',expect,'actual',actual)
    return actual==expect
p=Path(sys.argv[1])
assert all([test(p,f,k,d) for f,k in [(144,8),(144,10),(144,12),(65,7),(96,8),(64,12),(288,6)] for d in (0,-1)])
