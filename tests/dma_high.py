"""ISA word DMA uses A16 from the word offset. The page latch retains bit zero."""
import sys
from pathlib import Path
from opl_runtime import Driver
d=Driver(Path(sys.argv[1]),pcm_only=True)
bad=[]
for ch,page in [(1,0x83),(5,0x8b),(6,0x89),(7,0x8a)]:
    d.call('VDMA_Virtualize',ch,1)
    unit=1 if ch==1 else 2
    addr=2 if unit==1 else 0xc0+4*(ch-4)
    for latch in (0,1,0xf,0x10,0x11,0xfe,0xff):
        for word in (0,1,0x7fff,0x8000,0xffff):
            for p,v in [(page,latch),(addr,word&255),(addr,word>>8)]:
                d.call('VDMA_Write',p,v)
            actual=d.call('VDMA_GetAddress',ch)
            expected=(latch&-unit)*65536+word*unit
            assert d.call('VDMA_Read',page)&255==latch
            if actual!=expected:bad.append((ch,hex(latch),hex(word),hex(actual),hex(expected)))
print('140 cases, errors',len(bad),bad[:3])
assert not bad
