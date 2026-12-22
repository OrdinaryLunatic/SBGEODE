"""DJGPP x86 regression for the resident OPL and port lifecycle.

The stripped release-style executable runs in Unicorn. Resolve local symbols
from the companion unstripped link using the section deltas and verify them
against the release map. Emulate the host interfaces, not DOS or IRQ timing.
"""
import hashlib
from pathlib import Path
import struct
import sys

from unicorn import (Uc, UC_ARCH_X86, UC_MODE_16, UC_MODE_32, UC_HOOK_CODE,
                     UC_HOOK_INTR, UC_HOOK_MEM_READ, UC_PROT_EXEC)
from unicorn.x86_const import UC_X86_REG_GDTR, UC_X86_REG_DS, UC_X86_REG_ES, UC_X86_REG_SS
from unicorn.x86_const import (UC_X86_REG_EAX as AX, UC_X86_REG_ECX as CX,
    UC_X86_REG_EDX as DX, UC_X86_REG_ESP as SP, UC_X86_REG_EDI as DI,
    UC_X86_REG_ESI as SI, UC_X86_REG_EIP as IP, UC_X86_REG_EFLAGS as FLAGS,
    UC_X86_REG_FPCW as CW)

from djgpp_symbols import symbols

STACK, STOP, BUF, HEAP, DOS = 0x380000, 0x3f0000, 0x180000, 0x200000, 0x10000


def words(*v):
    return struct.pack('<' + len(v)*'I', *v)


