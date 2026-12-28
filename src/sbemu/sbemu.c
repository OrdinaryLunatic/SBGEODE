#include "platform.h"
#include "dpmi/dbgutil.h"
#include "sbemu.h"
#include "sbemucfg.h"
#include "ctadpcm.h"
#include <string.h>

typedef struct 
{
    int step;
    uint8_t ref;
    uint8_t useRef;
}ADPCM_STATE;

//internal cmds
#define SBEMU_DSPCMD_INVALID -1
#define SBEMU_DSPCMD_SKIP1 -2
#define SBEMU_DSPCMD_SKIP2 -3
#define SBEMU_DSPCMD_DIRECT -4 //to resolve conflict of SBEMU_CMD_8BIT_DIRECT / SBEMU_CMD_MODE_PCM16_MONO

#define SBEMU_RESET_START 0
#define SBEMU_RESET_END 1
#define SBEMU_RESET_POLL 2

/* Keep the IRQ pending on return from detection commands. Delivery stays
   in the audio ISR, with the original guest context and PIC handling. */
extern void MAIN_WaitForCardIRQ(unsigned ticks);
#define SBEMU_DELAY_FOR_IRQ MAIN_WaitForCardIRQ(5000)

SBEMU_EXTFUNS* SBEMU_ExtFuns;
static int SBEMU_ResetState = SBEMU_RESET_END;
static int SBEMU_Started = 0;
static int SBEMU_Paused;
static int SBEMU_IRQ = 5;
static int SBEMU_DMA = 1;
static int SBEMU_HDMA = 5;
static int SBEMU_DACSpeaker = 0;
static int SBEMU_Bits = 8;
static int SBEMU_Signed = 0;      //Geode: SB16 mode byte bit 4 (8-bit data are unsigned and 16-bit signed otherwise)
static int SBEMU_Cmd16 = 0;       //Geode: the SB16 command was Bxh (16-bit) rather than Cxh (8-bit)
static int SBEMU_CmdAuto;
static uint8_t SBEMU_LengthLow;   // pending command, never the active block
static int SBEMU_PendingByte = -1; //Geode: answer of a command SBEMU does not otherwise implement (D8h ...)
static uint32_t SBEMU_UnknownCmds = 0; //Geode: commands skipped by the table below (telemetry)

/* Geode: parameter bytes of DSP commands SBEMU does not implement (as on an SB16; DOSBox's table). Without
   this an unknown command stayed "in progress" and every following byte was taken as its parameter until
   the next DSP reset (evidence/sb-compat-latency-20261015.txt, 1a). */
static int SBEMU_UnknownParamCount(int cmd)
{
    switch(cmd)
    {
        case 0x04: case 0x08: case 0x0F: case 0x38: case 0xF9: return 1;
        case 0x05: case 0x0E: case 0x15: case 0x24: case 0x80: case 0xFA: return 2;
        default: break;
    }
    if((cmd & 0xF0) == 0xB0 || (cmd & 0xF0) == 0xC0)
        return 3;  //the input and other variants of the SB16 commands: mode + length
    return 0;
}
/* commands that stay set after the first byte on purpose: parameters follow, or the program reads the answer */
static int SBEMU_CommandPending(int cmd)
{
    switch(cmd)
    {
        case SBEMU_CMD_8BIT_OUT_1: case SBEMU_CMD_2BIT_OUT_1: case SBEMU_CMD_2BIT_OUT_1_NREF:
        case SBEMU_CMD_3BIT_OUT_1: case SBEMU_CMD_3BIT_OUT_1_NREF: case SBEMU_CMD_4BIT_OUT_1: case SBEMU_CMD_4BIT_OUT_1_NREF:
        case SBEMU_CMD_SET_TIMECONST: case SBEMU_CMD_SET_SAMPLERATE: case SBEMU_CMD_SET_SAMPLERATE_I: case SBEMU_CMD_SET_SIZE:
        case SBEMU_CMD_8OR16_16_OUT_1: case SBEMU_CMD_8OR16_16_OUT_AUTO: case SBEMU_CMD_8OR16_16_OUT_AUTO_NOFIFO:
        case SBEMU_CMD_8OR16_8_OUT_1: case SBEMU_CMD_8OR16_8_OUT_AUTO: case SBEMU_CMD_8OR16_8_OUT_AUTO_NOFIFO:
        case SBEMU_CMD_DSP_ID: case SBEMU_CMD_DSP_GETVER: case SBEMU_CMD_DSP_DMA_ID: case SBEMU_CMD_DSP_COPYRIGHT:
        case SBEMU_CMD_DSP_WRITE_TESTREG: case SBEMU_CMD_DSP_READ_TESTREG:
            return 1;
    }
    return 0;
}
static int SBEMU_SampleRate = 22050;
static uint8_t SBEMU_RateHigh;
static int SBEMU_Samples = 0;
// D9h/DAh finish the current block. Keep it resumable until reset or new DMA.
enum { SBEMU_AUTO_EXIT = 2 };
static int SBEMU_Auto = 0;
static int SBEMU_HighSpeed = 0;
static int SBEMU_DSPCMD = SBEMU_DSPCMD_INVALID;
static int SBEMU_DSPCMD_Subindex = 0;
static int SBEMU_DSPDATA_Subindex = 0;
static int SBEMU_TriggerIRQ = 0;
static int SBEMU_Pos = 0;
static int SBEMU_DetectionCounter = 0;
static int SBEMU_FixTC = 0;
// SB16 mixer 80h, bits 0..2. The AT maps the old IRQ 2 input to IRQ 9.
static const uint8_t SBEMU_IRQMap[] = {9, 5, 7};
static uint8_t SBEMU_MixerRegIndex = 0;
static uint8_t SBEMU_idbyte;
static uint8_t SBEMU_WS;
static uint8_t SBEMU_RS = 0x2A;
static uint8_t SBEMU_TestReg;
static uint8_t SBEMU_DMAID_A;
static uint8_t SBEMU_DMAID_X;
static uint8_t SBEMU_UseTimeConst = 0;
static uint8_t SBEMU_TimeConst = 0;
static uint16_t SBEMU_DSPVER = 0x0302;
static ADPCM_STATE SBEMU_ADPCM;

static int SBEMU_TimeConstantMapMono[][2] =
{
    0xA5, 11025,
    0xD2, 22050,
    0xE9, 44100,
};
static uint8_t SBEMU_Copyright[] = "COPYRIGHT (C) CREATIVE TECHNOLOGY LTD, 1992.";

