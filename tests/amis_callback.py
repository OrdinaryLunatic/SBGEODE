"""Execute the linked DJGPP real-mode callback, including stack switches and IRETD."""
import sys
from pathlib import Path

from unicorn import UC_HOOK_CODE
from unicorn.x86_const import UC_X86_REG_CS, UC_X86_REG_DS, UC_X86_REG_GDTR
from opl_runtime import AX, BUF, DI, IP, SI, SP, STACK, STOP
from tsr_reconfigure import Client, DEFAULT, Resident

FRAME = 0x1c000
SIZE = 0x230


class Callback(Resident):
    def __init__(self, path):
        super().__init__(path)
        # Separate RM stack selector (base FRAME), flat data and executable CS.
        self.put(0x190010, 0xffff, 0x00cf9b00, 0xc000ffff, 0x00409301)
        self.set(UC_X86_REG_GDTR, (0, 0x190000, 31, 0))
        self.set(UC_X86_REG_CS, 16)
        self.u.mem_write(self.s['__djgpp_ds_alias'], b'\x08\x00')
        self.r = self.s['MAIN_TSRREG']
        self.put(self.s['MAIN_ISR_DOSID'], 0x1500)
        for name in ('_go32_dpmi_lock_data', '__dpmi_get_protected_mode_interrupt_vector',
                     '__dpmi_allocate_real_mode_callback'):
            self.u.mem_write(self.s[name], b'\x31\xc0\xc3')
        p = self.s['__dpmi_allocate_real_mode_callback']
        self.u.hook_add(UC_HOOK_CODE, self.allocate, None, p, p)
        self.entry = self.install(0x2d)

    def allocate(self, u, p, size, data):
        sp = self.reg(SP)
        self.wrapper = self.get(sp+4)
        assert self.get(sp+8) == self.r
        self.put(self.get(sp+12), 0x12345678)

    def install(self, vector):
        self.wrapper = None
        install = 'DPMI_InstallRealModeStatusISR' if vector == 0x2d else 'DPMI_InstallRealModeISR'
        self.call(install, vector, self.s['MAIN_TSR_Interrupt'],
                  self.r, self.s['MAIN_TSRIntHandle'], 0)
        assert self.wrapper and self.get(vector*4) == 0x12345678
        return self.wrapper

    def invoke(self, ax, carry, bx=BUF, length=SIZE):
        r = self.r
        flags = 0xed6 | carry
        self.put(r+16, bx, 0, length, ax, 2 | (1-carry))
        self.put(r+42, 0, 0x1c000080)
        self.put(FRAME+0x80, 0x12345678, 0xbeef0000 | flags)
        self.set(UC_X86_REG_DS, 24)
        self.set(SI, 0x80)
        self.set(DI, r)
        self.set(SP, STACK-12)
        self.put(STACK-12, STOP, 16, 0x202)
        self.u.emu_start(self.entry, STOP, count=1500000)
        assert self.reg(IP) == STOP and self.reg(SP) == STACK
        assert self.reg(UC_X86_REG_DS) == 24
        self.set(UC_X86_REG_DS, 8)
        assert self.get(r+42) == 0x12345678 and self.get(r+46) == 0x1c000086
        result = self.get(r+32, 2)
        assert result & ~1 == flags & ~1, hex(result)
        return result & 1


def matrix(path):
    a = Callback(path)
    a.put(a.s['aui']+164, a.s['GEODE_sndcard_info'], 0x1a0000)
    observed = []
    for fn in (1, 2, 3):
        for valid in (True, False):
            for carry in (0, 1):
                out = a.invoke(0x100+fn, carry, (0 if valid else 0xffff) if fn == 3 else BUF,
                               SIZE if valid else SIZE-1)
                if fn == 3 and valid:
                    assert a.get(a.r+20) == 0x47454f31
                observed.append(out)
    print('CF for query/set/GEO1 (valid then invalid, each CF=0/1):', observed)
    assert observed == [0, 0, 1, 1]*3
    print('PASS AMIS 01h/02h/03h status, saved FLAGS, CS:IP, SS:SP and callback IRETD')


