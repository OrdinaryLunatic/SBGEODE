"""Check final port ownership and live swaps in the linked DJGPP image."""
import sys
from pathlib import Path

from amis_callback import Callback, DosClient
from tsr_reconfigure import ENV
from tsr_rollback import Host, QUERY, ADD, REMOVE
from tsr_validation import raw, snapshot


class Ports(Host, Callback):
    def __init__(self, path):
        self.active = False
        super().__init__(path)
        self.put(self.s['_go32_info_block']+0x1a, 8)
        self.put(0x400, 0x02f803f8, 0x03f803e8)
        self.active = True
        self.send(OPL=1, MCOM=9)

    def tables(self, mode):
        head = 'QEMM' if mode == 'RM' else 'HDPMIPT'
        node = self.s[head+'_IODT_header']
        ports = {}
        while self.get(node+12):
            prev, node = node, self.get(node+12)
            assert self.get(node+8) == prev and self.get(node+4)
            for i in range(self.get(node+4)):
                entry = self.get(node)+8*i
                port = self.get(entry, 2)
                assert port not in ports, (mode, hex(port))
                ports[port] = (self.get(entry+4), self.get(entry+2, 2))
        return ports

    def check(self, foreign_rm=()):
        if not self.active:
            return super().check(foreign_rm)
        opt = {k: self.get(v) for k,v in self.opt.items()}
        base, p = opt['A'], opt['P']
        fm = opt['OPL']
        sound = {base+i for i in (4,5,6,10,12,14,15)}
        if fm:
            sound |= {base+i for i in (0,1,2,3,8,9)} | set(range(0x388,0x38c))
        mpu = {p,p+1} if p and (opt['VMPU'] or opt['MCOM']) else set()
        pic = {0x20,0x21,0xa0,0xa1}
        for mode in ('RM','PM'):
            links = self.tables(mode)
            want = self.rm_dma | sound | mpu
            if mode == 'PM':
                want |= pic
            assert set(links) == (want if opt[mode] else set()), (mode,opt)
            if opt[mode] and mpu:
                for i in (0,1):
                    assert links[p+i][0] == self.s['MAIN_MPU_33'+str(i)]
            if mode == 'RM':
                assert self.qpi == set(links) | self.foreign_rm
                for port, (_, prior) in links.items():
                    assert prior == int(port in self.foreign_rm), (port, prior)
            else:
                ranges = set(links)
                if opt[mode]:
                    ranges |= set(range(0xc0,0xdf)) | {base+11,base+13}
                    if fm:
                        ranges.add(base+7)
                assert self.pm_ports() == ranges
                assert len(ranges) == sum(n for start,n in self.hd.values())
                for port in range(0x388,0x38c):
                    assert self.get(self.s['HDPMIPT_OPL']+4*(port-0x388)) == links.get(port,(0,))[0]


def conflicts(path):
    a = Ports(path)
    count = 0
    for rm, pm in ((1,0),(0,1),(1,1)):
        a.send(RM=rm, PM=pm)
        before = snapshot(a)
        a.ports.clear()
        for p in (1,0xf,0x1f,0x20,0x21,0x80,0x83,0x86,0x88,0x8f,0x9f,0xa1,0xbf,
                  0xc1,0xde,0x21f,0x220,0x223,0x224,0x227,0x22c,0x22f,0x387,0x388,0x38b):
            assert raw(a, count & 1, P=p, I=7)
            count += 1
        for args in (dict(A=0x240,P=0x244), dict(P=0x224,MCOM=0,VMPU=128),
                     dict(MCOM=0x220), dict(DBG=0x388), dict(MCOM=1,DBG=4),
                     dict(DBG=1,MCOM=0x3f8), dict(MCOM=1,P=0x3f7),
                     dict(DBG=2,P=0x2ff), dict(P=0xfffe,MCOM=0xfff8)):
            assert raw(a, count & 1, **args)
            count += 1
        assert snapshot(a) == before and not a.ports
        a.check()
    for args in (('/P224','/PM0'), ('/A240','/P244'), ('/DBG=388',),
                 ('/MCOM=3F8','/DBG=3F8'), ('/MCOM=3F8','/P3F7')):
        c = DosClient(path, a, 1)
        env = bytes(c.u.mem_read(ENV, c.capacity))
        assert c.run(*args, fail=True) == env and c.result == 255
        checked = any(arg.startswith(('/A','/P')) and not arg.startswith('/PM') for arg in args)
        assert c.trace == ([0,1,'env',2] if checked else [0,1,2])
        assert snapshot(a) == before and not a.ports
    a.send(MCOM=1)
    a.put(0x400, 0x02f803e8)  # COM1 changed in BIOS, existing MIDI still uses 3F8h
    assert raw(a, 0, P=0x3f8) and raw(a, 1, DBG=0x3f8)
    a.send(P=0x3e8)
    a.send(MCOM=0, P=0x224)
    assert raw(a, 0, MCOM=9)
    a.send(P=0x220, OPL=0, MCOM=9)
    assert raw(a, 0, OPL=1)
    a.send(P=0x228)
    a.send(P=0x388, RM=0)
    assert raw(a, 0, RM=1) and raw(a, 1, OPL=1)
    a.send(P=0x38c, RM=1, OPL=1)
    a.send(P=0x230)
    print(f'PASS {count} AMIS conflicts, CLI status and BLASTER, BIOS aliases, inactive MPU and OPL')


