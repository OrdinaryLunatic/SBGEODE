"""Exercise COMMAND.COM publication, AMIS callback and real DJGPP exit status."""
import sys
from pathlib import Path

from amis_callback import Callback, DosClient, SIZE
from opl_runtime import AX, SP
from tsr_reconfigure import Client, DEFAULT, ENV, OLD


class FaultClient(DosClient):
    def __init__(self, path, resident, carry, fault, env=DEFAULT, capacity=512):
        super().__init__(path, resident, carry)
        self.fault = fault
        self.capacity = capacity
        self.put(ENV-13, capacity//16)
        self.initial = env.ljust(capacity, b'\0')
        self.u.mem_write(ENV, self.initial+b'GUARD')

    def host(self, u, p, size, data):
        sp = self.reg(SP)
        vector, regs = self.get(sp+4,1), self.get(sp+8)
        if vector != 0x2d:
            return super().host(u,p,size,data)
        fn = self.get(regs+28,1)
        if fn == 2:
            # The space check must not publish anything, even temporarily.
            assert bytes(u.mem_read(ENV,self.capacity)) == self.initial
            if self.fault in ('not sent','unknown'):
                self.trace.append(fn)
                self.set(AX,1)
                return
        if fn == 1 and 2 in self.trace:
            if self.fault in ('read','unknown','carry') or (
                    self.fault == 'once' and self.trace[-1] == 2):
                self.trace.append(fn)
                u.mem_write(self.get(regs+16),b'\xcc'*SIZE)
                self.set(AX, int(self.fault!='carry'))
                self.put(regs+32,1)
                return
        super().host(u,p,size,data)
        if fn == 2:
            if self.fault == 'lost reply':
                self.set(AX,1)
            elif self.fault == 'changed':
                u.mem_write(ENV,b'PATH=D:')
            elif self.fault == 'resized':
                self.put(ENV-13,1)
            elif self.fault == 'moved':
                self.put(0xea02c,0xee00)

    def checked(self, status, *args):
        value = self.run(*args, fail=status!=0)
        assert self.result == status, (self.fault,self.trace,self.result)
        assert self.u.mem_read(ENV+self.capacity,5)==b'GUARD'
        return value


def publication(path):
    for carry in (0,1):
        for fault,status in [('once',0),('read',2),('carry',2),('lost reply',2),
                             ('not sent',2),('unknown',2),('changed',0),
                             ('resized',2),('moved',2)]:
            a = Callback(path)
            c = FaultClient(path,a,carry,fault)
            value = c.checked(status,'/I7','/D3','/H4','/A240','/P300')
            sent = fault not in ('not sent','unknown')
            assert a.get('SBEMU_IRQ') == (7 if sent else 5)
            assert a.get(a.opt['H']) == (3 if sent else 5)
            assert c.trace == [0,1,'env',2,1]+([1] if fault in ('once','read','carry','unknown') else [])
            if not sent or fault in ('resized','moved'):
                assert value == c.initial
            else:
                expected = DEFAULT.replace(OLD,b'BLASTER=A240 I7 D3 T6 H3 P300')
                if fault=='changed':
                    expected=expected.replace(b'PATH=C:',b'PATH=D:')
                assert value.startswith(expected)
            if fault in ('moved','resized'):
                # Reissuing the same profile repairs BLASTER even without an IRQ change.
                again = FaultClient(path,a,carry,None)
                assert b'A240 I7 D3 T6 H3 P300' in again.checked(0,'/I7')
    print('PASS 18 callback/exit cases, read retries, transport faults, changed or moved DOS block')


def preflight(path):
    for carry in (0,1):
        a = Callback(path)
        before = a.state()
        for fault,env in [('space',b'X=Y\0\0'),('no segment',DEFAULT),('cycle',DEFAULT),
                          ('duplicate',OLD+b'\0'+OLD.lower()+b'\0\0'),('trailer',b'\0\0\x01\0'+b'X'*60),
                          ('unterminated',b'Y'*64)]:
            c = FaultClient(path,a,carry,fault,env,16 if fault=='space' else 64)
            if fault=='no segment':
                c.put(0xea02c,0)
            elif fault=='cycle':
                c.put(0xea016,0xe900)
                c.put(0xe9016,0xea00)
            assert c.checked(1,'/I7','/R','/NOVCPI=1') == c.initial
            assert c.trace == [0,1,'env'] and a.state()==before
        c = FaultClient(path,a,carry,None,b'X=Y\0\0',16)
        assert c.checked(0,'/VOL=85') == c.initial and c.trace == [0,1,2,1]
        # The exact fit includes the final double NUL and the DOS program name.
        tail = b'\0\0\x01\0C:\\COMMAND.COM\0'
        new = OLD.replace(b'P330',b'Pfffe')
        prefix = b'X='+b'a'*(64-len(new)-len(tail)-3)+b'\0'
        for extra in (b'x',b''):
            c = FaultClient(path,a,carry,None,extra+prefix+OLD+tail,64)
            value = c.checked(1 if extra else 0,'/PFFFE')
            assert value == (c.initial if extra else prefix+new+tail)
            assert a.get(a.opt['P'])==(0x330 if extra else 0xfffe)
    print('PASS preflight, exact fit, invalid DOS blocks, PSP cycles, unrelated volume and retry')


class Installer(Client):
    """Run the cold handoff until DOS function 31h, optionally returning to simulate failure."""
    def host(self,u,p,size,data):
        sp=self.reg(SP)
        r=self.get(sp+8)
        ah=self.get(r+29,1)
        if self.get(sp+4,1)==0x21 and ah in (0x49,0x31):
            self.set(AX,0)
            self.trace.append(ah)
            if ah==0x31:
                self.published=bytes(u.mem_read(ENV,self.capacity))
                assert self.get(r+28,1)==0
                if not self.returned:
                    u.emu_stop()
            return
        return super().host(u,p,size,data)


def installation(path):
    for capacity,returned in [(16,True),(64,True),(64,False)]:
        c=Installer(path,None,b'X=Y\0\0',capacity)
        c.returned=returned
        c.put(c.opt['I'],7)
        c.u.mem_write(c.s['__djgpp_exception_toggle'],b'\xc3')
        before=bytes(c.u.mem_read(ENV,capacity))
        if returned:
            assert c.call('MAIN_FinishInstall') == 1
            assert bytes(c.u.mem_read(ENV,capacity)) == before
        else:
            from opl_runtime import STACK, STOP
            c.set(SP,STACK-4)
            c.put(STACK-4,STOP)
            c.u.emu_start(c.s['MAIN_FinishInstall'],STOP,count=500000)
        if capacity==16:
            assert c.trace==['env']
        else:
            assert c.trace==['env',0x49,0x31] and b'BLASTER=A220 I7 ' in c.published
    print('PASS cold install, insufficient space, DOS 31h handoff and environment restore on return')


if __name__ == '__main__':
    path=Path(sys.argv[1])
    publication(path)
    preflight(path)
    installation(path)