static uint8_t SBEMU_MixerRegs[256];
#define SBEMU_DIRECT_BUFFER_SIZE 1024
static uint8_t SBEMU_DirectBuffer[SBEMU_DIRECT_BUFFER_SIZE];
static unsigned SBEMU_DirectCount;

// DMA may delay the drain for many periods. Keep the first batch in order.
static void SBEMU_WriteDirect(uint8_t value)
{
    if(SBEMU_DirectCount < sizeof(SBEMU_DirectBuffer))
        SBEMU_DirectBuffer[SBEMU_DirectCount++] = value;
}

// Capacity is in samples, including space for the in-place 8 to 16 bit conversion.
int SBEMU_DrainDirect(int16_t* dst, unsigned capacity)
{
    unsigned n = SBEMU_DirectCount;
    if(n < 3 || n > capacity || n > sizeof(SBEMU_DirectBuffer))
        return 0;
    memcpy(dst, SBEMU_DirectBuffer, n);
    SBEMU_DirectCount = 0;
    return n;
}

// Preserve the mono samples before gains or synthesis. Only a short
// hardware write needs storage, and the oldest audio always goes first.
static int16_t SBEMU_DirectTail[SBEMU_DIRECT_TAIL_MAX];
static int SBEMU_DirectLeft;

int SBEMU_TakeDirectTail(int16_t* dst, int space)
{
    int n = SBEMU_DirectLeft;
    if(!n || space <= 0)
        return 0;
    if(n > space)
        n = space;
    memcpy(dst, SBEMU_DirectTail, n * sizeof(*dst));
    SBEMU_DirectLeft -= n;
    if(SBEMU_DirectLeft)
        memmove(SBEMU_DirectTail, SBEMU_DirectTail+n, SBEMU_DirectLeft * sizeof(*dst));
    return n;
}

void SBEMU_KeepDirectTail(const int16_t* src, int frames)
{
    if(frames > 0 && frames <= SBEMU_DIRECT_TAIL_MAX)
    {
        memcpy(SBEMU_DirectTail, src, frames * sizeof(*src));
        SBEMU_DirectLeft = frames;
    }
}

static uint8_t SBEMU_IRQMask(int irq)
{
    for(unsigned int i = 0; i < countof(SBEMU_IRQMap); ++i)
        if(SBEMU_IRQMap[i] == irq)
            return 1u << i;
    return 0;
}

static void SBMEU_UpdateTCSampleRate()
{
    if(!SBEMU_UseTimeConst)
        return;

    SBEMU_SampleRate = 0;
    if (SBEMU_FixTC != 0) for(int i = 0; i < 3; ++i)
    {
        if(SBEMU_TimeConst >= SBEMU_TimeConstantMapMono[i][0]-3 && SBEMU_TimeConst <= SBEMU_TimeConstantMapMono[i][0]+3)
        {
            SBEMU_SampleRate = SBEMU_TimeConstantMapMono[i][1] / SBEMU_GetChannels();
            break;
        }
    }

    int original_sample_rate = 0;
    if(!SBEMU_SampleRate || SBEMU_FIXTC_THRESHOLD)
    {
        uint8_t tc = SBEMU_TimeConst;
        uint8_t limit = 212; //23K Hz. limit time constant. reference: sblaster.cpp from DOSBox-X.
        if(SBEMU_DSPVER >= 0x0400) //SB16
            limit = SBEMU_GetBits() == 2 ? 165 : (SBEMU_GetBits() == 3 ? 179 : (SBEMU_GetBits() == 4 ? 172 : 234));
        else if(SBEMU_DSPVER >= 0x0200 && SBEMU_DSPVER < 0x300) //SB16
            limit = SBEMU_GetBits() == 2 ? 189 : (SBEMU_GetBits() <= 4 ? 172 : ((SBEMU_HighSpeed?234:210)));
        else //SBPro
            limit = SBEMU_GetBits() == 2 ? 165 : (SBEMU_GetBits() == 3 ? 179 : (SBEMU_GetBits() == 4 ? 172 : (SBEMU_HighSpeed?234:212)));
        //DBG_Log("tc val: %d, limit: %d, bits: %d\n", value, limit, SBEMU_GetBits());
        tc = min(tc, limit);
        original_sample_rate = 256000000/(65536-(tc<<8)) / SBEMU_GetChannels();
        if(!SBEMU_SampleRate || abs(SBEMU_SampleRate-original_sample_rate) > SBEMU_FixTC )
            SBEMU_SampleRate = original_sample_rate;
    }
    _LOG("tc=%d sample rate %d, original sample rate %d ch=%d\n", SBEMU_TimeConst, SBEMU_SampleRate, original_sample_rate, SBEMU_GetChannels());

    SBEMU_UseTimeConst = SBEMU_GetChannels();
}


void SBEMU_Mixer_WriteAddr(int16_t port, uint8_t value)
{
    _LOG("SBEMU: mixer write addr: %x %x\n", port, value);
    SBEMU_MixerRegIndex = value;
}

