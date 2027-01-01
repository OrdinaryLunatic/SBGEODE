from unicorn import Uc,UC_ARCH_X86,UC_MODE_16,UC_HOOK_CODE
from unicorn.x86_const import *
import struct, random
from pathlib import Path
import sys
p=Path(sys.argv[1])
code=(p/'xmslow.bin').read_bytes()
assert code in (p/'SBGEODE.EXE').read_bytes()
m=Uc(UC_ARCH_X86,UC_MODE_16)
m.mem_map(0,0x80000)
m.mem_write(0x10000,code)
m.mem_write(0x10008,struct.pack('<HH',0,0x3000))
m.mem_write(0x30000,b'\xcb')
get,put=m.reg_read,m.reg_write
ax,bx,dx=UC_X86_REG_AX,UC_X86_REG_BX,UC_X86_REG_DX
ctrl=code.index(b'\xbb',18)+1
entry=int.from_bytes(code[ctrl:ctrl+2],'little')
assert code[entry]==0x9c
handles={}
fails={}
def manager(u,p,n,d):
    f=get(ax)>>8
    k=get(dx)
    if fails.get(f,0):
        fails[f]-=1
        put(ax,0)
        put(bx,0xa1)
        return
    if f==8:
        put(ax,limit)
        put(dx,limit)
    elif f==9:
        if k>limit:
            put(ax,0)
            put(bx,0xa0)
            return
        assert not handles
        handles[7]=[k,False]
        put(ax,1)
        put(dx,7)
    elif f==12:
        handles[k][1]=True
        put(ax,1)
        put(bx,base&65535)
        put(dx,base>>16)
    elif f==13:
        assert handles[k][1]
        handles[k][1]=False
        put(ax,1)
    elif f==10:
        assert not handles[k][1]
        del handles[k]
        put(ax,1)
    else:
        assert f in (0x88,0x89)
        put(ax,0x1234)
m.hook_add(UC_HOOK_CODE,manager,None,0x30000,0x30000)
def call(f,k):
    put(UC_X86_REG_CS,0x1000)
    put(UC_X86_REG_SS,0x2000)
    put(UC_X86_REG_SP,0x8000)
    m.mem_write(0x28000,struct.pack('<HH',0,0x4000))
    put(ax,f<<8)
    put(dx,k)
    m.emu_start(0x10000+entry,0x40000,count=20000)
    assert get(UC_X86_REG_CS)==0x4000
    return get(ax),get(dx),get(bx)&255
rng=random.Random(103)
bases=[0,0xfffff,0x100000,0x100001,0xf00000,0xfffc00,0xfffc01,0xffffff,0x1000000,0x1000001,0xfffffff0]
bases.extend(rng.randrange(0x100000,0x1200000) for _ in range(128))
for base in bases:
    limit=rng.choice([4096,15360,16384,65535])
    avail=0 if base<0x100000 else max(0,min(limit,(0x1000000-base)//1024))
    a,b,e=call(8,0)
    assert a==b==avail and not handles,(hex(base),limit,a,b,avail)
    for k in [1,max(1,avail-1),max(1,avail),avail+1,16384,65535]:
        a,b,e=call(9,k)
        assert a==int(k<=avail),(hex(base),k,a)
        if a:assert handles.pop(b)==[k,False]
        else:assert e==0xa0
        assert not handles
print('PASS 139 legacy queries, 834 allocations, exact last byte and 16 MiB crossing')
base=0x100000
limit=65535
for fail in ({12:1},{13:2},{12:1,10:1},{13:1,10:1}):
    fails=fail.copy()
    a,_,_=call(9,512)
    assert not a
    a,b,e=call(9,512)
    assert a and handles.pop(b)==[512,False] and not handles
for f in [0x88,0x89]:assert call(f,100)[0]==0x1234
print('PASS lock, unlock, free failures, next-call cleanup and XMS 3 pass-through')
