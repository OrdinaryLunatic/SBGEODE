"""Run the linked SBGEODE hardware callback installer and its 16-bit prefix."""
import itertools
import struct
import sys
from pathlib import Path
from unicorn import Uc, UC_ARCH_X86, UC_MODE_16, UC_HOOK_CODE
from unicorn.x86_const import (UC_X86_REG_CS, UC_X86_REG_DS, UC_X86_REG_ES,
    UC_X86_REG_SS, UC_X86_REG_FS, UC_X86_REG_GS, UC_X86_REG_EBP, UC_X86_REG_EBX)
from amis_callback import Callback
from opl_runtime import AX, CX, DX, SI, DI, SP, IP, FLAGS, words

GUARD = 0x900
HANDLE = 0x181000


class Host(Callback):
    def allocate(self, u, p, size, data):
        super().allocate(u, p, size, data)
        if hasattr(self, 'host_segment'):
            self.put(self.get(self.reg(SP)+12), (self.host_segment+3)<<16 | 0x74c)

    def prefix(self, host, mismatch):
        self.host_segment = host
        base = host*16
        self.u.mem_write(base+0x780, b'\x0e\xea\x86\x07'+struct.pack('<H', host))
        self.u.mem_write(base+0x78e, bytes.fromhex('2e8f06be01'))
        self.u.mem_write(base+0x7c8, bytes.fromhex('9d2eff1ebc019c'))
        if mismatch:
            self.u.mem_write(base+mismatch, b'\xcc')
        self.u.mem_write(self.s['XMS_AllocUMB'], b'\xb8'+words(GUARD//16)+b'\xc3')
        events = []
        for name in ('XMS_FreeUMB','__dpmi_free_real_mode_callback','__dpmi_set_protected_mode_interrupt_vector'):
            p = self.s[name]
            self.u.mem_write(p, b'\x31\xc0\xc3')
            self.u.hook_add(UC_HOOK_CODE, lambda u, p, size, key: events.append(key), name, p, p)
        self.put(0x73*4, 0x12345678)
        assert not self.call('DPMI_InstallRealModeISR', 0x73, self.s['MAIN_TSR_Interrupt'], self.r, HANDLE, 0)
        vec = self.get(0x73*4)
        if mismatch:
            assert vec == (host+3)<<16 | 0x74c
        else:
            assert vec == (GUARD<<12) | 6, hex(vec)
        size = self.s['sb_call_guard_end']-self.s['sb_call_guard']
        code = bytes(self.u.mem_read(GUARD, size))
        assert not self.call('DPMI_UninstallISR', HANDLE)
        assert self.get(0x73*4) == 0x12345678
        assert events.count('XMS_FreeUMB') == int(not mismatch), events
        assert events.count('__dpmi_free_real_mode_callback') == 1
        return code


def run(code, host, cs, ip, flags, sp):
    u = Uc(UC_ARCH_X86, UC_MODE_16)
    u.mem_map(0, 0x110000)
    u.mem_write(GUARD, code)
    cb = (host+3)*16+0x74c
    ss = 0x475e
    stack = ss*16+sp
    far = struct.pack('<HH', 0x1515, 0x2be5)
    u.mem_write(host*16+0x1bc, far)
    frame = struct.pack('<HHHH', ip, cs, flags, 0xa55a)
    u.mem_write(stack, frame)
    u.reg_write(UC_X86_REG_SS, ss)
    u.reg_write(SP, sp)
    u.reg_write(UC_X86_REG_CS, GUARD//16)
    u.reg_write(FLAGS, flags & ~0x300)
    regs = (AX, UC_X86_REG_EBX, CX, DX, SI, DI, UC_X86_REG_EBP,
            UC_X86_REG_DS, UC_X86_REG_ES, UC_X86_REG_FS, UC_X86_REG_GS)
    for i,r in enumerate(regs):
        u.reg_write(r, 0x12343938+i if i<7 else 0x3938+i)
    regs += (UC_X86_REG_SS, FLAGS)
    before = list(map(u.reg_read,regs))
    u.emu_start(GUARD+6,cb,count=80)
    assert before == list(map(u.reg_read,regs))
    assert u.reg_read(UC_X86_REG_CS)==host+3 and u.reg_read(IP)==0x74c
    assert u.mem_read(host*16+0x1bc,4)==far
    if cs==host and ip==0x7c9 and not flags&0x100:
        assert u.reg_read(SP)==sp-4
        assert u.mem_read(stack-4,12)==far+struct.pack('<HHHH',flags,0x7ce,host,0xa55a)
        # Callback overwrites the shared segment. Its IRET must still
        # reach the intended callee and RETF must reach the host.
        u.mem_write(host*16+0x1be,struct.pack('<H', host+3))
        u.mem_write(cb,b'\xcf')
        u.mem_write(0x2be50+0x1515,b'\xcb')
        u.emu_start(cb,host*16+0x7ce,count=3)
        assert u.reg_read(UC_X86_REG_CS)==host and u.reg_read(IP)==0x7ce
        assert u.reg_read(SP)==sp+6
    else:
        assert u.reg_read(SP)==sp and u.mem_read(stack,8)==frame


def main(path):
    count = 0
    for host in (0x9600,0x9810):
        for offset in (0x780,0x784,0x791,0x7c8,0x7cc,0x7ce):
            Host(path).prefix(host,offset)
        code = Host(path).prefix(host,0)
        for args in itertools.product([host,host+1], [0x7c9,0x7c8,0x7ce,0x1515],
                                      [0x3286,0x3246,0x3303,0x3602], [0x120,0x967e,0xfff8]):
            run(code,host,*args)
            count += 1
    print('PASS',count,'hardware frames, 12 layout mismatches, relocated host and vector rollback')


if __name__=='__main__':
    main(Path(sys.argv[1]))