void SBEMU_Mixer_Write(uint16_t port, uint8_t value)
{
    _LOG("SBEMU: mixer write: %x\n", value);
    //Geode: 80h/81h (IRQ and DMA select) are read-only here: SBEMU cannot move its IRQ or DMA, and a program
    //that wrote IRQ7 would read back IRQ7 while the interrupts still come on the configured line
    if(SBEMU_MixerRegIndex == SBEMU_MIXERREG_INT_SETUP || SBEMU_MixerRegIndex == SBEMU_MIXERREG_DMA_SETUP)
        return;
    SBEMU_MixerRegs[SBEMU_MixerRegIndex] = value;
    if(SBEMU_MixerRegIndex == SBEMU_MIXERREG_RESET)
    {
        //special IRQ&DMA regs
        SBEMU_MixerRegs[SBEMU_MIXERREG_INT_SETUP] = SBEMU_IRQMask(SBEMU_IRQ);
        SBEMU_MixerRegs[SBEMU_MIXERREG_DMA_SETUP] = ((1<<SBEMU_DMA)|(SBEMU_HDMA?(1<<SBEMU_HDMA):0))&0xEB;
        SBEMU_MixerRegs[SBEMU_MIXERREG_MODEFILTER] = 0xFD; //mask out stereo

        // Mixer Registers are documented here:
        // https://pdos.csail.mit.edu/6.828/2018/readings/hardware/SoundBlaster.pdf

        // bits: 0000VVV0 (3 bits volume, LSB is zero)
        static const uint8_t MONO_3BIT_FULL = (7 << 1);

        SBEMU_MixerRegs[SBEMU_MIXERREG_MASTERVOL] = MONO_3BIT_FULL; // default 4
        SBEMU_MixerRegs[SBEMU_MIXERREG_MIDIVOL] = MONO_3BIT_FULL; // default 4
        SBEMU_MixerRegs[SBEMU_MIXERREG_CDVOL] = MONO_3BIT_FULL; // default 0

        // bits: 00000VV0 (2 bits volume, LSB is zero)
        static const uint8_t MONO_2BIT_FULL = (3 << 1);

        SBEMU_MixerRegs[SBEMU_MIXERREG_VOICEVOL] = MONO_2BIT_FULL; // default 0

        if(SBEMU_DSPVER < 0x0400) //before SB16
        {
            // bits: LLL0RRR0 (3 bits per channel, LSB in each nibble is zero)
            static const uint8_t STEREO_3BIT_FULL = ((7 << 1) << 4) | (7 << 1);

            SBEMU_MixerRegs[SBEMU_MIXERREG_VOICESTEREO] = STEREO_3BIT_FULL;
            SBEMU_MixerRegs[SBEMU_MIXERREG_MASTERSTEREO] = STEREO_3BIT_FULL;
            SBEMU_MixerRegs[SBEMU_MIXERREG_MIDISTEREO] = STEREO_3BIT_FULL;
            SBEMU_MixerRegs[SBEMU_MIXERREG_CDSTEREO] = STEREO_3BIT_FULL;
        }
        else //SB16
        {
            // bits: LLLLRRRR (4 bits per channel)
            static const uint8_t STEREO_4BIT_FULL = (0xF << 4) | 0xF;

            SBEMU_MixerRegs[SBEMU_MIXERREG_VOICESTEREO] = STEREO_4BIT_FULL;
            SBEMU_MixerRegs[SBEMU_MIXERREG_MASTERSTEREO] = STEREO_4BIT_FULL;
            SBEMU_MixerRegs[SBEMU_MIXERREG_MIDISTEREO] = STEREO_4BIT_FULL;
            SBEMU_MixerRegs[SBEMU_MIXERREG_CDSTEREO] = STEREO_4BIT_FULL;

            // bits: VVVVV000 (5 MSB volume, 3 LSB are zero)
            static const uint8_t SINGLE_5BIT_FULL = 0x1F << 3;

            SBEMU_MixerRegs[SBEMU_MIXRREG_MASTERL] = SINGLE_5BIT_FULL;
            SBEMU_MixerRegs[SBEMU_MIXRREG_MASTERR] = SINGLE_5BIT_FULL;
            SBEMU_MixerRegs[SBEMU_MIXRREG_VOICEL] = SINGLE_5BIT_FULL;
            SBEMU_MixerRegs[SBEMU_MIXRREG_VOICER] = SINGLE_5BIT_FULL;
            SBEMU_MixerRegs[SBEMU_MIXRREG_MIDIL] = SINGLE_5BIT_FULL;
            SBEMU_MixerRegs[SBEMU_MIXRREG_MIDIR] = SINGLE_5BIT_FULL;
            SBEMU_MixerRegs[SBEMU_MIXRREG_CDL] = SINGLE_5BIT_FULL;
            SBEMU_MixerRegs[SBEMU_MIXRREG_CDR] = SINGLE_5BIT_FULL;
        }
    }
    if(SBEMU_DSPVER >= 0x0400) //SB16
    {
        if(SBEMU_MixerRegIndex >= SBEMU_MIXRREG_MASTERL && SBEMU_MixerRegIndex <= SBEMU_MIXRREG_CDR)
        {
            //5bits, drop 1 bit
            value = (value >> 4)&0xF;
            switch(SBEMU_MixerRegIndex)
            {
                case SBEMU_MIXRREG_MASTERL: SBEMU_MixerRegs[SBEMU_MIXERREG_MASTERSTEREO] &= 0x0F; SBEMU_MixerRegs[SBEMU_MIXERREG_MASTERSTEREO] |= (value<<4); break;
                case SBEMU_MIXRREG_MASTERR: SBEMU_MixerRegs[SBEMU_MIXERREG_MASTERSTEREO] &= 0xF0; SBEMU_MixerRegs[SBEMU_MIXERREG_MASTERSTEREO] |= value; break;
                case SBEMU_MIXRREG_VOICEL: SBEMU_MixerRegs[SBEMU_MIXERREG_VOICESTEREO] &= 0x0F; SBEMU_MixerRegs[SBEMU_MIXERREG_VOICESTEREO] |= (value<<4); break;
                case SBEMU_MIXRREG_VOICER: SBEMU_MixerRegs[SBEMU_MIXERREG_VOICESTEREO] &= 0xF0; SBEMU_MixerRegs[SBEMU_MIXERREG_VOICESTEREO] |= value; break;
                case SBEMU_MIXRREG_MIDIL: SBEMU_MixerRegs[SBEMU_MIXERREG_MIDISTEREO] &= 0x0F; SBEMU_MixerRegs[SBEMU_MIXERREG_MIDISTEREO] |= (value<<4); break;
                case SBEMU_MIXRREG_MIDIR: SBEMU_MixerRegs[SBEMU_MIXERREG_MIDISTEREO] &= 0xF0; SBEMU_MixerRegs[SBEMU_MIXERREG_MIDISTEREO] |= value; break;
                case SBEMU_MIXRREG_CDL: SBEMU_MixerRegs[SBEMU_MIXERREG_CDSTEREO] &= 0x0F; SBEMU_MixerRegs[SBEMU_MIXERREG_CDSTEREO] |= (value<<4); break;
                case SBEMU_MIXRREG_CDR: SBEMU_MixerRegs[SBEMU_MIXERREG_CDSTEREO] &= 0xF0; SBEMU_MixerRegs[SBEMU_MIXERREG_CDSTEREO] |= value; break;
            }
        }
        else if(SBEMU_MixerRegIndex == SBEMU_MIXERREG_MASTERSTEREO ||
                SBEMU_MixerRegIndex == SBEMU_MIXERREG_VOICESTEREO ||
                SBEMU_MixerRegIndex == SBEMU_MIXERREG_MIDISTEREO ||
                SBEMU_MixerRegIndex == SBEMU_MIXERREG_CDSTEREO)
        {
            // Legacy 4-bit steps are 4 dB; map them to the matching odd
            // 5-bit levels so both register interfaces control the same gain.
            uint8_t left = ((((value >> 4) << 1) | 1) << 3);
            uint8_t right = (((((value & 0x0F) << 1) | 1)) << 3);
            switch(SBEMU_MixerRegIndex)
            {
                case SBEMU_MIXERREG_MASTERSTEREO: SBEMU_MixerRegs[SBEMU_MIXRREG_MASTERL] = left; SBEMU_MixerRegs[SBEMU_MIXRREG_MASTERR] = right; break;
                case SBEMU_MIXERREG_VOICESTEREO: SBEMU_MixerRegs[SBEMU_MIXRREG_VOICEL] = left; SBEMU_MixerRegs[SBEMU_MIXRREG_VOICER] = right; break;
                case SBEMU_MIXERREG_MIDISTEREO: SBEMU_MixerRegs[SBEMU_MIXRREG_MIDIL] = left; SBEMU_MixerRegs[SBEMU_MIXRREG_MIDIR] = right; break;
                case SBEMU_MIXERREG_CDSTEREO: SBEMU_MixerRegs[SBEMU_MIXRREG_CDL] = left; SBEMU_MixerRegs[SBEMU_MIXRREG_CDR] = right; break;
            }
        }
    }
    if(SBEMU_MixerRegIndex == SBEMU_MIXERREG_MODEFILTER)
    {
        //divide channels: channels might be set later than time const, order opposite to the SB programming guide.
        SBMEU_UpdateTCSampleRate(); //recalc sample rate using new channel count
    }
}