class Driver:
    def __init__(self, path, pcm_only=False):
        exe = (path/'SBGEODE.EXE').read_bytes()
        s = self.s = symbols(path)
        self.u = u = Uc(UC_ARCH_X86, UC_MODE_32)
        self.reg, self.set = u.reg_read, u.reg_write
        u.mem_map(0, 0x400000)
        coff = exe.index(b'\x4c\x01\x03\x00', 512)
        sections = coff + 20 + struct.unpack_from('<H', exe, coff+16)[0]
        for i in range(2):
            _, _, va, size, off = struct.unpack_from('<8sIIII', exe, sections+40*i)
            u.mem_write(va, exe[coff+off:coff+off+size])
        self.opt = {}
        for i in range(35):
            p = s['MAIN_Options']+16*i
            key = bytes(u.mem_read(self.get(p), 12)).split(b'\0')[0]
            self.opt[key[1:].decode()] = p+8
        assert self.get(self.opt['A']) == 0x220
        self.qpi, self.hd, self.handle = set(), {}, 0
        self.failure = None
        self.alloc, self.init, self.writes = [], [], 0
        self.rm = Uc(UC_ARCH_X86, UC_MODE_16)
        self.rm.mem_map(0, 0x10000)
        wrapper = bytes(u.mem_read(s['QEMM_RM_Wrapper'], 96))
        self.callback = 6 + wrapper.index(b'\x2e\xff\x1e\0\0\xcb')
        self.rm.mem_write(6, wrapper)
        self.rm.hook_add(UC_HOOK_CODE, lambda m,*_: m.emu_stop(), None, self.callback, self.callback)
        self.set(CW, 0x27f)
        # DPMI_StoreW switches DS to the linear selector for the DOS wrapper.
        self.put(0x190000, 0, 0, 0xffff, 0x00cf9300)
        self.set(UC_X86_REG_GDTR, (0, 0x190000, 15, 0))
        for reg in (UC_X86_REG_DS, UC_X86_REG_ES, UC_X86_REG_SS):
            self.set(reg, 8)
        self.put(s['DPMI_Addressing'], 8)
        # Run DJGPP malloc/free and sbrk inside a pre-reserved arena.
        brk = s['__sbrk']
        assert self.get(brk,1) == 0xa1 and self.get(brk+0x3a,2) == 0x053b
        self.brk = self.get(brk+1)
        self.put(self.brk, HEAP)
        self.put(self.get(brk+0x3c), 0x300000)
        if pcm_only:
            return
        self.put(s['aui']+20, 48000)
        self.put(s['MAIN_CPUMHz'], 500)
        for manager in ('MAIN_HDPMI_Present','MAIN_QEMM_Present'):
            u.mem_write(s[manager], b'\x01')
        self.put(s['QEMM_DOSMEM'], DOS >> 4)
        self.put(self.opt['MCOM'], 0)
        # Flat linear addressing, virtual IRQ state and hardware boundaries.
        for name in ('PIC_MaskIRQ','PIC_UnmaskIRQ','AU_setmixer_one','AU_writedata',
                     'AU_setrate','AU_prestart','AU_start','DPMI_LStricmp','DPMI_LStrcmp',
                     '__dpmi_get_and_disable_virtual_interrupt_state',
                     '__dpmi_get_and_enable_virtual_interrupt_state',
                     'HDPMIPT_GetVendorEntry','AU_cardbuf_space'):
            result = {'HDPMIPT_GetVendorEntry':1,'AU_cardbuf_space':1152}.get(name,0)
            u.mem_write(s[name], b'\xb8'+words(result)+b'\xc3')
        for name in ('DPMI_LMemcpy','__dpmi_simulate_real_mode_procedure_retf'):
            u.mem_write(s[name], b'\xc3')
        for name in ('DPMI_LMemcpy','__dpmi_simulate_real_mode_procedure_retf',
                     'AU_writedata','OPL3EMU_Init','malloc','DPMI_LStricmp','DPMI_LStrcmp'):
            u.hook_add(UC_HOOK_CODE, self.event, name, s[name], s[name])
        for cmd, name in [(6,'HDPMIPT_Install_IOPortTrap'), (7,'HDPMIPT_Uninstall_IOPortTrap')]:
            p = s[name]
            far = bytes(u.mem_read(p, 600)).index(b'\xff\x1d'+words(s['HDPMIPT_Entry']))
            u.hook_add(UC_HOOK_CODE, self.vendor, cmd, p+far, p+far)
        u.hook_add(UC_HOOK_INTR, self.interrupt)
        self.put(s['MAIN_SbemuExtFun'], 0, 0, s['VDMA_WriteData'], s['VDMA_GetCounter'])
        self.call('SBEMU_Init', 5, 1, 5, 0x302, 1, s['MAIN_SbemuExtFun'])
        # Null chip member reads and writes must fault, even in the ISR.
        u.mem_protect(0x1000, 4096, UC_PROT_EXEC)

    def get(self,p,n=4):
        return int.from_bytes(self.u.mem_read(self.s[p] if isinstance(p,str) else p,n),'little')

    def put(self,p,*v):
        self.u.mem_write(p,words(*v))

    def interrupt(self,u,vector,_):
        raise AssertionError(f'INT {vector} at {self.reg(IP):#x}')

    def event(self,u,addr,size,name):
        def arg(n):
            return self.get(self.reg(SP)+4*n)
        if name=='DPMI_LMemcpy':
            u.mem_write(arg(1),bytes(u.mem_read(arg(2),arg(3))))
        elif name.startswith('DPMI_LStr'):
            assert arg(1)==arg(2)
        elif name=='malloc':
            self.alloc.append(arg(1))
        elif name=='OPL3EMU_Init':
            self.init.append((arg(1),arg(2),arg(3)))
        elif name=='AU_writedata':
            self.writes += 1
        else:
            r = arg(1)
            f,p = self.get(r+28,2),self.get(r+20,2)
            if self.failure==(f,p):
                self.failure = None
                self.set(AX,1)
                return
            if f==0x1a08:
                self.put(r+16,int(p in self.qpi))
            elif f==0x1a09:
                assert p not in self.qpi
                self.qpi.add(p)
            elif f==0x1a0a:
                self.qpi.remove(p)
            else:
                assert f in (0x1a06,0x1a07),hex(f)
            self.set(AX,0)

    def vendor(self,u,a,size,cmd):
        assert self.reg(AX)==cmd
        start = self.reg(SI) if cmd==6 else self.hd[self.reg(DX)][0]
        fail = self.failure==(cmd,start)
        if fail:
            self.failure = None
            self.set(AX,0xffff)
        elif cmd==6:
            assert self.reg(DX)==self.s['HDPMIPT_TrapHandlerWrapper']
            count = self.reg(DI)
            assert count and not set(range(start,start+count)) & self.pm_ports()
            self.handle += 1
            self.hd[self.handle] = start,count
            self.set(AX,self.handle)
        else:
            del self.hd[self.reg(DX)]
        self.set(FLAGS,(self.reg(FLAGS)&~1)|int(fail))
        self.set(IP,a+size)

    def pm_ports(self):
        return {p for a,n in self.hd.values() for p in range(a,a+n)}

    def call(self,name,*args):
        self.set(SP,STACK-4)
        self.put(STACK-4,STOP,*args)
        try:
            self.u.emu_start(self.s[name],STOP,timeout=10000000)
        except Exception as e:
            raise RuntimeError(f'{name} at {self.reg(IP):#x}') from e
        assert self.reg(IP)==STOP and self.reg(CW)==0x27f, name
        return self.reg(AX)

    def boot(self,on,rm=1,pm=1,fmq=0):
        for k,v in dict(OPL=on,RM=rm,PM=pm,FMQ=fmq).items():
            self.put(self.opt[k],v)
        # Keep the manager callbacks resident across OPL-only changes.
        dma = self.s['MAIN_VDMA_IODT']
        if rm:
            assert self.call('QEMM_Install_IOPortTrap',dma,40,self.s['MAIN_VDMA_IOPT'])
        if pm:
            assert self.call('HDPMIPT_Install_IOPortTrap',0,15,dma,16,self.s['MAIN_VDMA_IOPT_PM1'])
        # DJGPP LTO passes the sole argument of these static functions in EAX.
        self.set(AX,48000)
        assert self.call('MAIN_InitOPL')
        self.set(AX,self.s['MAIN_Options'])
        assert self.call('MAIN_SetSoundPorts')
        assert self.get('OPL3EMU_Chip') and self.get('OPL3EMU_TimerMHz')==500
        self.check()
        return self

    def change(self,fail=False,**opts):
        regs = self.s['MAIN_TSRREG']
        fn = self.get('MAIN_TSR_INT_FNO')<<8
        self.put(regs+16,BUF,0,0x230,fn+1,1)
        self.call('MAIN_TSR_Interrupt')
        assert not self.get(regs+32,2)&1
        before = bytes(self.u.mem_read(BUF,0x230))
        for k,v in opts.items():
            self.put(BUF+self.opt[k]-self.s['MAIN_Options'],v)
        self.put(regs+16,BUF,0,0x230,fn+2,1)
        self.call('MAIN_TSR_Interrupt')
        assert self.get(regs+32,2)&1==int(fail),opts
        if fail:
            assert self.failure is None and self.u.mem_read(self.s['MAIN_Options'],0x230)==before
        else:
            assert all(self.get(self.opt[k])==v for k,v in opts.items())
        self.check()

    def check(self):
        base = self.get(self.opt['A'])
        fm = set(range(0x388,0x38c)) | {base+i for i in (0,1,2,3,8,9)}
        core = {base+i for i in (4,5,6,10,12,14,15)}
        want = core | fm if self.get(self.opt['OPL']) else core
        ports = set(range(0x388,0x38c)) | set(range(0x220,0x250))
        for mode,head,host in [('RM','QEMM_IODT_header',self.qpi),
                               ('PM','HDPMIPT_IODT_header',self.pm_ports())]:
            prev = self.s[head]
            links = []
            while self.get(prev+12):
                node = self.get(prev+12)
                assert self.get(node+8)==prev
                links.extend(self.get(self.get(node)+8*i,2) for i in range(self.get(node+4)))
                prev = node
            assert len(links)==len(set(links))
            if mode=='PM':
                for i in range(4):
                    expected = self.get(self.s['MAIN_OPL3IODT']+8*i+4) if 0x388+i in host else 0
                    assert self.get(self.s['HDPMIPT_OPL']+4*i)==expected
            assert set(links)&ports==(want if self.get(self.opt[mode]) else set())
            assert host&(fm|core)==set(links)&(fm|core)
            if not self.get(self.opt[mode]):
                assert not host and not links

    def io(self,mode,p,value=None):
        out = int(value is not None)
        if mode=='PM':
            assert p in self.pm_ports()
            self.set(DX,p)
            self.set(CX,out)
            self.set(AX,value or 0)
            return self.call('HDPMIPT_TrapHandler')&255
        assert p in self.qpi
        m = self.rm
        m.mem_write(4,bytes(self.u.mem_read(DOS+4,2)))
        for reg,v in ((AX,value or 0),(CX,out),(DX,p)):
            m.reg_write(reg,v)
        m.emu_start(6,self.callback+5,count=40)
        self.u.mem_write(DOS+4,bytes(m.mem_read(4,2)))
        if m.reg_read(IP)==self.callback+5:
            return m.reg_read(AX)&255
        assert m.reg_read(IP)==self.callback
        r = self.s['QEMM_TrapHandlerREG']
        self.put(r+20,p,out,value or 0,1)
        self.call('QEMM_TrapHandler')
        assert not self.get(r+32,2)&1
        return self.get(r+28,1)

    def timers(self):
        for mode in ('PM','RM'):
            for base in (0x388,0x220,0x228):
                def send(index,value):
                    self.io(mode,base,index)
                    self.io(mode,base+1,value)
                for t in (0,1):
                    send(4,0x60)
                    send(4,0x80)
                    assert self.io(mode,base)==0
                    send(2+t,255)
                    send(4,(0x21,0x42)[t])
                    assert self.get(self.s['OPL3EMU_TimerPeriod']+4*t)==(40000,160000)[t]
                    for _ in range(100):
                        if self.io(mode,base)==(0xc0,0xa0)[t]:
                            break
                    else:
                        raise AssertionError((mode,base,t))
                    send(4,0x60)
                    send(4,0x80)
                    assert self.io(mode,base)==0


    def note(self,stereo=False):
        if stereo:
            self.call('OPL3EMU_SecondaryWriteIndex',5)
            self.call('OPL3EMU_SecondaryWriteData',1)
        for index,value in [(0x20,1),(0x23,1),(0x40,0x18),(0x43,0),
                            (0x60,0xf2),(0x63,0xf2),(0x80,0x74),(0x83,0x74),
                            (0xc0,0x31),(0xa0,0x98),(0xb0,0x31)]:
            self.call('OPL3EMU_PrimaryWriteIndex',index)
            self.call('OPL3EMU_PrimaryWriteData',value)
        assert self.call('OPL3EMU_IsActive')
        assert bool(self.call('OPL3EMU_GetMode'))==stereo

    def render(self,stereo):
        self.note(stereo)
        stream = bytearray()
        for n in (1,127,513,1025,288,3):
            # Native DBOPL returns samples, the half-rate adapter returns frames.
            count = n*2 if stereo and not self.get('OPL3EMU_Half') else n
            assert self.call('OPL3EMU_GenSamples',BUF,n)==count
            stream.extend(self.u.mem_read(BUF,n*(4 if stereo else 2)))
        assert any(stream)
        return stream