def preserve(path):
    a = Callback(path)
    a.put(a.s['MAIN_TSR_INT_FNO'], 0x87)
    chained = []
    p = a.s['__dpmi_simulate_real_mode_procedure_iret']
    a.u.mem_write(p, b'\xc3')
    a.u.hook_add(UC_HOOK_CODE, lambda *_: chained.append(a.get(a.r+28)), None, p, p)
    for carry in (0, 1):
        assert a.invoke(0x8700, carry) == carry and a.get(a.r+28, 1) == 0xff
        assert a.invoke(0x87ff, carry) == carry
        assert a.invoke(0x101, carry) == carry
        assert a.invoke(0x8701, carry) == 0
        # Simulate a busy callback. No stale result is allowed to escape.
        busy = a.get(a.entry+0x12)
        a.put(busy, 1)
        assert a.invoke(0x8701, carry) == carry and a.get(busy) == 1
        a.put(busy, 0)
    assert chained == [0x101, 0x101]
    # Same C routine behind the ordinary IRQ wrapper, forcing both results.
    a.entry = a.install(0x0d)
    for carry in (0, 1):
        for length in (SIZE, 0):
            assert a.invoke(0x8701, carry, length=length) == carry
    print('PASS installation, unknown/chained calls, dynamic mux, reentry and HW IRQ FLAGS')


class DosClient(Client):
    """Bridge INT 2Dh to the actual callback and let DJGPP exit via INT 21h/4Ch."""
    def __init__(self, path, resident, carry):
        super().__init__(path, resident)
        self.carry = carry
        self.u.mem_write(self.s['__dpmi_int'], b'\x31\xc0\xc3')  # libc cleanup services
        self.u.mem_write(self.s['__djgpp_exception_toggle'], b'\xc3')  # no host exceptions
        # DJGPP copies the final exit stub into a 16-bit segment with two aliases.
        self.put(0x190010, 0xffff, 0x00cf9b00, 0xc000ffff, 0x00009301,
                 0xc000ffff, 0x00009b01)
        self.set(UC_X86_REG_GDTR, (0, 0x190000, 39, 0))
        self.set(UC_X86_REG_CS, 16)
        self.put(self.s['_stubinfo'], 0x1d000)
        self.put(0x1d022, 24)
        self.put(0x1d028, 32)

    def host(self, u, p, size, data):
        sp = self.reg(SP)
        if self.get(sp+4, 1) != 0x2d:
            return super().host(u, p, size, data)
        self.set(AX, 0)
        a, r = self.resident, self.get(sp+8)
        ax = self.get(r+28, 2)
        fn = ax & 255
        assert ax in (0x100, 0x101, 0x102)
        self.trace.append(fn)
        dest, length = self.get(r+16), self.get(r+24)
        if fn:
            assert length == SIZE
        if fn == 2:
            a.u.mem_write(BUF, bytes(u.mem_read(dest, length)))
        a.invoke(ax, self.carry, length=length)
        if fn == 1:
            u.mem_write(dest, bytes(a.u.mem_read(BUF, length)))
        u.mem_write(r, bytes(a.u.mem_read(a.r, 34)))
        self.put(r+16, dest)

    def leave(self, u, p, size, data):
        self.exit_arg = self.get(self.reg(SP)+4)

    def interrupt(self, u, vector, data):
        ax = self.reg(AX) & 0xffff
        if vector == 0x31 and ax in (1, 0x101, 0x502):
            return
        if vector == 0x21 and ax >> 8 == 0x4c:
            self.result = ax & 255
            assert self.result == self.exit_arg & 255
            u.emu_stop()
            return
        raise AssertionError((hex(vector), hex(ax), hex(self.reg(IP))))


def errorlevel(path):
    for carry in (0, 1):
        a = Callback(path)
        before = a.state()
        c = DosClient(path, a, carry)
        assert c.run('/I=7', '/RM=0', '/PM=0', fail=True).startswith(DEFAULT)
        assert c.result == 255 and c.trace == [0, 1, 'env', 2] and before == a.state()
        c = DosClient(path, a, carry)
        assert c.run('/I=7').startswith(DEFAULT.replace(b'I5', b'I7'))
        assert c.result == 0 and c.trace == [0, 1, 'env', 2, 1] and a.get('SBEMU_IRQ') == 7
    print('PASS DOS ERRORLEVEL 255 on rejected update, 0 on success, BLASTER and readback')


if __name__ == '__main__':
    path = Path(sys.argv[1])
    matrix(path)
    preserve(path)
    errorlevel(path)