uint8_t SBEMU_Mixer_Read(uint16_t port)
{
    _LOG("SBEMU: mixer read: %x\n", SBEMU_MixerRegs[SBEMU_MixerRegIndex]);
    return SBEMU_MixerRegs[SBEMU_MixerRegIndex];
}

void SBEMU_DSP_Reset(uint16_t port, uint8_t value)
{
    _LOG("SBEMU: DSP reset: %d\n",value);
    if(value == 1)
    {
        SBEMU_ResetState = SBEMU_RESET_START;
        SBEMU_MixerRegs[SBEMU_MIXERREG_MODEFILTER] = 0xFD; //mask out stereo
        SBEMU_MixerRegIndex = 0;
        SBEMU_DSPCMD = SBEMU_DSPCMD_INVALID;
        SBEMU_DSPCMD_Subindex = 0;
        SBEMU_DSPDATA_Subindex = 0;
        SBEMU_Started = 0;
        SBEMU_Paused = 0;
        SBEMU_Samples = 0;
        SBEMU_Auto = 0;
        SBEMU_Bits = 8;
        SBEMU_Pos = 0;
        SBEMU_HighSpeed = 0;
        SBEMU_TriggerIRQ = 0;
        SBEMU_DetectionCounter = 0;
        SBEMU_DirectCount = 0;
        SBEMU_DirectLeft = 0;
        SBEMU_DACSpeaker = 0;
        SBEMU_DirectBuffer[0] = 0;
        SBEMU_PendingByte = -1;
        SBEMU_Signed = 0;
        SBEMU_DMAID_A = 0xAA;
        SBEMU_DMAID_X = 0x96;
        SBEMU_UseTimeConst = 0;

        //SBEMU_Mixer_WriteAddr(0, SBEMU_MIXERREG_RESET);
        //SBEMU_Mixer_Write(0, 1);
    }
    if(value == 0 && SBEMU_ResetState == SBEMU_RESET_START)
        SBEMU_ResetState = SBEMU_RESET_POLL;
}

