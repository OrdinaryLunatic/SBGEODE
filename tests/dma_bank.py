"""Exercise high DMA, failed mappings, 8237 page wrap and DSP E2 writes."""
import sys
from pathlib import Path
from irq_delivery import AX,SP,IP,UC_HOOK_CODE
from pcm_switch import Change

def case(p,mode,unit,base,fail=False,write=False):
    a=Change(p,5)
    a.mode(mode,int(mode=='RM'))
    mapped,requests,copies,freed={},[],[],[]
    def stub(u,ip,n,user):
        sp=a.reg(SP)
        x=a.get(sp+4)
        if ip==a.s['DPMI_LMemcpy']:
            src=a.get(sp+8)
            k=a.get(sp+12)
            addr=x if write else src
            if k<=576 and (write or addr<0x10000 or addr>=0x200000 or addr in range(0xe0000,0x100000)):
                copies.append((addr,k))
            if not write or not fail: return
            r=0
        elif ip==a.s['DPMI_MapMemory']:
            z=a.get(sp+8)
            requests.append((x,z))
            r=0 if fail else 0x240000
            if r:mapped[r]=x
        else:
            freed.append(x)
            r=1
        a.set(AX,r)
        a.set(SP,sp+4)
        a.set(IP,a.get(sp))
    for name in ['DPMI_MapMemory','DPMI_UnmappMemory','DPMI_LMemcpy']:
        x=a.s[name]
        a.u.hook_add(UC_HOOK_CODE,stub,None,x,x)
    a.u.ctl_flush_tb()
    ch,n=a.begin_pcm(8*unit,True)
    ff,addr,page=(12,2,0x83) if unit==1 else (0xd8,0xc4,0x8b)
    for port,v in [(ff,0),(addr,(base//unit)&255),(addr,(base//unit>>8)&255),(page,base>>16)]:
        a.io(mode,port,v)
    if write:
        a.io(mode,11,0x45)
        a.call('VDMA_WriteData',1,53)
    else:
        a.period(5,unit)
    span=65536*unit
    bank=base&-span
    translated=[mapped.get(0x240000,0)+x-0x240000+i if x>=0x240000 else x+i for x,k in copies for i in range(k)]
    idx=a.call('VDMA_GetIndex',ch)
    good=translated==([] if fail else [bank+(base+i)%span for i in range(1 if write else n)])
    good &= all(x+z<=0x1000000 for x,z in requests) and idx==int(write and not fail)
    good &= not fail or not freed
    if fail and not write:
        good &= not any(a.u.mem_read(a.get('aui'),1152))
    print('PASS' if good else 'FAIL',mode,unit,hex(base),'reject',fail,'write',write,'map',requests,'linear',copies[:4],'index',idx)
    return good

if __name__=='__main__':
    p=Path(sys.argv[1])
    results=[]
    for mode in ('RM','PM'):
        for u in (1,2):
            for base in (0xefff0 if u==1 else 0xffff0,0xfffff0,0x100000):
                results.append(case(p,mode,u,base))
            results.append(case(p,mode,u,0x20c000,True))
        for fail in (True,False):
            results.append(case(p,mode,1,0xfffffe,fail,True))
    assert all(results)