def pcm(path):
    digest = hashlib.sha256()
    for half in (0,1):
        for stereo in (False,True):
            r = Driver(path,pcm_only=True)
            r.call('OPL3EMU_Init',48000,half,500)
            digest.update(r.render(stereo))
    return digest.hexdigest()


def cycle(path,on):
    r = Driver(path).boot(on)
    chip = r.get('OPL3EMU_Chip')
    assert r.init==[(48000,0,500)]
    if not on:
        r.change(OPL=1)
    r.call('MAIN_Interrupt.part.0')
    r.timers()
    r.note(True)
    r.call('MAIN_Interrupt.part.0')
    assert r.get('MAIN_OPLTail')
    r.io('RM',0x388,4)
    r.io('RM',0x389,0x21)
    assert r.io('RM',0x388)==0xc0
    assert r.get('OPL3EMU_TimerRunning',1)==1
    r.change(OPL=0)
    assert not r.get('MAIN_OPLTail') and not r.call('OPL3EMU_IsActive')
    assert not r.get('OPL3EMU_TimerRunning',1) and not r.get(DOS+4,2)
    r.change(OPL=1)
    assert not r.io('RM',0x388) and not r.io('PM',0x388)
    assert not r.call('OPL3EMU_GetMode')
    r.call('OPL3EMU_GenSamples',BUF,288)
    assert not any(r.u.mem_read(BUF,576))
    r.change(OPL=0)
    brk = r.get(r.brk)
    for i in range(100):
        r.change(OPL=1)
        r.call('MAIN_Interrupt.part.0')
        r.change(OPL=0)
        assert r.get('OPL3EMU_Chip')==chip and r.get(r.brk)==brk
    assert r.writes==102 and r.alloc.count(4384)==1
    print(f'PASS cold OPL={on}, T1/T2 RM+PM, aliases, silence, 100 cycles, one chip, stable heap')