int SBEMU_DSP_Write(uint16_t port, uint8_t value)
{
    _LOG("SBEMU: DSP write %02x, original: %02x\n", value, SBEMU_DSPCMD);
    if(SBEMU_HighSpeed) //highspeed won't accept further commands, need reset
        return FALSE;
    int OldStarted = SBEMU_Started;
    int replacing = SBEMU_Paused;
    if(SBEMU_DSPCMD == -1)
    {
        SBEMU_DSPCMD = value;
        SBEMU_DSPCMD_Subindex = 0;
        switch(SBEMU_DSPCMD)
        {
            case SBEMU_CMD_TRIGGER_IRQ:
            case SBEMU_CMD_TRIGGER_IRQ16:
            {
                SBEMU_MixerRegs[SBEMU_MIXERREG_INT_STS] |= SBEMU_DSPCMD == SBEMU_CMD_TRIGGER_IRQ ? 0x1 : 0x2;
                SBEMU_TriggerIRQ = 1;
                SBEMU_DSPCMD = SBEMU_DSPCMD_INVALID;
                //SBEMU_ExtFuns->RaiseIRQ(SBEMU_GetIRQ());

                //the client(game) code may use those (similar) code to detect sound blaster:
                //
                //static volatile int interrupt_working = 0;
                //void irq_detect() {interrupt_working = 1; }
                //...
                //STI
                //install_irq_handler(irq_detect);
                //out(0x220, 0xF2) <---- POINT A, trigger IRQ
                //if(!interrupt_working) <-----POINT B, check IRQ happens
                //{ fail: sb not found}
                //else
                //{ continue detection }
                //
                //for a real sound blaster, irq is trigger imemediately on POINT A, like we directly call SBEMU_ExtFuns->RaiseIRQ(SBEMU_GetIRQ()); here
                //but SBEMU_ExtFuns->RaiseIRQ(SBEMU_GetIRQ()) will not work because we need a right context 
                //(i.e. QEMM_GetIOPrtTrap_Context but it is not the original context, and still another context is needed for HDPMI)
                //so we trigger the SB IRQ in PCI sound card interrupt, but it doesn't happen immediately, only periodically
                //so when PCI sound card interrupt happens, the client may already exec pass the POINT B
                //that's why the delay is used here, at POINT A, to wait PCI sound card interrupt so the ISR will issue a virtual SB IRQ before POINT B

                SBEMU_DELAY_FOR_IRQ; //hack: add CPU delay so that sound interrupt raises virtual IRQ when games handler is installed (timing issue)
            }
            break;
            case SBEMU_CMD_DAC_SPEAKER_ON:
                SBEMU_DACSpeaker = 1;
                SBEMU_DSPCMD = SBEMU_DSPCMD_INVALID;
                break;
            case SBEMU_CMD_DAC_SPEAKER_OFF:
                SBEMU_DACSpeaker = 0;
                SBEMU_DSPCMD = SBEMU_DSPCMD_INVALID;
                break;
            case SBEMU_CMD_HALT_DMA:
            case SBEMU_CMD_CONTINUE_DMA:
            case SBEMU_CMD_CONTINUE_DMA16:
            case SBEMU_CMD_HALT_DMA16:
            {
                // ADPCM uses the 8-bit DMA controller. Continue only a halted block.
                int high = value == SBEMU_CMD_HALT_DMA16 || value == SBEMU_CMD_CONTINUE_DMA16;
                if(high == (SBEMU_Bits == 16))
                {
                    if(value == SBEMU_CMD_HALT_DMA || value == SBEMU_CMD_HALT_DMA16)
                    {
                        if(SBEMU_Started) SBEMU_Paused = TRUE;
                        SBEMU_Started = FALSE;
                    }
                    else if(SBEMU_Paused)
                    {
                        replacing = FALSE;
                        SBEMU_Started = TRUE; // common start path clears Paused
                    }
                }
                SBEMU_DSPCMD = SBEMU_DSPCMD_INVALID;
            }
            break;
            case SBEMU_CMD_8BIT_OUT_AUTO_HS:
            case SBEMU_CMD_8BIT_OUT_AUTO:
            case SBEMU_CMD_8BIT_OUT_1_HS:
            {
                SBEMU_Auto = SBEMU_DSPCMD==SBEMU_CMD_8BIT_OUT_AUTO_HS || SBEMU_DSPCMD==SBEMU_CMD_8BIT_OUT_AUTO;
                SBEMU_Bits = 8;
                SBEMU_Signed = 0;
                SBEMU_HighSpeed = (SBEMU_DSPCMD==SBEMU_CMD_8BIT_OUT_AUTO_HS || SBEMU_DSPCMD==SBEMU_CMD_8BIT_OUT_1_HS);
                //DBG_Log("Hispeed: %d\n", SBEMU_HighSpeed);
                SBMEU_UpdateTCSampleRate(); //hispeed will affect the TC limit, update it
                SBEMU_Started = TRUE; //start transfer
                SBEMU_DSPCMD = SBEMU_DSPCMD_INVALID;
                SBEMU_Pos = 0;
            }
            break;
            case SBEMU_CMD_2BIT_OUT_AUTO:
            case SBEMU_CMD_3BIT_OUT_AUTO:
            case SBEMU_CMD_4BIT_OUT_AUTO:
            {
                SBEMU_Auto = TRUE;
                SBEMU_ADPCM.useRef = TRUE;
                SBEMU_ADPCM.step = 0;
                SBEMU_Bits = (SBEMU_DSPCMD == SBEMU_CMD_2BIT_OUT_1 || SBEMU_DSPCMD == SBEMU_CMD_2BIT_OUT_1_NREF || SBEMU_DSPCMD == SBEMU_CMD_2BIT_OUT_AUTO) ? 2 :
                     (SBEMU_DSPCMD == SBEMU_CMD_4BIT_OUT_1 || SBEMU_DSPCMD == SBEMU_CMD_4BIT_OUT_1_NREF || SBEMU_DSPCMD == SBEMU_CMD_4BIT_OUT_AUTO) ? 4 : 3;
                SBEMU_MixerRegs[SBEMU_MIXERREG_MODEFILTER] &= ~0x2;
                SBEMU_Started = TRUE; //start transfer here
                SBEMU_DSPCMD = SBEMU_DSPCMD_INVALID;
                SBEMU_Pos = 0;
            }
            break;
            case SBEMU_CMD_EXIT_16BIT_AUTO:
            case SBEMU_CMD_EXIT_8BIT_AUTO:
            {
                if(SBEMU_Auto == TRUE && (SBEMU_Bits == 16) == (value == SBEMU_CMD_EXIT_16BIT_AUTO))
                    SBEMU_Auto = SBEMU_AUTO_EXIT;
                SBEMU_DSPCMD = SBEMU_DSPCMD_INVALID;
            }
            break;
            case SBEMU_CMD_CONTINUE_AUTO:
            case SBEMU_CMD_CONTINUE_AUTO16:
            {
                // Cubic Player also sends these during normal playback.
                // Never restart an unrelated, halted or single-cycle transfer.
                if(SBEMU_Auto == SBEMU_AUTO_EXIT && !SBEMU_Paused &&
                   SBEMU_Bits == (value == SBEMU_CMD_CONTINUE_AUTO16 ? 16 : 8))
                    SBEMU_Auto = SBEMU_Started = TRUE;
                SBEMU_DSPCMD = SBEMU_DSPCMD_INVALID;
            }
            break;
            case SBEMU_CMD_8BIT_DIRECT:
            {
                SBEMU_DSPCMD = SBEMU_DSPCMD_DIRECT;
            }
            break;
            case 0x2A: //unknown commands
            {
                SBEMU_DSPCMD = SBEMU_DSPCMD_INVALID;
            }
            break;
        }
        if(SBEMU_DSPCMD == value && !SBEMU_CommandPending(value))
        {   //Geode: a command SBEMU does not implement - answer what is cheap to answer, skip its parameters
            int n = SBEMU_UnknownParamCount(value);
            ++SBEMU_UnknownCmds;
            if(value == 0xD8) //speaker status
                SBEMU_PendingByte = SBEMU_DACSpeaker ? 0xFF : 0x00;
            else if(value == 0x20) //direct ADC: silence
                SBEMU_PendingByte = 0x80;
            else if(value == 0x0F || value == 0xF9) //ASP / internal register read: nothing there
                SBEMU_PendingByte = 0x00;
            if(n == 0)
                SBEMU_DSPCMD = SBEMU_DSPCMD_INVALID;
            else if(n == 1)
                SBEMU_DSPCMD = SBEMU_DSPCMD_SKIP1;
            else
            {
                SBEMU_DSPCMD = SBEMU_DSPCMD_SKIP2;
                SBEMU_DSPCMD_Subindex = 2 - n; //SKIP2 counts up to 2: 3 parameters start at -1
            }
        }
    }
    else
    {
        switch(SBEMU_DSPCMD)
        {
            case SBEMU_CMD_SET_TIMECONST:
            {
                SBEMU_TimeConst = value;
                SBEMU_UseTimeConst = SBEMU_GetChannels();
                SBMEU_UpdateTCSampleRate();

                SBEMU_DSPCMD_Subindex = 2; //only 1byte
                //_LOG("SBEMU: set sampling rate: %d", SBEMU_SampleRate);
            }
            break;
            case SBEMU_CMD_SET_SIZE: //used for auto command
            case SBEMU_CMD_8BIT_OUT_1:
            {
                if(SBEMU_DSPCMD_Subindex++ == 0)
                    SBEMU_LengthLow = value;
                else
                {
                    SBEMU_Samples = SBEMU_LengthLow | (value<<8);
                    SBEMU_Started = SBEMU_DSPCMD==SBEMU_CMD_8BIT_OUT_1; //start transfer
                    SBEMU_Paused = FALSE; // 48h also replaces the previous block size
                    SBEMU_HighSpeed = FALSE;
                    SBEMU_Auto = FALSE;
                    if(SBEMU_Started)
                    {
                        SBEMU_Bits = 8;
                        SBEMU_Signed = 0;
                        SBEMU_Pos = 0;
                    }
                }
            }
            break;
            case SBEMU_CMD_2BIT_OUT_1:
            case SBEMU_CMD_2BIT_OUT_1_NREF:
            case SBEMU_CMD_3BIT_OUT_1:
            case SBEMU_CMD_3BIT_OUT_1_NREF:
            case SBEMU_CMD_4BIT_OUT_1:
            case SBEMU_CMD_4BIT_OUT_1_NREF:
            {
                if(SBEMU_DSPCMD_Subindex++ == 0)
                    SBEMU_LengthLow = value;
                else
                {
                    SBEMU_Samples = SBEMU_LengthLow | (value<<8);
                    SBEMU_Auto = FALSE;
                    SBEMU_ADPCM.useRef = (SBEMU_DSPCMD==SBEMU_CMD_2BIT_OUT_1 || SBEMU_DSPCMD==SBEMU_CMD_3BIT_OUT_1 || SBEMU_DSPCMD==SBEMU_CMD_4BIT_OUT_1);
                    if(SBEMU_ADPCM.useRef)
                        SBEMU_ADPCM.step = 0;
                    SBEMU_Bits = (SBEMU_DSPCMD == SBEMU_CMD_2BIT_OUT_1 || SBEMU_DSPCMD == SBEMU_CMD_2BIT_OUT_1_NREF || SBEMU_DSPCMD == SBEMU_CMD_2BIT_OUT_AUTO) ? 2 :
                     (SBEMU_DSPCMD == SBEMU_CMD_4BIT_OUT_1 || SBEMU_DSPCMD == SBEMU_CMD_4BIT_OUT_1_NREF || SBEMU_DSPCMD == SBEMU_CMD_4BIT_OUT_AUTO) ? 4 : 3;
                    SBEMU_MixerRegs[SBEMU_MIXERREG_MODEFILTER] &= ~0x2;
                    SBEMU_Started = TRUE; //start transfer here
                    SBEMU_Pos = 0;
                }
            }
            break;
            // SB16 commands 41h and 42h share the sample-rate register.
            case SBEMU_CMD_SET_SAMPLERATE_I:
            case SBEMU_CMD_SET_SAMPLERATE: //command start: sample rate, next command: mode
            {
                if(SBEMU_DSPCMD_Subindex++ == 0)
                    SBEMU_RateHigh = value;
                else if(SBEMU_RateHigh || value)
                {
                    // Keep the previous clock until a complete nonzero rate arrives.
                    SBEMU_SampleRate = (SBEMU_RateHigh << 8) | value;
                    SBEMU_UseTimeConst = 0;
                }
            }
            break;
            case SBEMU_CMD_8OR16_8_OUT_1:
            case SBEMU_CMD_8OR16_8_OUT_AUTO:
            case SBEMU_CMD_8OR16_8_OUT_AUTO_NOFIFO:
            case SBEMU_CMD_8OR16_16_OUT_1:
            case SBEMU_CMD_8OR16_16_OUT_AUTO:
            case SBEMU_CMD_8OR16_16_OUT_AUTO_NOFIFO:
            {
                SBEMU_CmdAuto = (SBEMU_DSPCMD==SBEMU_CMD_8OR16_8_OUT_AUTO || SBEMU_DSPCMD==SBEMU_CMD_8OR16_16_OUT_AUTO ||
                    SBEMU_DSPCMD==SBEMU_CMD_8OR16_8_OUT_AUTO_NOFIFO || SBEMU_DSPCMD==SBEMU_CMD_8OR16_16_OUT_AUTO_NOFIFO);
                SBEMU_Cmd16 = (SBEMU_DSPCMD & 0xF0) == 0xB0; //Geode: the command sets the sample size
                SBEMU_DSPCMD = value & 0x30; // only sign and stereo are mode bits
                SBEMU_DSPCMD_Subindex = 0;
            }
            break;
            case SBEMU_CMD_MODE_PCM8_MONO:
            case SBEMU_CMD_MODE_PCM8_STEREO:
            case SBEMU_CMD_MODE_PCM16_MONO:
            case SBEMU_CMD_MODE_PCM16_STEREO:
            {
                if(SBEMU_DSPCMD_Subindex++ == 0)
                    SBEMU_LengthLow = value;
                else
                {
                    SBEMU_Samples = SBEMU_LengthLow | (value<<8);
                    SBEMU_Auto = SBEMU_CmdAuto;
                    //Geode: size from the command (Bxh/Cxh), sign from bit 4 of the mode byte (it is not a size bit)
                    SBEMU_Bits = SBEMU_Cmd16 ? 16 : 8;
                    SBEMU_Signed = (SBEMU_DSPCMD & 0x10) != 0;
                    SBEMU_MixerRegs[SBEMU_MIXERREG_MODEFILTER] &= ~0x2;
                    SBEMU_MixerRegs[SBEMU_MIXERREG_MODEFILTER] |= (SBEMU_DSPCMD==SBEMU_CMD_MODE_PCM8_STEREO || SBEMU_DSPCMD==SBEMU_CMD_MODE_PCM16_STEREO) ? 0x2 : 0;
                    SBEMU_Started = TRUE; //start transfer here
                    SBEMU_Pos = 0;
                }
            }
            break;
            case SBEMU_CMD_DSP_ID:
            {
                SBEMU_idbyte = value;
            }
            break;
            case SBEMU_DSPCMD_DIRECT:
            {
                SBEMU_WriteDirect(value);
                SBEMU_DSPCMD_Subindex = 2;
            }
            break;
            case SBEMU_CMD_DSP_WRITE_TESTREG:
            {
                SBEMU_TestReg = value;
                SBEMU_DSPCMD_Subindex = 2;
            }
            break;
            case SBEMU_CMD_DSP_DMA_ID:
            {
                SBEMU_DMAID_A += value ^ SBEMU_DMAID_X;
                SBEMU_DMAID_X = (SBEMU_DMAID_X >> 2u) | (SBEMU_DMAID_X << 6u);
                SBEMU_DSPCMD_Subindex = 2;

                SBEMU_ExtFuns->DMA_Write(SBEMU_DMA, SBEMU_DMAID_A);
            }
            break;
            case SBEMU_DSPCMD_SKIP1:
            {
                SBEMU_DSPCMD_Subindex = 2;
            }
            break;
            case SBEMU_DSPCMD_SKIP2:
            {
                ++SBEMU_DSPCMD_Subindex;
            }
            break;
        }
        if(SBEMU_DSPCMD_Subindex >= 2)
            SBEMU_DSPCMD = SBEMU_DSPCMD_INVALID;
    }
    if(SBEMU_Started && !OldStarted)//handle driver detection
    {
        SBEMU_Paused = FALSE;
        /*if(SBEMU_StartCB)
        {
            CLIS();
            SBEMU_StartCB(); //if don't do this, need always output 0 PCM to keep interrupt alive for now
            STIL();
        }*/

        if(SBEMU_GetSampleBytes() <= 32 && SBEMU_ExtFuns->DMA_Size(SBEMU_GetDMA()) <= 32) //small buffer, probably a detection routine
        {
            //SBEMU_ExtFuns->RaiseIRQ(SBEMU_GetIRQ());
            //SBEMU_Started = FALSE;
            SBEMU_DELAY_FOR_IRQ; //hack: add CPU delay so that sound interrupt raises virtual IRQ when games handler is installed (timing issue)
        }
    }
    // Only a fully decoded replacement (including 48h) ends the old stream.
    return replacing && !SBEMU_Paused;
}

