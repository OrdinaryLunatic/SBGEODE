"""Exercise the linked DJGPP BM0 setup, PCM cursor and IRQ code in Unicorn.

Script ACC reads at descriptor boundaries. A PRD can already be latched when
its flag changes in memory. These tests check scheduling, not real IRQ timing.
"""
from pathlib import Path
import struct
import sys

from unicorn import UC_HOOK_INSN, UC_HOOK_MEM_WRITE
from unicorn.x86_const import UC_X86_INS_IN, UC_X86_INS_OUT
from opl_runtime import Driver

IO, CARD, DM, TABLE = 0x1000, 0x180000, 0x181000, 0x182000
N, SUB, EOP = 8, 576, 0x4000
SIZE, JMP = N*SUB, 0x802000
PCM = JMP + (N+1)*8
# DJGPP offsets in geode_card_s and mpxplay_audioout_info_s.
PERIOD, COUNT, ERR, SPUR, MIN_FILL, INDEX, SKIPPED = (CARD+i for i in
    (36, 48, 52, 60, 64, 68, 72))


class BM0(Driver):
    def __init__(self, path, check_reset=False):
        super().__init__(path, pcm_only=True)
        self.aui = self.s['aui']
        self.put(self.aui+168, CARD)  # card_private_data
        self.put(CARD, IO)
        self.put(CARD+20, DM, TABLE, TABLE+72, SIZE, 0, 0, PCM)
        self.put(DM+8, JMP, TABLE)
        self.u.hook_add(UC_HOOK_INSN, self.read_port, None, 1, 0, UC_X86_INS_IN)
        self.u.hook_add(UC_HOOK_INSN, self.write_port, None, 1, 0, UC_X86_INS_OUT)
        self.status, self.reads, self.outs = 0, [], []
        if check_reset:
            self.put(SKIPPED, 17)
        self.call('GEODE_setrate', self.aui)
        if check_reset:
            assert self.get(SKIPPED)==0, self.get(SKIPPED)
        assert self.get(PERIOD)==2*SUB and self.get(self.aui+76)==SIZE
        assert self.get(INDEX)==1 and self.get(MIN_FILL)==0xffffffff
        assert self.outs[-2:]==[(0x20,1,0), (0x24,4,JMP+N*8)]
        assert self.table()==self.image({1})
        self.u.hook_add(UC_HOOK_MEM_WRITE, self.store, None, TABLE, TABLE+71)

    def read_port(self, u, port, size, _):
        reg = port-IO
        self.reads.append((reg,size))
        if reg==0x0c:  # codec ready during setrate
            return 0
        if reg==0x12:
            return self.source
        if reg==0x21:
            result, self.status = self.status, 0  # read-to-clear
            return result
        if reg==0x60:
            assert self.positions, 'unexpected BM0 pointer read'
            return self.positions.pop(0)
        raise AssertionError(hex(reg))

    def write_port(self, u, port, size, value, _):
        self.outs.append((port-IO,size,value))

    def store(self, u, access, addr, size, value, _):
        i, off = divmod(addr-TABLE,8)
        assert i<N and off==6 and size==2 and value in (0,EOP)
        if value:
            self.marked.add(i)
        else:
            self.marked.discard(i)
        assert self.marked, 'retired the last EOP before arming its replacement'

    def table(self):
        return bytes(self.u.mem_read(TABLE,72))

    @staticmethod
    def image(marked):
        return b''.join(struct.pack('<IHH',PCM+i*SUB,SUB,EOP if i in marked else 0)
                        for i in range(N)) + struct.pack('<IHH',JMP,0,0x2000)

    def seed(self, index, *extra):
        self.marked = {index,*extra}
        self.u.mem_write(TABLE,self.image(self.marked))
        self.put(INDEX,index)

    def irq(self, offsets, status=1, source=4):
        self.positions = [PCM+p for p in offsets]
        self.source, self.status, self.reads, self.outs = source, status, [], []
        counts = [self.get(p) for p in (COUNT,ERR,SPUR)]
        result = self.call('GEODE_irq',self.aui)
        assert result==int(bool(source)) and not self.outs
        expected = [(0x12,2)]
        if source & 4:
            expected += [(0x21,1)] + [(0x60,4)]*(len(offsets)-len(self.positions))
            counts[0] += status & 1
            counts[1] += (status>>1) & 1
            assert self.status==0
        counts[2] += int(bool(source) and not (status&3))
        assert self.reads==expected, self.reads
        assert counts==[self.get(p) for p in (COUNT,ERR,SPUR)]

    def check(self, index):
        assert self.marked=={index}, (self.marked,index)
        assert self.table()==self.image({index}) and self.get(INDEX)==index