def pm_dispatch(path):
    # Simulate the cold registration before DMA. Installing the SB aliases,
    # changing the SB base or toggling RM must not move the PM OPL range.
    early = Driver(path)
    slot = early.s['OPL3IOPT_PM']
    assert early.call('HDPMIPT_Install_IOPortTrap',0x388,0x38b,
                      early.s['MAIN_OPL3IODT'],4,slot)
    handle = early.get(slot+4)
    early.boot(1)
    for opts in (dict(A=0x240),dict(RM=0),dict(RM=1,A=0x220)):
        early.change(**opts)
        assert handle and early.get(slot+4)==handle
    early.change(OPL=0)
    assert not early.get(slot) and not early.get(slot+4)

    r = Driver(path).boot(0)
    r.change(OPL=1)
    # Detect a linear scan even if the OPL link happens to be first.
    reads = []
    head = r.s['HDPMIPT_IODT_header']+12
    r.u.hook_add(UC_HOOK_MEM_READ,lambda *args: reads.append(1),None,head,head+3)
    for port in range(0x388,0x38c):
        r.io('PM',port)
        r.io('PM',port,0)
    assert not reads
    assert r.io('PM',0x228)==0 and reads
    r.change(OPL=0)
    # A missing handler must preserve the incoming register, including at
    # either edge of the four-port range.
    for port in range(0x387,0x38d):
        r.set(DX,port)
        r.set(CX,0)
        r.set(AX,0x12345678)
        assert r.call('HDPMIPT_TrapHandler')==0x12345678
    r.change(OPL=1)
    r.timers()
    print('PASS direct PM OPL reads/writes, SB alias fallback, disable/re-enable')


