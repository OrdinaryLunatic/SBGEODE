#include "opl3emu.h"
#ifdef DJGPP
#include "../qemm.h"
#endif
#include "dbopl.h"
#include <new>

#define OPL3EMU_PRIMARY 0
#define OPL3EMU_SECONDARY 1
//primary index read
#define OPL3EMU_TIMER_REG_INDEX 4
#define OPL3EMU_TIMER1_FLAG 0x40
#define OPL3EMU_TIMER2_FLAG 0x20
#define OPL3EMU_TIMER_IRQ 0x80
static uint32_t OPL3EMU_IndexReg[2];

#ifndef OPL3EMU_TSC
static uint64_t OPL3EMU_TSC(void)
{
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
#endif

static uint32_t OPL3EMU_TimerMHz;
static uint8_t OPL3EMU_TimerValue[2];
static uint8_t OPL3EMU_TimerRunning;
static uint8_t OPL3EMU_TimerMask;
static uint8_t OPL3EMU_TimerStatus;
#ifdef DJGPP
// Only init and control writes change TimerRunning. Give the PM poller
// the actual latch address while idle. Never mirror a timer value.
extern "C" { const uint8_t *OPL3EMU_PMIdleStatus; }
#endif
static uint32_t OPL3EMU_TimerPeriod[2];
static uint64_t OPL3EMU_TimerDeadline[2];

static uint32_t OPL3EMU_TimerCycles(int timer)
{
    return OPL3EMU_TimerMHz * (256 - OPL3EMU_TimerValue[timer]) * (timer ? 320 : 80);
}

static void OPL3EMU_TimerSyncIRQ(void)
{
    OPL3EMU_TimerStatus = (OPL3EMU_TimerStatus & 0x60) |
        ((OPL3EMU_TimerStatus & 0x60) ? OPL3EMU_TIMER_IRQ : 0);
}

static void OPL3EMU_TimerUpdate(void)
{
    const uint64_t now = OPL3EMU_TSC();
    for(int i = 0; i < 2; ++i)
    {
        if(!(OPL3EMU_TimerRunning & (1 << i)))
            continue;
        const uint32_t period = OPL3EMU_TimerPeriod[i];
        if(!period || ((now - OPL3EMU_TimerDeadline[i]) >> 63))
            continue;
        const uint64_t elapsed = now - OPL3EMU_TimerDeadline[i];
        const uint8_t flag = i ? OPL3EMU_TIMER2_FLAG : OPL3EMU_TIMER1_FLAG;
        if(!(OPL3EMU_TimerMask & flag))
            OPL3EMU_TimerStatus |= flag;
        OPL3EMU_TimerDeadline[i] = now + period - elapsed % period;
    }
    OPL3EMU_TimerSyncIRQ();
}

//secondary index read (Adlib Gold). reference: AIL2.0 source code, dosbox
#define OPL3EMU_ADLG_IOBUSY 0x40UL
#define OPL3EMU_ADLG_VOLL_REG_INDEX 9 //left volume
#define OPL3EMU_ADLG_VOLR_REG_INDEX 10 //right volume
//data
#define KEY_ON 0x10 //channel on bit
static uint32_t OPL3EMU_ADLG_CtrlEnable = 0;    //seems not working for Miles Sound, don't use it
static uint32_t OPL3EMU_ADLG_Volume[2] = {0x08,0x08};

static DBOPL::Chip* OPL3EMU_Chip;

// Count register gates, not operators or audible voices. Bits 0..8 and 16..24
// match DBOPL. Bits 9..13 distinguish the five percussion triggers from
// bit 31 of oplActive, which only indicates that rhythm mode is enabled.
static uint32_t midiCounters[OPL_MIDI_END - OPL_MIDI_SKIPPED];
static uint32_t skippedFrames, blockedKeys, pendingKeys;
static bool midiWindow;

static inline uint32_t& MidiCounter(unsigned selector)
{
    return midiCounters[selector - OPL_MIDI_SKIPPED];
}

static inline uint32_t DrumKeys(uint32_t bd)
{
    return (bd & 0x20) ? (bd & 31) << 9 : 0;
}

static inline void CountKeys(unsigned selector, uint32_t keys)
{
    while(keys)
    {
        ++MidiCounter(selector);
        keys &= keys - 1;
    }
}

uint32_t OPL3EMU_MidiCounter(unsigned selector)
{
    const unsigned index = selector - OPL_MIDI_SKIPPED;
    return index < OPL_MIDI_END - OPL_MIDI_SKIPPED ? midiCounters[index] : 0;
}

void OPL3EMU_MidiPeriod(uint32_t frames, int opl_active)
{
    if(!frames)
    {
        midiWindow = false;
        pendingKeys = blockedKeys = skippedFrames = 0;
        return;
    }
    // Watch writes even when no key is down at the mixer boundary.
    midiWindow = true;
    if(!opl_active)
    {
        blockedKeys = skippedFrames = 0;
        return;
    }
    uint32_t active = OPL3EMU_IsActive();
    uint32_t keys = active & 0x01ff01ffu;
    if(active & 0x80000000u) keys |= DrumKeys(OPL3EMU_Chip->regBD);
    ++MidiCounter(OPL_MIDI_SKIPPED);
    unsigned reason = keys ? OPL_MIDI_HELD : active ? OPL_MIDI_RHYTHM_IDLE : OPL_MIDI_TAIL;
    ++MidiCounter(reason);
    CountKeys(OPL_MIDI_BLOCKED_KEYS, keys & ~blockedKeys);
    blockedKeys = keys;
    uint32_t &peak = MidiCounter(OPL_MIDI_MAX_FRAMES);
    skippedFrames = frames > UINT32_MAX - skippedFrames ? UINT32_MAX : skippedFrames + frames;
    if(skippedFrames > peak) peak = skippedFrames;
}

// Called before the register changes. A key can start and end between two
// interrupts. Repeated frequency writes with the same gate are not edges.
static void MidiKeyWrite(uint32_t reg, uint32_t val)
{
    uint32_t before, after;
    if(reg == 0xbd)
    {
        before = DrumKeys(OPL3EMU_Chip->regBD);
        after = DrumKeys(val);
    }
    else
    {
        if((reg & 15) > 8) return;
        const uint32_t bit = 1u << ((reg & 15) + ((reg & 0x100) ? 16 : 0));
        before = OPL3EMU_Chip->oplActive & bit;
        after = (val & 0x20) ? bit : 0;
    }
    const uint32_t on = after & ~before, off = before & ~after;
    CountKeys(OPL_MIDI_ON, on);
    CountKeys(OPL_MIDI_OFF, off);
    CountKeys(OPL_MIDI_PAIRS, pendingKeys & off);
    pendingKeys = (pendingKeys | on) & ~off;
    blockedKeys &= ~off;
}

static inline void WriteRegister(uint32_t reg, uint32_t val)
{
    if(midiWindow && (reg & 0xf0) == 0xb0) MidiKeyWrite(reg, val);
    OPL3EMU_Chip->WriteReg(reg, val);
}

/* Geode: optional half-rate rendering. The chip runs at samplerate/2 and the
   output is doubled by linear interpolation (y[2j] = (h[j-1]+h[j])/2,
   y[2j+1] = h[j]); an odd request leaves one output frame for the next call. */
#define OPL3EMU_HALF_CHUNK 512
static int OPL3EMU_Half;
static int OPL3EMU_Chans;      //channel count the state below belongs to
static int OPL3EMU_HasCarry;
static int16_t OPL3EMU_Prev[2], OPL3EMU_Carry[2];
static int16_t OPL3EMU_Tmp[OPL3EMU_HALF_CHUNK*2];

int OPL3EMU_Init(int samplerate, int halfrate, int cpu_mhz)
{
    static int chipRate;
    const int rate = halfrate ? samplerate/2 : samplerate;
    if(rate <= 0)
        return 0;
    if(!OPL3EMU_Chip)
    {
        OPL3EMU_Chip = new (std::nothrow) DBOPL::Chip(true);
        if(!OPL3EMU_Chip)
            return 0;
    }
    if(rate != chipRate)
    {
        OPL3EMU_Chip->Setup(rate);
        chipRate = rate;
    }
    else
        OPL3EMU_Chip->Reset();

    OPL3EMU_MidiPeriod(0, 0);
    OPL3EMU_Half = halfrate ? 1 : 0;
    OPL3EMU_ADLG_CtrlEnable = 0;
    OPL3EMU_Chans = 0;
    OPL3EMU_HasCarry = 0;
    OPL3EMU_TimerMHz = cpu_mhz > 0 ? cpu_mhz : 1;
    OPL3EMU_TimerRunning = 0;
    OPL3EMU_TimerMask = 0;
    OPL3EMU_TimerStatus = 0;
#ifdef DJGPP
    OPL3EMU_PMIdleStatus = &OPL3EMU_TimerStatus;
#endif
    for(int i = 0; i < 2; ++i)
    {
        OPL3EMU_IndexReg[i] = 0;
        OPL3EMU_ADLG_Volume[i] = 0x08;
        OPL3EMU_Prev[i] = OPL3EMU_Carry[i] = 0;
        OPL3EMU_TimerValue[i] = 0;
        OPL3EMU_TimerPeriod[i] = OPL3EMU_TimerCycles(i);
        OPL3EMU_TimerDeadline[i] = 0;
    }
    return 1;
}

int OPL3EMU_IsActive()
{
    if(!OPL3EMU_Chip) return 0;
    return (OPL3EMU_Chip->oplActive&(OPL3EMU_Chip->opl3Active?0xFFFFFFFF:0x8000FFFF));
}

int OPL3EMU_GetMode()
{
    if(!OPL3EMU_Chip) return 0;
    return OPL3EMU_Chip->opl3Active;
}

int OPL3EMU_GenSamples(int16_t* pcm16, int count)
{
    if(!OPL3EMU_Chip) return 0;
    if(!OPL3EMU_Half)
        return OPL3EMU_Chip->Generate(pcm16, count);
    const int ch = OPL3EMU_Chip->opl3Active ? 2 : 1; //mono in OPL2 mode, as Generate() delivers it
    if(ch != OPL3EMU_Chans)
    {
        OPL3EMU_Chans = ch;
        OPL3EMU_HasCarry = 0;
        OPL3EMU_Prev[0] = OPL3EMU_Prev[1] = 0;
    }
    int done = 0;
    while(done < count)
    {
        if(OPL3EMU_HasCarry)
        {
            for(int c = 0; c < ch; ++c)
                pcm16[done*ch+c] = OPL3EMU_Carry[c];
            OPL3EMU_HasCarry = 0;
            ++done;
            continue;
        }
        int half = (count - done + 1) / 2;
        if(half > OPL3EMU_HALF_CHUNK) half = OPL3EMU_HALF_CHUNK;
        OPL3EMU_Chip->Generate(OPL3EMU_Tmp, half);
        for(int j = 0; j < half; ++j)
        {
            for(int k = 0; k < 2; ++k)
            {
                int16_t y[2];
                for(int c = 0; c < ch; ++c)
                {
                    const int16_t h = OPL3EMU_Tmp[j*ch+c];
                    y[c] = k ? h : (int16_t)(((int)OPL3EMU_Prev[c] + h) >> 1);
                    if(k) OPL3EMU_Prev[c] = h;
                }
                if(done < count)
                {
                    for(int c = 0; c < ch; ++c)
                        pcm16[done*ch+c] = y[c];
                    ++done;
                }
                else
                {
                    for(int c = 0; c < ch; ++c)
                        OPL3EMU_Carry[c] = y[c];
                    OPL3EMU_HasCarry = 1;
                }
            }
        }
    }
    return count;
}

uint32_t OPL3EMU_PrimaryRead(uint32_t val)
{
    if(!OPL3EMU_Chip) return val;
    // Control writes already synchronize latched flags when both timers stop.
    if(OPL3EMU_TimerRunning)
        OPL3EMU_TimerUpdate();
    return (val & ~0xFF) | OPL3EMU_TimerStatus;
}

uint32_t OPL3EMU_PrimaryWriteIndex(uint32_t val)
{
    if(!OPL3EMU_Chip) return val;
    OPL3EMU_IndexReg[OPL3EMU_PRIMARY] = OPL3EMU_Chip->WriteAddr(0x388, val);
    return val;
}

uint32_t OPL3EMU_PrimaryWriteData(uint32_t val)
{
    if(!OPL3EMU_Chip) return val;
    const uint32_t reg = OPL3EMU_IndexReg[OPL3EMU_PRIMARY];
    if(reg == 2 || reg == 3)
    {
        const int timer = reg - 2;
        OPL3EMU_TimerValue[timer] = val;
        OPL3EMU_TimerPeriod[timer] = OPL3EMU_TimerCycles(timer);
    }
    else if(reg == OPL3EMU_TIMER_REG_INDEX)
    {
        OPL3EMU_TimerUpdate();
        if(val & 0x80)
            OPL3EMU_TimerStatus = 0;
        else
        {
            const uint64_t now = OPL3EMU_TSC();
            OPL3EMU_TimerStatus &= ~(val & 0x60);
            OPL3EMU_TimerMask = val & 0x60;
            for(int i = 0; i < 2; ++i)
            {
                const uint8_t start = (val >> i) & 1;
                const uint8_t was_running = OPL3EMU_TimerRunning & (1 << i);
                if(start && !was_running)
                    OPL3EMU_TimerDeadline[i] = now + OPL3EMU_TimerPeriod[i];
                if(start)
                    OPL3EMU_TimerRunning |= 1 << i;
                else
                    OPL3EMU_TimerRunning &= ~(1 << i);
            }
        }
        OPL3EMU_TimerSyncIRQ();
#ifdef DJGPP
        OPL3EMU_PMIdleStatus = OPL3EMU_TimerRunning ? nullptr : &OPL3EMU_TimerStatus;
        // Only control writes can clear a latch or start a new countdown.
        // Reads may advance a deadline, but never undo the first overflow.
        const uint8_t blocked = OPL3EMU_TimerStatus | OPL3EMU_TimerMask;
        const uint8_t pending = OPL3EMU_TimerRunning &
            ((blocked & OPL3EMU_TIMER1_FLAG ? 0 : 1) | (blocked & OPL3EMU_TIMER2_FLAG ? 0 : 2));
        QEMM_SetOPLTimers(OPL3EMU_TimerStatus, pending, OPL3EMU_TimerDeadline);
#endif
    }
    WriteRegister(reg, val);
    return val;
}

uint32_t OPL3EMU_SecondaryRead(uint32_t val)
{
    if(!OPL3EMU_Chip) return val;
    if(OPL3EMU_IndexReg[OPL3EMU_SECONDARY] == 0x100+OPL3EMU_ADLG_VOLL_REG_INDEX || OPL3EMU_IndexReg[OPL3EMU_SECONDARY] == 0x100+OPL3EMU_ADLG_VOLR_REG_INDEX)
            return OPL3EMU_ADLG_Volume[OPL3EMU_IndexReg[OPL3EMU_SECONDARY]-0x100-OPL3EMU_ADLG_VOLL_REG_INDEX];
    return OPL3EMU_PrimaryRead(val);
}

uint32_t OPL3EMU_SecondaryWriteIndex(uint32_t val)
{
    if(!OPL3EMU_Chip) return val;
    if(val == 0xFF)
        OPL3EMU_ADLG_CtrlEnable = 1;
    else if(val == 0xFE)
        OPL3EMU_ADLG_CtrlEnable = 0;

    OPL3EMU_IndexReg[OPL3EMU_SECONDARY] = OPL3EMU_Chip->WriteAddr(0x38A, val);
    return val;
}

uint32_t OPL3EMU_SecondaryWriteData(uint32_t val)
{
    if(!OPL3EMU_Chip) return val;
    if(/*OPL3EMU_ADLG_CtrlEnable && */(OPL3EMU_IndexReg[OPL3EMU_SECONDARY] == 0x100+OPL3EMU_ADLG_VOLL_REG_INDEX || OPL3EMU_IndexReg[OPL3EMU_SECONDARY] == 0x100+OPL3EMU_ADLG_VOLR_REG_INDEX))
        OPL3EMU_ADLG_Volume[OPL3EMU_IndexReg[OPL3EMU_SECONDARY]-0x100-OPL3EMU_ADLG_VOLL_REG_INDEX] = val;
    WriteRegister(OPL3EMU_IndexReg[OPL3EMU_SECONDARY], val);
    return val;
}
