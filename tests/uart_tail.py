"""A final Note Off followed only by reset, UART command or data read."""
from tsr_reconfigure import Resident
from opl_midi import Mixer
import sys
from pathlib import Path

class Port(Resident):
    def __init__(self,p):
        self.sent=bytearray()
        self.active=False
        super().__init__(p)
    def inp(self,u,port,size,data):
        if self.active and port==0x3fb:
            return self.lcr
        return super().inp(u,port,size,data)
    def out(self,u,port,size,value,data):
        if self.active and port==0x3f8:
            assert self.lcr==3 and self.line_state==0x60
            self.sent.append(value&255)
        super().out(u,port,size,value,data)

def check(p,mode,op):
    a=Port(p)
    a.change(MCOM=0x3f8)
    a.active=True
    a.lcr=3
    msg=bytes([0x90,60,70,0x80,60,0])
    a.line_state=0x60
    for c in msg[:-1]:assert a.io(mode,0x330,c)==c
    a.line_state=0
    assert a.io(mode,0x330,0)==0
    a.line_state=0x60
    a.lcr=0x83
    a.io(mode,0x331,0xff)
    assert a.sent==msg[:-1]
    a.lcr=3
    if op:
        assert a.io(mode,0x331,op)==op
    else:assert a.io(mode,0x330)==0xfe
    pending=Mixer.query(a,0x44)
    print(mode,hex(op),'pending',pending,'wire',a.sent.hex())
    return a.sent==msg and pending==0 and Mixer.query(a,0x43)==0

if __name__=='__main__':
    assert all([check(Path(sys.argv[1]),m,op) for m in ('RM','PM') for op in (0xff,0x3f,0)])