def quality(path):
    r = Driver(path).boot(0)
    r.change(FMQ=1)
    assert r.get('OPL3EMU_Half')==1
    r.change(OPL=1)
    assert len(r.init)==2
    stream = r.render(True)
    assert r.get('OPL3EMU_HasCarry')==1
    r.change(OPL=0)
    assert r.get('OPL3EMU_HasCarry')==0 and not r.get('OPL3EMU_Prev')
    r.change(OPL=1)
    assert stream==r.render(True)
    r.change(FMQ=2)
    assert not r.get('OPL3EMU_Half')
    r.change(OPL=0)
    before = len(r.init)
    r.put(r.s['MAIN_CPUMHz'],400)
    r.change(OPL=1,FMQ=0,K=44100)
    assert r.init[before:]==[(48000,1,400)] and r.get('OPL3EMU_Half')
    assert r.alloc.count(4384)==1
    print('PASS FMQ 0/1/2, half-rate carry, K + FMQ + OPL one reset, 400/500 MHz')


def failures(path):
    r = Driver(path).boot(0)
    for fault in [(6,0x388),(0x1a09,0x389),(6,0x220)]:
        r.failure = fault
        r.change(fail=True,OPL=1)
    r.change(OPL=1)
    for fault in [(7,0x388),(0x1a0a,0x389),(0x1a0a,0x229),(6,0x22a)]:
        r.failure = fault
        r.change(fail=True,OPL=0)
    r.timers()
    r.change(fail=True,RM=0,PM=0)
    for opts in [dict(RM=0),dict(RM=1),dict(PM=0),dict(PM=1),
                 dict(A=0x240),dict(OPL=0),dict(A=0x220,OPL=1)]:
        r.change(**opts)
    r.timers()
    print('PASS host refusals, rollback, RM/PM changes, SB base 220/240')


def guards(path):
    r = Driver(path)
    for name in ('IsActive','GetMode'):
        assert not r.call('OPL3EMU_'+name)
    assert not r.call('OPL3EMU_GenSamples',BUF,1)
    for bank in ('Primary','Secondary'):
        for action in ('WriteIndex','WriteData','Read'):
            assert r.call('OPL3EMU_'+bank+action,4)==4
    r.boot(1)
    for t in (0,1):
        r.io('PM',0x388,4)
        r.io('PM',0x389,1<<t)
        r.put(r.s['OPL3EMU_TimerPeriod']+4*t,0)
        r.put(r.s['OPL3EMU_TimerDeadline']+8*t,0,0)
        assert r.io('PM',0x388)==0
    print('PASS null chip and zero timer period guards')


if __name__=='__main__':
    if not __debug__ or len(sys.argv) not in (2,3):
        raise SystemExit('python3 opl_runtime.py BUILD [V1_BUILD]')
    path = Path(sys.argv[1])
    print('SHA256',hashlib.sha256((path/'SBGEODE.EXE').read_bytes()).hexdigest())
    for on in (0,1):
        cycle(path,on)
    pm_dispatch(path)
    quality(path)
    failures(path)
    guards(path)
    digest = pcm(path)
    print('OPL PCM SHA256',digest)
    if len(sys.argv)==3:
        baseline = Path(sys.argv[2])
        assert hashlib.sha256((baseline/'SBGEODE.EXE').read_bytes()).hexdigest()==(
            '97df10a4661b36ec2347fcc2c1f4e9d7c592177dde708ff06089febbb1b384f4')
        assert pcm(baseline)==digest
        print('PASS byte-identical OPL2/OPL3 PCM vs v1.0, full and half rate')