uint8_t SBEMU_DSP_Read(uint16_t port)
{
    _LOG("SBEMU: DSP read.\n");
    if(SBEMU_ResetState == SBEMU_RESET_POLL || SBEMU_ResetState == SBEMU_RESET_START)
    {
        SBEMU_ResetState = SBEMU_RESET_END;
        //_LOG("SBEMU: DSP reset read.\n");
        return 0xAA; //reset ready
    }
    if(SBEMU_DSPCMD == SBEMU_CMD_DSP_GETVER)
    {
        //https://github.com/joncampbell123/dosbox-x/wiki/Hardware:Sound-Blaster:DSP-commands:0xE1
        if(SBEMU_DSPDATA_Subindex++ == 0)
            return SBEMU_DSPVER>>8;
        else
        {
            SBEMU_DSPDATA_Subindex = 0;
            SBEMU_DSPCMD = SBEMU_DSPCMD_INVALID;
            //_LOG("SBEMU: DSP get version.\n");
            return SBEMU_DSPVER&0xFF;
        }
    }
    else if(SBEMU_DSPCMD == SBEMU_CMD_DSP_READ_TESTREG)
    {
        SBEMU_DSPDATA_Subindex = 0;
        SBEMU_DSPCMD = SBEMU_DSPCMD_INVALID;
        return SBEMU_TestReg;
    }
    else if(SBEMU_DSPCMD == SBEMU_CMD_DSP_ID)
    {
        SBEMU_DSPCMD = SBEMU_DSPCMD_INVALID;
        SBEMU_DSPDATA_Subindex = 0;
        return SBEMU_idbyte^0xFF;
    }
    else if(SBEMU_DSPCMD == SBEMU_CMD_DSP_COPYRIGHT)
    {
        if(SBEMU_DSPDATA_Subindex == sizeof(SBEMU_Copyright)-1)
        {
            SBEMU_DSPCMD = SBEMU_DSPCMD_INVALID;
            SBEMU_DSPDATA_Subindex = 0;
            return 0x00; //Geode: the string ends with its zero, as on a real DSP
        }
        return SBEMU_Copyright[SBEMU_DSPDATA_Subindex++];
    }
    if(SBEMU_PendingByte >= 0) //Geode: answer of an otherwise unimplemented command
    {
        int v = SBEMU_PendingByte;
        SBEMU_PendingByte = -1;
        return (uint8_t)v;
    }
    return 0xFF;
}