def swaps(path):
    for rm, pm in ((1,0),(0,1),(1,1)):
        a = Ports(path)
        a.send(P=0x240, RM=rm, PM=pm)
        a.send(A=0x240, P=0x330)
        for mode in ('RM','PM'):
            if a.get(a.opt[mode]):
                a.io(mode,0x240,0x02)
                assert a.tables(mode)[0x240][0] == a.s['MAIN_OPL3_388']
        for i in range(8):
            a.send(A=0x220, P=0x240)
            a.send(A=0x240, P=0x220)
        a.send(OPL=0, P=0x240)
        a.send(OPL=1, P=0x330)
    print('PASS RM, PM and combined SB/MPU swaps, aliases, dispatcher and host ownership')


def failures(path):
    a = Ports(path)
    a.foreign_rm.update((0x241,0x245))
    a.qpi.update(a.foreign_rm)
    a.send(P=0x240)
    before = a.state_now()
    old = [a.tables(m) for m in ('RM','PM')]
    target = dict(P=0x220, A=0x240, I=7)
    for fault in [(REMOVE,0x240),(7,0x240),(REMOVE,0x225),(7,0x220),
                  (QUERY,0x241),(ADD,0x242),(6,0x240),(QUERY,0x220),
                  (ADD,0x221),(6,0x220),'install']:
        a.send(fault, fail=True, **target)
        assert a.state_now() == before and old == [a.tables(m) for m in ('RM','PM')]
        a.send(**target)
        a.send(A=0x220,P=0x240,I=5)
    # A late guard failure must not leave a second owner if undo also fails.
    for undo in [(REMOVE,0x220),(7,0x220),(REMOVE,0x242),(7,0x240),(6,0x240)]:
        a.send('install', undo, fail=True, masked=True, **target)
        for m in ('RM','PM'):
            a.tables(m)
        assert a.foreign_rm <= a.qpi
        a.send(I=5)
        assert a.state_now() == before and old == [a.tables(m) for m in ('RM','PM')]
    a.send(RM=0)
    assert a.qpi == a.foreign_rm
    # A port released during a partial DMA removal can change owners while
    # the IRQ is masked. Even a failed ownership query must leave it alone.
    a = Ports(path)
    a.send((REMOVE,2), (ADD,0), (ADD,0), fail=True, masked=True, RM=0)
    assert 0 not in a.qpi
    a.qpi.add(0)
    a.foreign_rm.add(0)
    a.send((QUERY,0), fail=True, masked=True, VOL=91)
    assert 0 in a.qpi
    a.send(VOL=91)
    a.send(RM=0)
    assert a.qpi == {0}
    print('PASS 11 swap refusals and retries, 5 failed rollbacks, deferred recovery and foreign QPI ports')


if __name__ == '__main__':
    path = Path(sys.argv[1])
    conflicts(path)
    swaps(path)
    failures(path)
