"""An empty or incomplete MIDI queue needs no x87 save or parser call."""
import sys
from pathlib import Path
from vmpu_polyphony import Synth
from opl_runtime import UC_HOOK_CODE,CW
a=Synth(Path(sys.argv[1]))
a.start(256)
saves=[]
def count(u,pc,n,d):
    b=bytes(u.mem_read(pc,min(n,3)))
    if b[:1]==b'\xdd' and n>=2 and b[1]&56==48 or b[:2]==b'\x0f\xae' and len(b)>2 and b[2]&56==0:
        saves.append(pc)
a.u.hook_add(UC_HOOK_CODE,count)
a.u.ctl_flush_tb()
a.set(CW,0x27f)
for _ in range(4): assert not a.call('VMPU_IsActive')
a.send(0x90,60)
assert not a.call('VMPU_IsActive')
pending=len(saves)
a.send(90)
assert a.call('VMPU_IsActive') and a.reg(CW)==0x27f
done=len(saves)
assert a.call('VMPU_IsActive') and a.reg(CW)==0x27f
print('saves idle/incomplete',pending,'complete',done-pending,'held',len(saves)-done)
assert not pending and done==len(saves)==1
