"""A guest IRQ may immediately arm another single-cycle DMA transfer."""
from pathlib import Path
import sys
from pcm_switch import Change
from irq_delivery import MODES
class Chain(Change):
    def guest(self,irq,status):
        super().guest(irq,status)
        if self.new:
            self.begin_pcm(self.new,False)
            self.u.mem_write(0xe4000,(b'\xe0' if self.new==8 else b'\0\x60')*288)
            if self.mask:
                self.io(self.client,10 if self.new==8 else 0xd4,5)
p=Path(sys.argv[1])
bad=[]
for mode,route in MODES:
    for old in (8,16):
        for new,mask in ((8,False),(16,False),(0,False),(8,True),(16,True)):
            a=Chain(p,5)
            a.new,a.mask=new,mask
            a.mode(mode,route)
            a.begin_pcm(old,False)
            a.u.mem_write(0xe4000,(b'\x80' if old==8 else b'\0\0')*288)
            a.dsp(0xc0 if old==8 else 0xb0,0 if old==8 else 16,143,0)
            a.period(5,old//8)
            frames=a.get(a.s['aui']+4)//2
            if new and not mask:
                idx=a.call('VDMA_GetIndex',1 if new==8 else 5)
                if (frames,idx)!=(288,144*new//8):
                    bad.append((mode,route,old,new,frames,idx))
                else:
                    y=memoryview(a.u.mem_read(a.get('aui'),1152)).cast('h')
                    assert not any(y[:288]) and y[288]>0
            else:
                assert frames==144
                if new: assert a.call('VDMA_GetIndex',1 if new==8 else 5)==0
print('errors',len(bad),bad[:4])
assert not bad