int SBEMU_IsSigned() { return SBEMU_Signed; }
uint32_t SBEMU_GetUnknownCommands() { return SBEMU_UnknownCmds; }

uint8_t SBEMU_DSP_WriteStatus(uint16_t port)
{
    _LOG("SBEMU: DSP WS\n");
    //return 0; //ready for write (bit7 clear)
    SBEMU_WS += 0x80; //some games will wait on busy first
    return SBEMU_WS;
}

uint8_t SBEMU_DSP_ReadStatus(uint16_t port)
{
    _LOG("SBEMU: DSP RS\n");
    SBEMU_RS += 0x80;
    SBEMU_MixerRegs[SBEMU_MIXERREG_INT_STS] &= ~0x1;
    return SBEMU_RS;
}

uint8_t SBEMU_DSP_INT16ACK(uint16_t port)
{
    SBEMU_MixerRegs[SBEMU_MIXERREG_INT_STS] &= ~0x2;
    return 0xFF;
}

void SBEMU_Init(int irq, int dma, int hdma, int DSPVer, int FixTC, SBEMU_EXTFUNS* extfuns)
{
    if(SBEMU_Auto == SBEMU_AUTO_EXIT)
        SBEMU_Auto = FALSE;
    SBEMU_IRQ = irq;
    SBEMU_DMA = dma;
    SBEMU_HDMA = hdma;
    SBEMU_DSPVER = DSPVer;
    SBEMU_ExtFuns = extfuns;
    SBEMU_FixTC = FixTC;
    if(SBEMU_FixTC == 1 && SBEMU_FIXTC_THRESHOLD)
        SBEMU_FixTC = SBEMU_FIXTC_THRESHOLD;

    SBEMU_Mixer_WriteAddr(0, SBEMU_MIXERREG_RESET);
    SBEMU_Mixer_Write(0, 1);
}