def pcm_cursor(d):
    # The mixer may first sample the JMP target, skipping one-past PCM.
    # Check the exact port sequence, last good position and both counters.
    end = PCM+SIZE
    d.seed(7)
    cases = 0

    def telemetry(selector):
        buf = TABLE+0x1000
        assert d.call('GEODE_telemetry_read',d.aui,selector,buf)==1
        return d.get(buf)

    def check(seq, expected):
        nonlocal cases
        last = d.get(d.aui+92)
        bad, recovered = telemetry(3), telemetry(26)
        d.positions, d.reads, d.outs = list(seq), [], []
        result = d.call('GEODE_getbufpos',d.aui)
        assert result==(last if expected is None else expected), (seq,result,expected)
        assert d.get(d.aui+92)==result
        assert d.reads==[(0x60,4)]*len(seq) and not d.positions and not d.outs
        assert telemetry(3)==bad+int(expected is None)
        assert telemetry(26)==recovered+int(expected is not None and len(seq)>1)
        d.check(7)
        cases += 1

    for i in range(N):
        for pos in (i*SUB,(i+1)*SUB-1):
            check([PCM+pos],pos)
    for addr in (0,JMP-1,JMP+1,PCM-1,end+1,0xffffffff):
        check([addr],None)
    for prefix in ([JMP],[end],[end,JMP]):
        for pos in (0,8,SUB-1):
            check(prefix+[PCM+pos],pos)
        for addr in (PCM-1,PCM+SUB,end-1,end,end+1,0xffffffff):
            check(prefix+[addr],None)
        if prefix[-1]==JMP:
            check(prefix+[JMP],None)  # never retry a second JMP
        d.put(PERIOD,0)
        check(prefix+[PCM],None)
        d.put(PERIOD,2*SUB)
    d.put(d.aui+76,0)
    check([JMP,PCM],None)
    d.put(d.aui+76,SIZE)
    check([PCM+2*SUB],2*SUB)
    print('PASS',cases,'PCM cursor cases, bounded wrap reads, fallback and telemetry')


def stall(d, baseline):
    # Fetch the current flag before invoking the driver. BM0 stops on
    # the second unacknowledged EOP. No CPU or BIOS timing is simulated.
    for start in range(N):
        d.seed(start)
        cur = start
        pending = 0
        latched = True

        def advance(count):
            nonlocal cur, pending, latched
            for _ in range(count):
                if pending==2:
                    return
                pending += int(latched)
                cur = (cur+1)%N
                latched = cur in d.marked

        def service():
            nonlocal pending
            assert pending
            d.irq([cur*SUB+8]*2, 3 if pending==2 else 1)
            pending = 0

        advance(8)  # EOP, then 21 ms of delayed service
        assert pending==1 and latched
        service()
        advance(1)
        service()
        # Service three subsequent requests promptly, then stall 18 ms.
        for _ in range(3):
            advance(1)
            if not baseline:
                assert pending==0
                advance(1)
            service()
        errors = d.get(ERR)
        advance(6)
        assert pending==(2 if baseline else 1)
        service()
        assert d.get(ERR)==errors+int(baseline)
    print('PASS 21/18 ms stall model, 8 phases, EOP_ERR:', 8 if baseline else 0)


