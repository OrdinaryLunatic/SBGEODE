"""A failed AH=0Ah must not lose the install-time XMS reservation."""
import sys
from pathlib import Path
from opl_runtime import Driver, AX, IP, SP, UC_HOOK_CODE
a=Driver(Path(sys.argv[1]),pcm_only=True)
calls=[]
def fake(u,ip,n,unused):
    calls.append(a.get('MAIN_XMSHoldHandle',2))
    sp=a.reg(SP)
    ptr=a.get(sp+4)
    assert a.get(ptr+28,2)==0xa00 and a.get(ptr+20,2)==0x5678
    a.u.mem_write(ptr+28,bytes([int(len(calls)==2),0]))
    a.set(AX,0)
    a.set(IP,a.get(sp))
    a.set(SP,sp+4)
x=a.s['__dpmi_simulate_real_mode_procedure_retf']
a.u.hook_add(UC_HOOK_CODE,fake,None,x,x)
a.u.mem_write(a.s['MAIN_XMSHoldHandle'],b'\x78\x56')
for i in range(3): a.call('MAIN_XMSRelease')
print('release calls',calls,'handle',a.get('MAIN_XMSHoldHandle',2))
assert calls==[0x5678]*2 and not a.get('MAIN_XMSHoldHandle',2)