uint8_t SBEMU_GetIRQ()
{
    uint8_t mask = SBEMU_MixerRegs[SBEMU_MIXERREG_INT_SETUP];
    if(!mask || (mask & (mask - 1)))
        return 0xFF;
    unsigned int bit = BSF(mask);
    if(bit >= countof(SBEMU_IRQMap))
        return 0xFF;
    return SBEMU_IRQMap[bit];
}

uint8_t SBEMU_GetDMA()
{
    if(SBEMU_MixerRegs[SBEMU_MIXERREG_DMA_SETUP] == 0)
        return 0xFF;
    int bit = BSF(SBEMU_MixerRegs[SBEMU_MIXERREG_DMA_SETUP]);
    return bit;
}

uint8_t SBEMU_GetHDMA()
{
    // A shared 8-bit channel has no high bit in mixer register 81h.
    // BSF has no defined result for a zero operand.
    uint8_t high = SBEMU_MixerRegs[SBEMU_MIXERREG_DMA_SETUP] & 0xE0;
    return high ? BSF(high) : SBEMU_GetDMA();
}

int SBEMU_HasStarted()
{
    return SBEMU_Started;
}

int SBEMU_IsPaused(void)
{
    return SBEMU_Paused;
}

int SBEMU_PCMInUse(void)
{
    // A halted DMA block is resumable. Direct DAC batches drain at three bytes.
    return SBEMU_Started || SBEMU_Paused || SBEMU_DirectCount >= 3 || SBEMU_DirectLeft;
}

void SBEMU_Stop()
{
    SBEMU_Started = FALSE;
    SBEMU_Paused = FALSE;
    SBEMU_HighSpeed = FALSE;
    SBEMU_Pos = 0;
}

int SBEMU_GetDACSpeaker()
{
    return SBEMU_DACSpeaker;
}

int SBEMU_GetBits()
{
    return SBEMU_Bits;
}

int SBEMU_GetChannels()
{
    return (SBEMU_MixerRegs[SBEMU_MIXERREG_MODEFILTER]&0x2) ? 2 : 1;
}

int SBEMU_GetSampleRate()
{
    return SBEMU_SampleRate;
}

int SBEMU_GetSampleBytes()
{
    return (SBEMU_Samples + 1)*max(8, SBEMU_Bits)/8;
}

int SBEMU_GetAuto()
{
    return SBEMU_Auto == TRUE;
}

int SBEMU_GetPos()
{
    return SBEMU_Pos;
}

int SBEMU_SetPos(int pos)
{
    if(pos >= SBEMU_GetSampleBytes())
        SBEMU_MixerRegs[SBEMU_MIXERREG_INT_STS] |= SBEMU_GetBits() <= 8 ? 0x01 : 0x02;
    return SBEMU_Pos = pos;
}

int SBEMU_IRQTriggered()
{
    return SBEMU_TriggerIRQ;
}
void SBEMU_SetIRQTriggered(int triggered)
{
    SBEMU_TriggerIRQ = triggered;
}

uint8_t SBEMU_GetMixerReg(uint8_t index)
{
    return SBEMU_MixerRegs[index];
}

/* Geode: decode in a static buffer. This runs inside the audio interrupt, so
   malloc() (non-reentrant, unchecked NULL) must not be used here. */
static uint8_t SBEMU_ADPCM_Tmp[16384];

int SBEMU_DecodeADPCM(uint8_t* adpcm, int bytes)
{
    int start = 0;
    if(bytes > (int)sizeof(SBEMU_ADPCM_Tmp) / (9/SBEMU_Bits))
        bytes = (int)sizeof(SBEMU_ADPCM_Tmp) / (9/SBEMU_Bits);
    if(SBEMU_ADPCM.useRef)
    {
        SBEMU_ADPCM.useRef = FALSE;
        SBEMU_ADPCM.ref = *adpcm;
        SBEMU_ADPCM.step = 0;
        ++start;
    }

    int outbytes = bytes * (9/SBEMU_Bits);
    uint8_t* pcm = SBEMU_ADPCM_Tmp;
    int outcount = 0;

    for(int i = start; i < bytes; ++i)
    {
        if(SBEMU_Bits == 2)
        {
            pcm[outcount++]=decode_ADPCM_2_sample((adpcm[i] >> 6) & 0x3,&SBEMU_ADPCM.ref,&SBEMU_ADPCM.step);
            pcm[outcount++]=decode_ADPCM_2_sample((adpcm[i] >> 4) & 0x3,&SBEMU_ADPCM.ref,&SBEMU_ADPCM.step);
            pcm[outcount++]=decode_ADPCM_2_sample((adpcm[i] >> 2) & 0x3,&SBEMU_ADPCM.ref,&SBEMU_ADPCM.step);
            pcm[outcount++]=decode_ADPCM_2_sample((adpcm[i] >> 0) & 0x3,&SBEMU_ADPCM.ref,&SBEMU_ADPCM.step);
        }
        else if(SBEMU_Bits == 3)
        {
            pcm[outcount++]=decode_ADPCM_3_sample((adpcm[i] >> 5) & 0x7,&SBEMU_ADPCM.ref,&SBEMU_ADPCM.step);
            pcm[outcount++]=decode_ADPCM_3_sample((adpcm[i] >> 2) & 0x7,&SBEMU_ADPCM.ref,&SBEMU_ADPCM.step);
            pcm[outcount++]=decode_ADPCM_3_sample((adpcm[i] & 0x3) << 1,&SBEMU_ADPCM.ref,&SBEMU_ADPCM.step);
        }
        else if(SBEMU_Bits == 4)
        {
            pcm[outcount++]=decode_ADPCM_4_sample(adpcm[i] >> 4,&SBEMU_ADPCM.ref,&SBEMU_ADPCM.step);
            pcm[outcount++]=decode_ADPCM_4_sample(adpcm[i]& 0xf,&SBEMU_ADPCM.ref,&SBEMU_ADPCM.step);
        }
    }
    //assert(outcount <= outbytes);
    _LOG("SBEMU: adpcm decode: %d %d", outcount, outbytes);
    memcpy(adpcm, pcm, outcount);
    return outcount;
}

int SBEMU_GetDetectionCounter()
{
    return SBEMU_DetectionCounter; 
}

void SBEMU_SetDetectionCounter(int c)
{
    SBEMU_DetectionCounter = c;
}