def late(d, baseline):
    # A delayed IRQ arrives one lap back on the marked PRD. Its EOP has
    # already been fetched. If the next PRD also gets EOP, each subsequent
    # IRQ arrives on a marked PRD (3 ms steps from the System Shock trace).
    for cur in range(N):
        d.seed(cur)
        d.irq([cur*SUB]*2)
        d.check((cur+1)%N if baseline else cur)
        following = (cur+1)%N
        d.irq([following*SUB]*2)
        d.check((cur+2)%N)
        if not baseline:
            d.irq([((cur+3)%N)*SUB]*2)
            d.check((cur+4)%N)
    print('PASS', 'reproduced adjacent EOP in old driver' if baseline else
          'late IRQ keeps the latched EOP, normal 6 ms cadence resumes')


def boundaries(d):
    # All 8 cursors, first/last byte, every initial single and adjacent
    # double marker (including 7+0). Extra flags must be retired safely.
    cases = 0
    for index in range(N):
        for markers in [(index,), (index,(index-1)%N)]:
            for cur in range(N):
                for offset in (0,SUB-1):
                    d.seed(*markers)
                    skips = d.get(SKIPPED)
                    d.irq([cur*SUB+offset]*2, status=3 if offset else 1)
                    d.check(cur if cur in markers else (cur+1)%N)
                    assert d.get(SKIPPED)==skips+int(cur!=(index+1)%N)
                    cases += 1
    assert d.get(MIN_FILL)==SIZE//2
    print('PASS',cases,'single/double EOP and ring boundary cases')

    for cur in range(N):
        # Cross a descriptor during rearm. If the first target latched
        # EOP, its IRQ finds the fallback already playing. If it missed
        # EOP, the fallback must independently supply the next IRQ.
        target, fallback = (cur+1)%N, (cur+2)%N
        for latched in (False,True):
            d.seed((cur-1)%N)
            d.irq([cur*SUB+SUB-1,target*SUB])
            d.check(fallback)
            if latched:
                d.irq([fallback*SUB]*2)
                d.check(fallback)
            d.irq([((fallback+1)%N)*SUB]*2)
            d.check((fallback+2)%N)
        for advance in range(2,N):
            now = (cur+advance)%N
            d.seed((cur-1)%N)
            d.irq([cur*SUB,now*SUB])
            d.check(now if advance==N-1 else (now+1)%N)
    print('PASS crossed PRDs, both fetch orders, multi-PRD stalls and wrap')


def recovery(d):
    for transition in ([SIZE],[JMP-PCM],[SIZE,JMP-PCM]):
        d.seed(7)
        d.irq(transition+[0,0])
        d.check(1)
        d.seed(6)
        d.irq([SIZE-1,transition[0]])
        d.check(1)
    for invalid in (-1,SIZE+4,SIZE,JMP-PCM):
        d.seed(3)
        d.irq([invalid]*3)
        d.check(3)
    d.seed(1)
    d.irq([2*SUB,-1])
    d.check(3)
    d.put(PERIOD,0)
    d.irq([0])
    d.check(3)
    d.put(PERIOD,2*SUB)
    d.irq([],source=0)
    d.check(3)
    for status in (0,1,2,3):
        d.put(d.aui+88,128)
        d.irq([3*SUB]*2,status)
        d.check(3)
        assert d.get(MIN_FILL)==128
    print('PASS JMP transients, bad pointers, zero period, IRQ ownership and telemetry')


if __name__=='__main__':
    if not __debug__ or len(sys.argv) not in (2,3):
        raise SystemExit('python3 geode_eop.py BUILD [V1_BUILD]')
    if len(sys.argv)==3:
        old = BM0(Path(sys.argv[2]))
        late(old,True)
        stall(old,True)
    driver = BM0(Path(sys.argv[1]), check_reset=True)
    pcm_cursor(driver)
    late(driver,False)
    stall(driver,False)
    boundaries(driver)
    recovery(driver)
