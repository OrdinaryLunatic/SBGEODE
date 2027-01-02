#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <conio.h>
#include <stdbool.h>
#include <dos.h>
#include <stdarg.h>
#include <dpmi/dbgutil.h>
#include <sbemucfg.h>
#include <pic.h>
#include <opl3emu.h>
#include <vdma.h>
#include <virq.h>
#include <sbemu.h>
#include <untrapio.h>
#include <vmpu.h>
#include <vpcspeaker.h>
#include "qemm.h"
#include "hdpmipt.h"
#include "serial.h"
#include "irqguard.h"
#include "utility.h"
#include <math.h>
#include <go32.h>
#include <sys/farptr.h>

#include <au_cards/au_cards.h>
#include <au_cards/pcibios.h>

#ifdef AU_CARDS_LINK_GEODE
extern one_sndcard_info GEODE_sndcard_info;
extern int GEODE_telemetry_read(struct mpxplay_audioout_info_s *aui,
                                unsigned int selector,uint32_t *value);
extern void GEODE_set_isr_context(int isr);
extern int GEODE_isr_context_failed(void);
extern int GEODE_wait_for_irq(struct mpxplay_audioout_info_s *aui);
extern int GEODE_restart_ready(struct mpxplay_audioout_info_s *aui);
extern int GEODE_check_bm0(struct mpxplay_audioout_info_s *aui, int started);
extern int GEODE_set_cdin_isr(struct mpxplay_audioout_info_s *aui, unsigned int percent);
#endif
#ifdef AU_CARDS_LINK_GEODE
#endif

static const char *
PROGNAME = "SBEMU";


#ifndef MAIN_SBEMU_VER
#define MAIN_SBEMU_VER "1.0.3"
#endif
#ifndef GEODE_AUTHOR
#define GEODE_AUTHOR "OrdinaryLunatic"
#endif
#ifndef GEODE_URL
#define GEODE_URL "https://github.com/OrdinaryLunatic/SBGEODE"
#endif

#define MAIN_TRAP_PMPIC_ONDEMAND 0 //now we need a Virtual PIC to hide some IRQ for protected mode games
#define MAIN_TRAP_RMPIC_ONDEMAND 1 //don't hide IRQ for rm, as some driver(i.e.usbuhci) will use it
#define MAIN_INSTALL_RM_ISR 1 //not needed. but to workaround some rm games' problem. need RAW_HOOk in dpmi_dj2.c - disble for more tests.
#define MAIN_ISR_CHAINED 0 //auto calls next handler AFTER current handler exits - cause more mode switches, disable for more tests.
#define MAIN_VMPU_HDPMI_MEMFIX 1 //workaround hdpmi bug that a TSR allocated memory being treated as primary client's, also better by avoiding DPMI memory fragments
                            //details on '_freeclientmemory' at I31MEM.ASM of HDPMI.
#define MAIN_PCM_RESAMPLE_INTERPOLATION 0

#define MAIN_SETIF 1 //merge form vdpmi branch, not suree if this works well enough

//note: use __dpmi_get_and_disable_virtual_interrupt_state()/__dpmi_get_and_enable_virtual_interrupt_state() causes crash.
//needs to find why HDPMI traps #GP well but int31h not not working.
#if MAIN_SETIF
#define SETIF()  __asm__ __volatile__("sti") //STI() //call __dpmi_get_and_disable_virtual_interrupt_state() directly
#define RESETIF() __asm__ __volatile__("cli") //CLI() //call __dpmi_get_and_enable_virtual_interrupt_state() directly
#else
#define SETIF() 
#define RESETIF() 
#endif

#define MAIN_TSR_INT 0x2D   //AMIS multiplex. TODO: 0x2F?
#define MAIN_TSR_INTSTART_ID 0x01 //start id

#if SBEMU_VMPU 

#define VMPU_ENABLED (MAIN_Options[OPT_VMPU_VOICES].value)

#if MAIN_VMPU_HDPMI_MEMFIX

#define MAIN_VMPU_MEMSIZE (7*1024*1024) //OK for a 4M SF and a 6M (Yamaha XG) SF with TSF_FLOAT_LUT

static void* VMPU_Mem; //pre-alloc mem. this works because free() does not return dpmi memory immediately to dpmi host.

#define MAIN_VMPU_ALLOCMEM() while(!VMPU_Mem) { \
    VMPU_Mem = malloc(MAIN_VMPU_MEMSIZE); \
    if(!VMPU_Mem) { MAIN_CPrintf(RED, "Failed to allocate memory.\n"); exit(-1); } \
}

#define MAIN_VMPU_FREEMEM() do { \
    if(VMPU_Mem) {free(VMPU_Mem); VMPU_Mem = NULL; } \
} while(0)
#endif //MAIN_VMPU_HDPMI_MEMFIX

#else //SBEMU_VMPU

#define VMPU_ENABLED FALSE

#endif

static mpxplay_audioout_info_s aui = {0};
static mpxplay_audioout_info_s fm_aui = {0};
static mpxplay_audioout_info_s mpu401_aui = {0};

#define MAIN_PCM_SAMPLESIZE 16384

static int16_t MAIN_OPLPCM[MAIN_PCM_SAMPLESIZE];
static int16_t MAIN_PCM[MAIN_PCM_SAMPLESIZE];
static int16_t MAIN_PCMResample[MAIN_PCM_SAMPLESIZE];
static int MAIN_LastSBRate = 0;
static int MAIN_LastPCMFormat;

/* Geode: keep OPL running after the last key-off so release tails finish
   instead of being cut to digital silence (chip time otherwise freezes). */
#define MAIN_OPL_TAIL_SECONDS 3
static int MAIN_OPLTail = 0; //samples left to generate after the last key-on

/* Geode: ISR cost telemetry in TSC cycles (read through the multiplex call).
   Selector 0Dh exposes the low 32 bits. Keep the full count for the mean. */
static uint32_t MAIN_IsrMax = 0;
static uint64_t MAIN_IsrSum = 0;     //cycles, 64 bit (32 bit wrapped after ~40 min)
static uint64_t MAIN_IsrCount = 0;
static inline uint32_t MAIN_TSC(void)
{
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return lo;
}

/* Geode: saturate instead of wrapping the int16 mix on overload. */
static inline int16_t MAIN_Sat16(int v)
{
    return (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
}

/* Geode: anti-image filter for digital PCM. SB DMA data (often 7-22 kHz) is
   linearly interpolated to the card rate, which leaves strong mirror images
   between fs/2 and the card Nyquist. A real SB16 filters its DAC output.
   Two cascaded Butterworth biquads (fc = 0.45 * source rate), integer
   state/coefficients only; coefficient table is built once outside the ISR. */
#define MAIN_LPF_STEP 250
#define MAIN_LPF_MAXRATE 24000
#define MAIN_LPF_ENTRIES (MAIN_LPF_MAXRATE/MAIN_LPF_STEP+1)
#define MAIN_LPF_Q 14
typedef struct { int32_t b0, b1, b2, a1, a2; } MAIN_Biquad;
typedef struct { int32_t x1, x2, y1, y2; } MAIN_BiquadState;
static MAIN_Biquad MAIN_LPFCoef[MAIN_LPF_ENTRIES][2];
static MAIN_BiquadState MAIN_LPFState[SBEMU_CHANNELS][2];
static int MAIN_LPFRate = 0; //source rate the state belongs to

static void MAIN_LPF_Build(int cardrate)
{
    static const double q[2] = {0.5411961, 1.3065630}; //4th-order Butterworth
    for(int e = 0; e < MAIN_LPF_ENTRIES; ++e)
    {
        double fc = 0.45 * (e ? e : 1) * MAIN_LPF_STEP;
        for(int k = 0; k < 2; ++k)
        {
            double w = 2.0 * M_PI * fc / cardrate;
            double alpha = sin(w) / (2.0 * q[k]);
            double cw = cos(w);
            double a0 = 1.0 + alpha;
            MAIN_LPFCoef[e][k].b0 = (int32_t)floor((1.0 - cw) / 2.0 / a0 * (1<<MAIN_LPF_Q) + 0.5);
            MAIN_LPFCoef[e][k].b1 = (int32_t)floor((1.0 - cw) / a0 * (1<<MAIN_LPF_Q) + 0.5);
            MAIN_LPFCoef[e][k].b2 = MAIN_LPFCoef[e][k].b0;
            MAIN_LPFCoef[e][k].a1 = (int32_t)floor(-2.0 * cw / a0 * (1<<MAIN_LPF_Q) + 0.5);
            MAIN_LPFCoef[e][k].a2 = (int32_t)floor((1.0 - alpha) / a0 * (1<<MAIN_LPF_Q) + 0.5);
        }
    }
}

static void MAIN_LPF_Process(int16_t* pcm, int frames, int srcrate)
{
    int e = (srcrate + MAIN_LPF_STEP/2) / MAIN_LPF_STEP;
    if(e >= MAIN_LPF_ENTRIES) return;
    if(srcrate != MAIN_LPFRate)
    {   //Geode: start in the steady state of the first frame (DC gain 1), not at 0: a block that does not start
        //at 0 made the filter ring - a click at the start of every effect
        for(int ch = 0; ch < SBEMU_CHANNELS; ++ch)
        {
            int v = frames > 0 ? pcm[ch] : 0;
            MAIN_BiquadState s = {v, v, v, v};
            MAIN_LPFState[ch][0] = MAIN_LPFState[ch][1] = s;
        }
        MAIN_LPFRate = srcrate;
    }
    for(int ch = 0; ch < SBEMU_CHANNELS; ++ch)
    {
        MAIN_BiquadState st0 = MAIN_LPFState[ch][0], st1 = MAIN_LPFState[ch][1];
        const MAIN_Biquad* c0 = &MAIN_LPFCoef[e][0];
        const MAIN_Biquad* c1 = &MAIN_LPFCoef[e][1];
        for(int i = 0; i < frames; ++i)
        {
            int16_t* p = pcm + i*SBEMU_CHANNELS + ch;
            long long acc = (long long)c0->b0*(*p) + (long long)c0->b1*st0.x1 + (long long)c0->b2*st0.x2
                          - (long long)c0->a1*st0.y1 - (long long)c0->a2*st0.y2;
            int y = (int)((acc + (1<<(MAIN_LPF_Q-1))) >> MAIN_LPF_Q);
            y = y > 32767 ? 32767 : (y < -32768 ? -32768 : y);
            st0.x2 = st0.x1; st0.x1 = *p; st0.y2 = st0.y1; st0.y1 = y;
            int x = y;
            acc = (long long)c1->b0*x + (long long)c1->b1*st1.x1 + (long long)c1->b2*st1.x2
                - (long long)c1->a1*st1.y1 - (long long)c1->a2*st1.y2;
            y = (int)((acc + (1<<(MAIN_LPF_Q-1))) >> MAIN_LPF_Q);
            y = y > 32767 ? 32767 : (y < -32768 ? -32768 : y);
            st1.x2 = st1.x1; st1.x1 = x; st1.y2 = st1.y1; st1.y1 = y;
            *p = (int16_t)y;
        }
        MAIN_LPFState[ch][0] = st0; MAIN_LPFState[ch][1] = st1;
    }
}
static int16_t MAIN_LastResample[SBEMU_CHANNELS];
/* Geode: a real Sound Blaster DAC keeps its last value when a DMA transfer ends, and its output is AC coupled.
   A game whose samples sit off the 80h centre gets no step between its sounds there.
   SBEMU output 0 then: a thump at every start and end. Keep the last digital frame (before the gains) while the
   DSP is stopped, and pass the whole digital stream - blocks and the held level - through a DC blocker of about
   2 Hz (the coupling capacitor), so the offset goes away slowly and never as a step. */
static int16_t MAIN_DacHold[2];
static int MAIN_DacHoldOn;
static int32_t MAIN_DCx1[2];
static int64_t MAIN_DCy1[2]; //Q16
static void MAIN_DCBlock(int16_t* pcm, int frames)
{   //y = x - x1 + R*y1, R = 1 - 17/65536: corner (17/65536)*48000/(2*pi) = 2.0 Hz
    for(int ch = 0; ch < 2; ++ch)
    {
        int32_t x1 = MAIN_DCx1[ch];
        int64_t y1 = MAIN_DCy1[ch];
        for(int i = 0; i < frames; ++i)
        {
            int32_t x = pcm[i*2+ch];
            y1 = ((int64_t)(x - x1) * 65536) + y1 - ((y1 * 17) >> 16);
            x1 = x;
            int32_t y = (int32_t)(y1 >> 16);
            pcm[i*2+ch] = (int16_t)(y > 32767 ? 32767 : (y < -32768 ? -32768 : y));
        }
        MAIN_DCx1[ch] = x1; MAIN_DCy1[ch] = y1;
    }
}

/* Geode: continuous-phase linear resampler for the digital (DMA) path.
   mixer_speed_lq restarted at phase 0 for every ~6 ms chunk and repeated the
   last sample, which put a 1/period (about 167 Hz) modulation on every PCM
   effect. This keeps the fractional position and the previous frame across
   calls, so the stream is interpolated as if it were one block. */
static int16_t MAIN_RSLast[SBEMU_CHANNELS];  //e[0]: last frame of the previous chunk
static int16_t MAIN_RSLast2[SBEMU_CHANNELS]; //e[-1]: the frame before it
/* /FILT=2: 8-tap Kaiser-windowed sinc (beta 6, cutoff = source Nyquist), 1024
   phases, Q14. Images of 44.1 kHz material fall from -32 dBc (linear) to
   -64 dBc at 6 kHz; costs 16 MAC per frame. The kernel for position i uses
   e[i-3..i+4], so output lags the source by 4 frames. History keeps 8 frames
   (e[-7..0]): a call may end with the next position still at frames-4 (step
   < 1), which is i = -4 in the next call and needs e[-7]. Table is built once
   at start (MAIN_Resample_Build). */
#define MAIN_RS_TAPS 8
#define MAIN_RS_PHASES 1024
#define MAIN_RS_HIST 8
static int16_t MAIN_RSTab[MAIN_RS_PHASES+1][MAIN_RS_TAPS];
static int16_t MAIN_RSHist[MAIN_RS_HIST][SBEMU_CHANNELS]; //[j] = e[-j]
static int16_t MAIN_RSWork[(MAIN_RS_HIST + 2048) * SBEMU_CHANNELS];
static int MAIN_RSHQ = 0; //1 = /FILT=2 (set per interrupt)
static double MAIN_BesselI0(double x)
{
    double sum = 1.0, term = 1.0;
    for(int k = 1; k < 40; ++k)
    {
        term *= (x / (2.0 * k)) * (x / (2.0 * k));
        sum += term;
    }
    return sum;
}
static void MAIN_Resample_Build(void)
{
    const double beta = 6.0;
    for(int p = 0; p <= MAIN_RS_PHASES; ++p)
    {
        double fr = (double)p / MAIN_RS_PHASES, h[MAIN_RS_TAPS], sum = 0.0;
        for(int k = 0; k < MAIN_RS_TAPS; ++k)
        {
            double x = (k - 3) - fr; //offset of e[i-3+k] from the output position
            double sinc = fabs(x) < 1e-9 ? 1.0 : sin(M_PI * x) / (M_PI * x);
            double r = x / (MAIN_RS_TAPS/2), w = 0.0;
            if(fabs(r) < 1.0)
                w = MAIN_BesselI0(beta * sqrt(1.0 - r*r)) / MAIN_BesselI0(beta);
            h[k] = sinc * w;
            sum += h[k];
        }
        for(int k = 0; k < MAIN_RS_TAPS; ++k)
            MAIN_RSTab[p][k] = (int16_t)floor(h[k] / sum * 16384.0 + 0.5);
    }
}
// Q32.32 keeps the truncated step error below 0.041 input frame per hour
// at 48 kHz output. The history can put the next position below zero.
static int64_t MAIN_RSPos;
static inline int64_t MAIN_ResampleStep(uint32_t src, uint32_t dst)
{
    return ((uint64_t)src << 32) / dst;
}
static int MAIN_RSValid = 0;
static void MAIN_ResampleReset(void)
{
    MAIN_RSValid = 0;
    MAIN_RSPos = 0;
    MAIN_RSLast[0] = MAIN_RSLast[1] = MAIN_RSLast2[0] = MAIN_RSLast2[1] = 0;
    memset(MAIN_RSHist, 0, sizeof(MAIN_RSHist));
}
//source frames needed to produce exactly 'want' output frames from here
static int MAIN_ResampleNeed(int want, uint32_t srcrate, uint32_t dstrate)
{
    if(want <= 0) return 0;
    const int64_t step = MAIN_ResampleStep(srcrate, dstrate);
    const int64_t p = MAIN_RSValid ? MAIN_RSPos : 0;
    int64_t n = ((p + (int64_t)(want-1)*step) >> 32) + 1 + (MAIN_RSHQ ? 3 : 0); //8-tap kernel: e[i+4] must be present
    return n < 0 ? 0 : (int)n;
}
//src: frames*channels samples (frames may be 0), dest capacity in int16 units,
//maxout frames wanted; returns output frames. /FILT=2 selects the 8-tap kernel.
static int MAIN_ResampleStream(int16_t* dest, int destcap, int maxout, const int16_t* src, int frames, int channels, uint32_t srcrate, uint32_t dstrate)
{
    const int64_t step = MAIN_ResampleStep(srcrate, dstrate);
    const int hq = MAIN_RSHQ && frames <= 2048;
    const int64_t lastpos = (int64_t)frames - (hq ? 3 : 0); //first position that cannot be produced yet
    int out = 0;
    if(!MAIN_RSValid)
    {
        if(frames <= 0) return 0;
        for(int c = 0; c < channels; ++c)
        {
            MAIN_RSLast[c] = MAIN_RSLast2[c] = src[c];
            for(int j = 0; j < MAIN_RS_HIST; ++j) MAIN_RSHist[j][c] = src[c];
        }
        MAIN_RSPos = 0;
        MAIN_RSValid = 1;
    }
    int64_t p = MAIN_RSPos;
    if(hq)
    {   //work[j] = e[j-7]: history then the new frames, so e[i] = work[(i+7)*channels]
        for(int j = 0; j < MAIN_RS_HIST; ++j)
            for(int c = 0; c < channels; ++c)
                MAIN_RSWork[j*channels + c] = MAIN_RSHist[MAIN_RS_HIST-1-j][c];
        memcpy(MAIN_RSWork + MAIN_RS_HIST*channels, src, frames*channels*sizeof(int16_t));
        //e[i-3+k] for output i (>= -4): index (i-3+k+7) = i+4+k >= 0
        while((p >> 32) < lastpos && (out+1)*channels <= destcap && out < maxout)
        {
            const int32_t i = p >> 32;
            const int16_t* tab = MAIN_RSTab[(((uint32_t)p >> 21) + 1) >> 1];
            const int16_t* w = MAIN_RSWork + (i+4)*channels;
            for(int c = 0; c < channels; ++c)
            {
                int acc = 8192;
                for(int k = 0; k < MAIN_RS_TAPS; ++k)
                    acc += tab[k] * w[k*channels + c];
                dest[out*channels + c] = MAIN_Sat16(acc >> 14);
            }
            ++out;
            p += step;
        }
    }
    else //e[-1]=last2, e[0]=last, e[j]=src[j-1]; output i needs e[i], e[i+1]
    while((p >> 32) < lastpos && (out+1)*channels <= destcap && out < maxout)
    {
        int32_t i = p >> 32;
        int m2 = (uint32_t)p >> 20, m1 = 4096 - m2;
        for(int c = 0; c < channels; ++c)
        {
            int a = i < 0 ? MAIN_RSLast2[c] : (i == 0 ? MAIN_RSLast[c] : src[(i-1)*channels + c]);
            int b = i < 0 ? MAIN_RSLast[c]  : src[i*channels + c];
            dest[out*channels + c] = (int16_t)((a*m1 + b*m2) >> 12);
        }
        ++out;
        p += step;
    }
    MAIN_RSPos = p - ((int64_t)frames << 32);
    if(frames > 0)
        for(int c = 0; c < channels; ++c)
        {
            //new history e[-j] = the j-th frame back from the end of (old history + src)
            for(int j = MAIN_RS_HIST-1; j >= 0; --j) //descending: reads the old, lower entries
            {
                int k = frames - 1 - j; //index into src
                MAIN_RSHist[j][c] = k >= 0 ? src[k*channels + c] : MAIN_RSHist[j-frames][c];
            }
            MAIN_RSLast2[c] = frames >= 2 ? src[(frames-2)*channels + c] : MAIN_RSLast[c];
            MAIN_RSLast[c] = src[(frames-1)*channels + c];
        }
    return out;
}

static DPMI_ISR_HANDLE MAIN_IntHandlePM;
static DPMI_ISR_HANDLE MAIN_IntHandleRM;
static DPMI_REG MAIN_RMIntREG;
static INTCONTEXT MAIN_IntContext;
static uint32_t MAIN_DMA_Addr = 0;
static uint32_t MAIN_DMA_Size = 0;
static uint32_t MAIN_DMA_MappedAddr = 0;
static uint8_t MAIN_QEMM_Present = 0;
static uint8_t MAIN_HDPMI_Present = 0;
static int MAIN_CPUMHz;
static uint8_t MAIN_InINT;
static volatile uint32_t MAIN_VirtualIRQCount;
#define MAIN_ININT_PM 0x01
#define MAIN_ININT_RM 0x02

SBEMU_EXTFUNS MAIN_SbemuExtFun;

#ifdef __DJGPP__
/* Keep detection code out of the latency-sensitive OPL and trap layout. */
__attribute__((section(".text.sb"), optimize("Os", "omit-frame-pointer"), noinline, used, externally_visible))
#endif
void MAIN_WaitForCardIRQ(unsigned ticks)
{
#ifdef AU_CARDS_LINK_GEODE
    struct mpxplay_audioout_info_s *card = MAIN_SbemuExtFun.playback;
    if(card && card->card_handler == &GEODE_sndcard_info && GEODE_wait_for_irq(card))
        return;
#endif
    pds_delay_10us(ticks); // original fallback for other cards
}


static void MAIN_Interrupt();
static void MAIN_InterruptPM();
static void MAIN_InterruptRM();

static DPMI_ISR_HANDLE MAIN_TSRIntHandle;
static DPMI_REG MAIN_TSRREG;
static uint32_t MAIN_TSR_INT_FNO = MAIN_TSR_INTSTART_ID;
static uint32_t MAIN_ISR_DOSID;
static const char MAIN_ISR_DOSID_String[] = "Crazii  SBEMU   Sound Blaster emulation on AC97"; //8:8:asciiz
static void MAIN_TSR_InstallationCheck();
static uint32_t MAIN_TSR_Interrupt(void);

#define HW_FM_HANDLER(n) do {\
  if (fm_aui.fm) {                                                      \
    if (out) {                                                          \
      if (fm_aui.card_handler->card_fm_write) {                         \
        fm_aui.card_handler->card_fm_write(&fm_aui, n, (uint8_t)(val & 0xff)); \
        return val;                                                     \
      }                                                                 \
    } else {                                                            \
      if (fm_aui.card_handler->card_fm_read)                            \
        return fm_aui.card_handler->card_fm_read(&fm_aui, n);           \
    }                                                                   \
  }                                                                     \
  return 0;                                                             \
  } while (0)

uint32_t MAIN_OPL3_388(uint32_t port, uint32_t val, uint32_t out)
{
  return out ? OPL3EMU_PrimaryWriteIndex(val) : OPL3EMU_PrimaryRead(val);
}
uint32_t MAIN_OPL3_389(uint32_t port, uint32_t val, uint32_t out)
{
  return out ? OPL3EMU_PrimaryWriteData(val) : OPL3EMU_PrimaryRead(val);
}
static uint32_t MAIN_OPL3_38A(uint32_t port, uint32_t val, uint32_t out)
{
  return out ? OPL3EMU_SecondaryWriteIndex(val) : OPL3EMU_SecondaryRead(val);
}
static uint32_t MAIN_OPL3_38B(uint32_t port, uint32_t val, uint32_t out)
{
  return out ? OPL3EMU_SecondaryWriteData(val) : OPL3EMU_SecondaryRead(val);
}

static uint32_t MAIN_HW_OPL3_388(uint32_t port, uint32_t val, uint32_t out)
{
  HW_FM_HANDLER(0);
}
static uint32_t MAIN_HW_OPL3_389(uint32_t port, uint32_t val, uint32_t out)
{
  HW_FM_HANDLER(1);
}
static uint32_t MAIN_HW_OPL3_38A(uint32_t port, uint32_t val, uint32_t out)
{
  HW_FM_HANDLER(2);
}
static uint32_t MAIN_HW_OPL3_38B(uint32_t port, uint32_t val, uint32_t out)
{
  HW_FM_HANDLER(3);
}

static uint32_t MAIN_DMA(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? (VDMA_Write(port, val), val) : (val &=~0xFF, val |= VDMA_Read(port));
}

static uint32_t MAIN_IRQ(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? (VIRQ_Write(port, val), val) : (val &=~0xFF, val |= VIRQ_Read(port));
}

static uint32_t MAIN_SB_MixerAddr(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? (SBEMU_Mixer_WriteAddr(port, val), val) : val;
}
static uint32_t MAIN_SB_MixerData(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? (SBEMU_Mixer_Write(port, val), val) : (val &=~0xFF, val |= SBEMU_Mixer_Read(port));
}
static uint32_t MAIN_SB_DSP_Reset(uint32_t port, uint32_t val, uint32_t out)
{
    if(out)
    {
        SBEMU_DSP_Reset(port, val);
        // A guest may reset and restart inside one IRQ. Finish the old
        // segment at its own rate, then force fresh history even at equal format.
        if((uint8_t)val == 1) MAIN_LastPCMFormat = -1;
    }
    return val;
}
static uint32_t MAIN_SB_DSP_Read(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? val : (val &=~0xFF, val |= SBEMU_DSP_Read(port));
}
static uint32_t MAIN_SB_DSP_Write(uint32_t port, uint32_t val, uint32_t out)
{
    if(!out) return SBEMU_DSP_WriteStatus(port);
    if(SBEMU_DSP_Write(port, val)) MAIN_LastPCMFormat = -1;
    return val;
}
static uint32_t MAIN_SB_DSP_ReadStatus(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? val : (val &=~0xFF, val |= SBEMU_DSP_ReadStatus(port));
}
static uint32_t MAIN_SB_DSP_ReadINT16BitACK(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? val : (val &=~0xFF, val |= SBEMU_DSP_INT16ACK(port));
}

int mpu_state = 0;
#define MPU_DEBUG 1
#if MPU_DEBUG
static int mpu_debug = 0;
static int mpu_dbg_ctr = 0;
#endif

static uint32_t MAIN_MPU_330(uint32_t port, uint32_t val, uint32_t out)
{
#if MPU_DEBUG
  if (mpu_debug) {
    if (out) {
      if (mpu_debug >= 2) {
        mpu_dbg_ctr++;
        char c = ' ';
        if (mpu_dbg_ctr == 26) {
          c = '\n';
          mpu_dbg_ctr = 0;
        }
        DBG_Logi("%02x%c", val, c);
      }
    } else {
      DBG_Logi("r%x\n", mpu_state);
    }
  }
#endif
  if (out) {
    if (mpu401_aui.mpu401 && mpu401_aui.card_handler->card_mpu401_write)
      mpu401_aui.card_handler->card_mpu401_write(&mpu401_aui, 0, (uint8_t)(val & 0xff));
    ser_putbyte((int)(val & 0xff));
    if(!MAIN_InINT) ser_assist(MAIN_CPUMHz);
    return val; // OUT must preserve AL for the next guest instruction.
  } else {
    // A final ACK read can be the last MPU access after Note Off.
    (void)ser_busy(); // bounded TX service without waiting for THRE
    uint8_t val, hwval, hwval_valid = 0;
    if (mpu401_aui.mpu401 && mpu401_aui.card_handler->card_mpu401_read) {
      hwval = mpu401_aui.card_handler->card_mpu401_read(&mpu401_aui, 0);
      if (!mpu401_aui.mpu401_softread)
        hwval_valid = 1;
    }
    if (mpu_state == 1) {
      mpu_state = 0;
      val = 0xfe;
    } else if (mpu_state == 2) {
      mpu_state = 4;
      val = 0xfe;
    } else {
      val = 0;
    }
    if (hwval_valid)
      return hwval;
    else
      return val;
  }
}
static uint32_t MAIN_MPU_331(uint32_t port, uint32_t val, uint32_t out)
{
#if MPU_DEBUG
  if (mpu_debug) {
    if (out) {
      DBG_Logi("s%x\n", val);
    } else {
      if (mpu_dbg_ctr < 10 && mpu_state <= 2) {
        DBG_Logi("sr%x\n", mpu_state);
        mpu_dbg_ctr++;
      }
    }
  }
#endif
  if (out) {
    // Reset / enter UART must not abandon a pending external byte.
    (void)ser_busy();
    if (mpu401_aui.mpu401 && mpu401_aui.card_handler->card_mpu401_write)
      mpu401_aui.card_handler->card_mpu401_write(&mpu401_aui, 1, (uint8_t)(val & 0xff));
    if (val == 0xff) { // Reset
#if MPU_DEBUG
      mpu_dbg_ctr = 0;
#endif
      mpu_state = 1;
    } else if (val == 0x3f) { // UART mode
#if MPU_DEBUG
      mpu_dbg_ctr = 0;
#endif
      mpu_state = 2;
    }
    return val; // OUT must preserve AL for the next guest instruction.
  }
  const uint8_t tx_busy = ser_busy() ? 0x40 : 0;
  if (mpu401_aui.mpu401 && mpu401_aui.card_handler->card_mpu401_read) {
    uint8_t hwval = mpu401_aui.card_handler->card_mpu401_read(&mpu401_aui, 1);
    if (!mpu401_aui.mpu401_softread)
      return hwval | tx_busy;
  }
  return ((mpu_state & 3) == 0 ? 0x80 : 0) | tx_busy;
}

static QEMM_IODT MAIN_MPUIODT[2] =
{
    0x330, &MAIN_MPU_330,
    0x331, &MAIN_MPU_331
};

static QEMM_IODT MAIN_OPL3IODT[4] =
{
    0x388, &MAIN_OPL3_388,
    0x389, &MAIN_OPL3_389,
    0x38A, &MAIN_OPL3_38A,
    0x38B, &MAIN_OPL3_38B
};

static QEMM_IODT MAIN_HW_OPL3IODT[4] =
{
    0x388, &MAIN_HW_OPL3_388,
    0x389, &MAIN_HW_OPL3_389,
    0x38A, &MAIN_HW_OPL3_38A,
    0x38B, &MAIN_HW_OPL3_38B
};

static QEMM_IODT MAIN_VDMA_IODT[40] =
{
    0x00, &MAIN_DMA,
    0x01, &MAIN_DMA,
    0x02, &MAIN_DMA,
    0x03, &MAIN_DMA,
    0x04, &MAIN_DMA,
    0x05, &MAIN_DMA,
    0x06, &MAIN_DMA,
    0x07, &MAIN_DMA,
    0x08, &MAIN_DMA,
    0x09, &MAIN_DMA,
    0x0A, &MAIN_DMA,
    0x0B, &MAIN_DMA,
    0x0C, &MAIN_DMA,
    0x0D, &MAIN_DMA,
    0x0E, &MAIN_DMA,
    0x0F, &MAIN_DMA,
    0x81, &MAIN_DMA,
    0x82, &MAIN_DMA,
    0x83, &MAIN_DMA,
    0x87, &MAIN_DMA,

    0xC0, &MAIN_DMA,
    0xC2, &MAIN_DMA,
    0xC4, &MAIN_DMA,
    0xC6, &MAIN_DMA,
    0xC8, &MAIN_DMA,
    0xCA, &MAIN_DMA,
    0xCC, &MAIN_DMA,
    0xCE, &MAIN_DMA,
    0xD0, &MAIN_DMA,
    0xD2, &MAIN_DMA,
    0xD4, &MAIN_DMA,
    0xD6, &MAIN_DMA,
    0xD8, &MAIN_DMA,
    0xDA, &MAIN_DMA,
    0xDC, &MAIN_DMA,
    0xDE, &MAIN_DMA,
    0x89, &MAIN_DMA,
    0x8A, &MAIN_DMA,
    0x8B, &MAIN_DMA,
    0x8F, &MAIN_DMA,
};

static QEMM_IODT MAIN_VIRQ_IODT[4] =
{
    0x20, &MAIN_IRQ,
    0x21, &MAIN_IRQ,
    0xA0, &MAIN_IRQ,
    0xA1, &MAIN_IRQ,
};

// Keep all six FM aliases first so the remaining entries work without OPL.
enum { MAIN_SB_FM_PORTS = 6 };
static const QEMM_IODT MAIN_SB_IODT[] =
{
    0x00, &MAIN_OPL3_388,
    0x01, &MAIN_OPL3_389,
    0x02, &MAIN_OPL3_38A,
    0x03, &MAIN_OPL3_38B,
    0x08, &MAIN_OPL3_388,
    0x09, &MAIN_OPL3_389,
    0x04, &MAIN_SB_MixerAddr,
    0x05, &MAIN_SB_MixerData,
    0x06, &MAIN_SB_DSP_Reset,
    0x0A, &MAIN_SB_DSP_Read,
    0x0C, &MAIN_SB_DSP_Write,
    0x0E, &MAIN_SB_DSP_ReadStatus,
    0x0F, &MAIN_SB_DSP_ReadINT16BitACK,
};

QEMM_IOPT OPL3IOPT;
QEMM_IOPT OPL3IOPT_PM;
QEMM_IOPT MPUIOPT;
QEMM_IOPT MPUIOPT_PM;
QEMM_IOPT MAIN_VDMA_IOPT;
QEMM_IOPT MAIN_VIRQ_IOPT;
QEMM_IOPT MAIN_SB_IOPT;
QEMM_IOPT MAIN_VDMA_IOPT_PM1;
QEMM_IOPT MAIN_VDMA_IOPT_PM2;
QEMM_IOPT MAIN_VDMA_IOPT_PM3;
QEMM_IOPT MAIN_VHDMA_IOPT_PM1;
QEMM_IOPT MAIN_VHDMA_IOPT_PM2;
QEMM_IOPT MAIN_VHDMA_IOPT_PM3;
QEMM_IOPT MAIN_VIRQ_IOPT_PM1;
QEMM_IOPT MAIN_VIRQ_IOPT_PM2;
QEMM_IOPT MAIN_SB_IOPT_PM;
static QEMM_IOPT MAIN_SB_DSP_IOPT_PM;

// PC Speaker emulation IO trap handles.
// Note: QEMM accepts the whole 3-port table in a single call, but HDPMI requires
// contiguous ranges, so 0x42-0x43 and 0x61 need separate HDPMI trap handles.
#if SBEMU_PCSPEAKER
static QEMM_IODT MAIN_PCSPEAKER_IODT[3];
static QEMM_IOPT MAIN_PCSPEAKER_IOPT;
static QEMM_IOPT MAIN_PCSPEAKER_IOPT_PM;
static QEMM_IOPT MAIN_PCSPEAKER_IOPT_61;
#endif

#define MAIN_SETCMD_INTRL 0x80000000L //hack: internal. used by TSR communication
#define MAIN_SETCMD_CHGD 0x40000000L //value changed (extra states)
#define OPT_CHANGED(i) (MAIN_Options[i].setcmd&MAIN_SETCMD_CHGD)

#define MAIN_SETCMD_SET 0x01 //set in command line
#define MAIN_SETCMD_HIDDEN 0x02 //hidden flag on report
#define MAIN_SETCMD_BASE10 0x04 //use decimal value (default hex)
#define MAIN_SETCMD_STR 0x08 //string
#define MAIN_SETCMD_STRCS 0x10 //case sensitive
#define MAIN_SETCMD_CACHED 0x20 //resident has the currently selected SoundFont

struct MAIN_OPT
{
    const char* option;
    const char* desc;
    int value;
    int setcmd; //set by command line
}MAIN_Options[] =
{
    "/?", "Show this help screen", FALSE, 0,
    "/DBG", "Debug output (0=console, 1-4=COM, or 8-aligned base 100h-FFF8h)", 0, 0,

    "/A", "IO address (220 or 240) [*]", 0x220, 0,
    "/I", "IRQ number (5 or 7 or 9) [*]", 5, 0,
    "/D", "8-bit DMA channel (0, 1 or 3) [*]", 1, 0,
    "/T", "SB Type (1, 2 or 3=SB; 4 or 5=SBPro; 6=SB16) [*]", 5, 0,
    "/H", "16-bit (\"high\") DMA channel (5, 6 or 7) [*]", 5, 0,

    "/OPL", "Enable OPL3 emulation", TRUE, 0,
    "/PM", "Enable protected mode support (requires HDPMI32I)", TRUE, 0,
    "/RM", "Enable real mode support (requires QEMM or JEMM+QPIEMU)", TRUE, 0,

    "/O", "Output (0 or 1). Geode accepts both without switching outputs", 1, 0,
    "/VOL", "Set master volume (0-" STR(SBEMU_VOLUME_MAX) ", default 100; 85 suits headphones)", 100, MAIN_SETCMD_BASE10,
    "/SFXVOL", "PCM effect level (0-100, default 100; FM unchanged)", 100, MAIN_SETCMD_BASE10,
    "/FILT", "Digital PCM quality (0=linear, 1=+low-pass <=24k, 2=+8-tap sinc interpolation)", 2, MAIN_SETCMD_BASE10,
    "/SWAP", "Swap left/right (0=off, 1=digital PCM only, as SB Pro; 2=whole output)", 0, MAIN_SETCMD_BASE10,
    "/FMQ", "FM synthesis rate (0=auto: half rate below 450 MHz, 1=half rate, 2=full rate)", 0, MAIN_SETCMD_BASE10,
    "/VIRQ", "Sound IRQ for a program in protected mode (1=through the real-mode vector: also real-mode TSR drivers such as Miles under DOS/4G; 0=protected-mode vector only, as upstream)", 1, MAIN_SETCMD_BASE10,
    "/MSHARE", "MIDI synthesis share of the audio period in 16ths (4-14, default 10; lower: shorter interrupts, more notes cut)", 10, MAIN_SETCMD_BASE10,
    "/NOVCPI", "Turn VCPI off in JEMM after loading (1): DOS extenders that pick VCPI before DPMI (DOS/32A, PMODE/W) then run under HDPMI and get sound; 0=VCPI on (default: left as is)", 0, MAIN_SETCMD_BASE10,

    "/K", "Requested rate (4000-192000 Hz). Geode always outputs 48000 Hz", 22050, MAIN_SETCMD_BASE10,
    "/FIXTC", "Fix time constant to match 11/22/44 kHz sample rate", TRUE, 0,
    "/SCL", "List the Geode controller before installation", 0, MAIN_SETCMD_HIDDEN,
    "/SCFM", "Reserved (0 only, use software OPL)", 0, MAIN_SETCMD_HIDDEN|MAIN_SETCMD_BASE10,
    "/SCMPU", "Reserved (0 only, use /MCOM or /VMPU)", 0, MAIN_SETCMD_HIDDEN|MAIN_SETCMD_BASE10,
    "/SC", "Geode selection (0=auto, 1=first)", 0, MAIN_SETCMD_HIDDEN|MAIN_SETCMD_BASE10,
    "/R", "Reset sound card driver", 0, MAIN_SETCMD_HIDDEN,
    "/P", "MPU-401 IO base (0=off, 1-FFFEh) [*]", 0x330, 0,
    "/MCOM", "MIDI output (0=off, 1-4=COM, 9=MPU interface without serial output, or 8-aligned base 100h-FFF8h)", 9, 0,
    "/COML", "List installed COM ports", 0, MAIN_SETCMD_HIDDEN,
#if MPU_DEBUG
    "/MDBG", "Enable MPU-401 debugging (0 to disable, 1 or 2 to enable)", 0, 0,
#endif
#if SBEMU_VMPU
    "/VMPU", "Virtual MPU voices (32-" STR(VMPU_POOL_SIZE) ", bare or 1=" STR(VMPU_DEFAULT_VOICES) ", 0=disabled)", 0, MAIN_SETCMD_BASE10 | (MAIN_VMPU_HDPMI_MEMFIX ? 0 : MAIN_SETCMD_HIDDEN),
    "/VMSF", "VMPU Soundfont2 file", (uintptr_t)VMPU_DEF_SF2, MAIN_SETCMD_STR | (MAIN_VMPU_HDPMI_MEMFIX ? 0 : MAIN_SETCMD_HIDDEN), //NOTE: string ptr to int conversion always safe for 32bit code
    "/VMSFBF", "", 0, MAIN_SETCMD_INTRL|MAIN_SETCMD_HIDDEN,
#endif
#ifdef __DJ2__
    "/XMSLOW", "Install legacy XMS DMA limit until reboot (0=off, 1=on)", 0, MAIN_SETCMD_BASE10,
#endif
    NULL, NULL, 0,
};
enum EOption
{
    OPT_Help,
    OPT_DEBUG_OUTPUT,

    OPT_ADDR,
    OPT_IRQ,
    OPT_DMA,
    OPT_TYPE,
    OPT_HDMA,
    OPT_OPL,
    OPT_PM,
    OPT_RM,
    OPT_OUTPUT,
    OPT_VOL,
    OPT_SFXVOL,
    OPT_FILT,
    OPT_SWAP,
    OPT_OPLQ,
    OPT_VIRQ,
    OPT_MSHARE,
    OPT_NOVCPI,
    OPT_RATE,
    OPT_FIX_TC,
    OPT_SCLIST,
    OPT_SCFM,
    OPT_SCMPU,
    OPT_SC,
    OPT_RESET,
    OPT_MPUADDR,
    OPT_MPUCOMPORT,
    OPT_COMPORTLIST,
#if MPU_DEBUG
    OPT_MDBG,
#endif
#if SBEMU_VMPU
    OPT_VMPU_VOICES,
    OPT_VMPU_SF,
    OPT_VMPU_SFBUF,
#endif
#ifdef __DJ2__
    OPT_XMSLOW,
#endif
    OPT_COUNT,
};

//T1~T6 maps
static const char* MAIN_SBTypeString[] =
{
    "0",
    "1.0/1.5",
    "Pro (old)",
    "2.0",
    "Pro",
    "Pro",
    "16",
};
static int MAIN_SB_DSPVersion[] =
{
    0,
    0x0100,
    0x0300,
    0x0202,
    0x0302,
    0x0302,
    0x0405, //Geode: as DOSBox; real SB16 cards report 4.04-4.13, never 4.00
};

/* Geode: FM synthesis at the card rate (48 kHz) is the largest part of the audio
   interrupt. Below about 450 MHz it is rendered at half rate and interpolated
   (/FMQ=0 decides from the measured CPU clock, 1 and 2 force it). */
#ifndef MAIN_BIOS_TICKS
#define MAIN_BIOS_TICKS() _farpeekl(_dos_ds, 0x46c)
#endif
static int MAIN_CalibrateCPU(void)
{
    /* A delay function promises a minimum delay, not an exact time interval.
     * Measure four BIOS/PIT ticks instead. Reject a stalled/jumped clock;
     * retry across midnight rather than treating the BDA reset as a wrap. */
    for(unsigned attempt = 0; attempt < 3; ++attempt)
    {
        uint32_t first = MAIN_BIOS_TICKS(), start, end;
        unsigned guard = 100000000;
        while(MAIN_BIOS_TICKS() == first && --guard) {}
        if(!guard) return 0;
        start = MAIN_BIOS_TICKS();
        const uint32_t t0 = MAIN_TSC();
        guard = 100000000;
        do { end = MAIN_BIOS_TICKS(); }
        while(end >= start && end - start < 4 && --guard);
        const uint32_t cycles = MAIN_TSC() - t0;
        if(!guard) return 0;
        if(end < start || end - start != 4) continue;
        const uint64_t divisor = 4ULL * 65536 * 1000000;
        return (int)(((uint64_t)cycles * 1193182 + divisor / 2) / divisor);
    }
    return 0;
}
static unsigned MAIN_FMHoldoff;
static BOOL MAIN_InitOPL(int samplerate, int quality)
{
    // Calibration belongs to foreground installation. Never wait for IRQ0 here.
    const int half = quality == 1 || (quality == 0 && MAIN_CPUMHz < 450);
    if(MAIN_CPUMHz <= 0 || !OPL3EMU_Init(samplerate, half, MAIN_CPUMHz))
        return FALSE;
    MAIN_OPLTail = 0;
    MAIN_FMHoldoff = 0;
    QEMM_ResetOPL(fm_aui.fm != 0);
    return TRUE;
}

static void MAIN_InvokeIRQ(uint8_t irq) //generate virtual IRQ
{
    if(!VIRQ_IsSupported(irq)) return;
    MAIN_VirtualIRQCount++;
    #if MAIN_TRAP_RMPIC_ONDEMAND
    if(MAIN_Options[OPT_RM].value) QEMM_Install_IOPortTrap(MAIN_VIRQ_IODT, countof(MAIN_VIRQ_IODT), &MAIN_VIRQ_IOPT);
    #endif
    #if MAIN_TRAP_PMPIC_ONDEMAND
    if(MAIN_Options[OPT_PM].value)
    {
        HDPMIPT_Install_IOPortTrap(0x20, 0x21, MAIN_VIRQ_IODT, 2, &MAIN_VIRQ_IOPT_PM1);
        HDPMIPT_Install_IOPortTrap(0xA0, 0xA1, MAIN_VIRQ_IODT+2, 2, &MAIN_VIRQ_IOPT_PM2);
    }
    #endif

    HDPMIPT_DisableIRQRouting(irq); //disable routing
    IRQGUARD_Enable();
    VIRQ_Invoke(irq, &MAIN_IntContext.regs, MAIN_IntContext.EFLAGS&CPU_VMFLAG);
    IRQGUARD_Disable();
    HDPMIPT_EnableIRQRouting(irq); //restore routing

    #if MAIN_TRAP_RMPIC_ONDEMAND
    if(MAIN_Options[OPT_RM].value) QEMM_Uninstall_IOPortTrap(&MAIN_VIRQ_IOPT);
    #endif
    #if MAIN_TRAP_PMPIC_ONDEMAND
    if(MAIN_Options[OPT_PM].value)
    {
        HDPMIPT_Uninstall_IOPortTrap(&MAIN_VIRQ_IOPT_PM1);
        HDPMIPT_Uninstall_IOPortTrap(&MAIN_VIRQ_IOPT_PM2);
    }
    #endif
}

static void MAIN_FormatBlaster(char *buf, const struct MAIN_OPT* opt)
{
    if(opt[OPT_TYPE].value != 6) //T5 not working for some games, should use T4 for SBPro (t=4/5)
        sprintf(buf, "A%x I%x D%x P%x T%x", opt[OPT_ADDR].value, opt[OPT_IRQ].value, opt[OPT_DMA].value, opt[OPT_MPUADDR].value, opt[OPT_TYPE].value == 5 ? 4 : opt[OPT_TYPE].value);
    else
        sprintf(buf, "A%x I%x D%x T%x H%x P%x", opt[OPT_ADDR].value, opt[OPT_IRQ].value, opt[OPT_DMA].value, opt[OPT_TYPE].value, opt[OPT_HDMA].value, opt[OPT_MPUADDR].value);
}

static BOOL MAIN_BlasterRequested(void)
{
    const int fields[] = {OPT_ADDR, OPT_IRQ, OPT_DMA, OPT_TYPE, OPT_HDMA, OPT_MPUADDR};
    for(int i = 0; i < countof(fields); ++i)
        if(MAIN_Options[fields[i]].setcmd & MAIN_SETCMD_SET) return TRUE;
    return FALSE;
}

// CLI options may still be partial. AMIS 02h must supply the final DMA pair.
// Only inspect values here, never pointers or flags supplied by a client.
static enum EOption MAIN_InvalidOption(const struct MAIN_OPT* opt, BOOL resident)
{
    int dma = opt[OPT_DMA].value, hdma = opt[OPT_HDMA].value;
    if(opt[OPT_ADDR].value != 0x220 && opt[OPT_ADDR].value != 0x240) return OPT_ADDR;
    if(!VIRQ_IsSupported(opt[OPT_IRQ].value)) return OPT_IRQ;
    if(dma != 0 && dma != 1 && dma != 3) return OPT_DMA;
    if((unsigned)hdma > 7 || (resident && hdma < 5 && hdma != dma)) return OPT_HDMA;
    if(opt[OPT_TYPE].value < 1 || opt[OPT_TYPE].value > 6) return OPT_TYPE;
    // Preserve the option layout for the existing AMIS clients.
    if((unsigned)opt[OPT_SC].value > 1) return OPT_SC;
    if(opt[OPT_SCFM].value) return OPT_SCFM;
    if(opt[OPT_SCMPU].value) return OPT_SCMPU;
    if((unsigned)opt[OPT_SCLIST].value > 1) return OPT_SCLIST;
    if((unsigned)opt[OPT_RESET].value > 1) return OPT_RESET;
    if((unsigned)opt[OPT_OUTPUT].value > 1) return OPT_OUTPUT;
    if((unsigned)opt[OPT_VOL].value > SBEMU_VOLUME_MAX) return OPT_VOL;
    if((unsigned)opt[OPT_SFXVOL].value > 100) return OPT_SFXVOL;
    if((unsigned)opt[OPT_FILT].value > 2) return OPT_FILT;
    if((unsigned)opt[OPT_OPLQ].value > 2) return OPT_OPLQ;
    if((unsigned)opt[OPT_SWAP].value > 2) return OPT_SWAP;
    if((unsigned)opt[OPT_VIRQ].value > 1) return OPT_VIRQ;
    if((unsigned)opt[OPT_NOVCPI].value > 1) return OPT_NOVCPI;
#ifdef __DJ2__
    if((unsigned)opt[OPT_XMSLOW].value > 1) return OPT_XMSLOW;
#endif
    if(opt[OPT_RATE].value < 4000 || opt[OPT_RATE].value > 192000) return OPT_RATE;
    if(opt[OPT_MSHARE].value < 4 || opt[OPT_MSHARE].value > 14) return OPT_MSHARE;
    // P=0 disables MPU. Both P and P+1 must fit before creating either trap.
    if((unsigned)opt[OPT_MPUADDR].value > 0xfffe) return OPT_MPUADDR;
    if(!ser_valid_device(SBEMU_SERIAL_TYPE_MIDI, opt[OPT_MPUCOMPORT].value)) return OPT_MPUCOMPORT;
    if(!ser_valid_device(SBEMU_SERIAL_TYPE_DBG, opt[OPT_DEBUG_OUTPUT].value)) return OPT_DEBUG_OUTPUT;
#if MPU_DEBUG
    if((unsigned)opt[OPT_MDBG].value > 2) return OPT_MDBG;
#endif
#if SBEMU_VMPU
    int voices = opt[OPT_VMPU_VOICES].value;
    if(voices && !VMPU_VALID_LIMIT(voices)) return OPT_VMPU_VOICES;
#endif
    return OPT_COUNT;
}

#if SBEMU_VMPU
static BOOL MAIN_MidiConflict(const struct MAIN_OPT* opt)
{
    int com = opt[OPT_MPUCOMPORT].value;
    return opt[OPT_VMPU_VOICES].value && com && com != 9;
}
#endif

static void MAIN_NormalizeHDMA(struct MAIN_OPT* opt)
{
    // Resolve shared low DMA against the merged settings, including the TSR's D.
    if(opt[OPT_HDMA].value < 5 && opt[OPT_HDMA].value != opt[OPT_DMA].value)
    {
        printf("Warning: sharing DMA channel %d for 8-bit and 16-bit transfers.\n", opt[OPT_DMA].value);
        opt[OPT_HDMA].value = opt[OPT_DMA].value;
    }
}

static void MAIN_CPrintf(int color, const char* fmt, ...)
{
    char buf[2048]; //limit for cprintf (DJGPP): 2048
    va_list aptr;
    va_start(aptr, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, aptr);
    va_end(aptr);
    int crlf = strcmp(buf+n-2,"\r\n") == 0 || strcmp(buf+n-2,"\n\r") == 0;
    int lf = !crlf && buf[n-1] == '\n';
    buf[n-2] = crlf ? '\0' : buf[n-2];
    buf[n-1] = lf ? '\0' : buf[n-1];
    textcolor(color);
    cputs(buf); //more safe with a fmt string, incase buf contains any fmt.
    textcolor(LIGHTGRAY);
    if(crlf || lf) cputs("\r\n");
}

//Geode: ISA DMA reaches only the first 16 MB (24-bit address: page register + 16-bit address). Drivers such as
//Miles AIL play straight from a locked XMS block; when the memory this TSR and HDPMI32i take during the install
//lies below 16 MB, those blocks land above it and the DMA page register gets only bits 16-23.
//The resulting address no longer points to the original samples. Hold the free XMS below 16 MB in one block while installing, so
//our own allocations go above it, and give it back before going resident.
static uint32_t MAIN_XMSEntry;
static uint16_t MAIN_XMSHoldHandle;
static uint32_t MAIN_XMSHoldKB;
static BOOL MAIN_XMSCall(DPMI_REG* r)
{
    r->w.cs = (uint16_t)(MAIN_XMSEntry>>16); r->w.ip = (uint16_t)MAIN_XMSEntry; r->w.ss = r->w.sp = 0;
    return DPMI_CallRealModeRETF(r) == 0 && r->w.ax == 1;
}
static void MAIN_XMSHold(void)
{
    DPMI_REG r = {0};
    r.w.ax = 0x4300;
    DPMI_CallRealModeINT(0x2F, &r);
    if(r.h.al != 0x80)
        return;
    memset(&r, 0, sizeof(r)); r.w.ax = 0x4310;
    DPMI_CallRealModeINT(0x2F, &r);
    MAIN_XMSEntry = ((uint32_t)r.w.es<<16) | r.w.bx;
    memset(&r, 0, sizeof(r)); r.h.ah = 0x09; r.w.dx = 1; //probe: where does the lowest free XMS start?
    if(!MAIN_XMSCall(&r))
        return;
    uint16_t probe = r.w.dx;
    memset(&r, 0, sizeof(r)); r.h.ah = 0x0C; r.w.dx = probe;
    uint32_t addr = MAIN_XMSCall(&r) ? ((uint32_t)r.w.dx<<16) | r.w.bx : 0xFFFFFFFFUL;
    memset(&r, 0, sizeof(r)); r.h.ah = 0x0D; r.w.dx = probe; MAIN_XMSCall(&r);
    memset(&r, 0, sizeof(r)); r.h.ah = 0x0A; r.w.dx = probe; MAIN_XMSCall(&r);
    if(addr < 0x100000 || addr > 16UL*1024*1024 - 1024)
        return;
    uint32_t kb = (16UL*1024*1024 - addr) / 1024;
    memset(&r, 0, sizeof(r)); r.h.ah = 0x88; //XMS 3.0: EDX = total free KB
    if(!MAIN_XMSCall(&r) && r.h.bl != 0)
        return;
    if(r.d.edx < kb + 32*1024) //small machine: the TSR needs that memory itself
        return;
    memset(&r, 0, sizeof(r)); r.h.ah = 0x89; r.d.edx = kb; //XMS 3.0: size in EDX
    if(!MAIN_XMSCall(&r))
    {
        memset(&r, 0, sizeof(r)); r.h.ah = 0x09; r.w.dx = kb > 0xFFFF ? 0xFFFF : (uint16_t)kb;
        if(!MAIN_XMSCall(&r))
            return;
    }
    MAIN_XMSHoldHandle = r.w.dx;
    MAIN_XMSHoldKB = kb;
}
static void MAIN_XMSRelease(void)
{
    if(!MAIN_XMSHoldHandle)
        return;
    DPMI_REG r = {0};
    r.h.ah = 0x0A; r.w.dx = MAIN_XMSHoldHandle;
    // Keep ownership on failure so a later cleanup can retry.
    if(MAIN_XMSCall(&r))
        MAIN_XMSHoldHandle = 0;
}

#ifdef __DJ2__
extern const unsigned char MAIN_XMSLowCode[], MAIN_XMSLowCodeEnd[];
static uint16_t MAIN_XMSLowSegment;
enum { XMSLOW_PREVIOUS = 4, XMSLOW_MANAGER = 8, XMSLOW_PASSIVE = 12, XMSLOW_ISSUED = 13 };

static void MAIN_XMSLowRollback(void)
{
    uint16_t segment = MAIN_XMSLowSegment;
    if(!segment)
        return;
    uint32_t linear = DPMI_SEGOFF2L(segment, 0);
    uint32_t ivt = 0x2f * 4;
    CLIS();
    DPMI_StoreB(linear + XMSLOW_PASSIVE, 1);
    BOOL head = DPMI_LoadD(ivt) == (uint32_t)segment << 16;
    if(head)
        DPMI_StoreD(ivt, DPMI_LoadD(linear + XMSLOW_PREVIOUS));
    BOOL keep = !head || DPMI_LoadB(linear + XMSLOW_ISSUED);
    if(keep)
    {
        // A later interrupt hook or cached far pointer can still enter this
        // standalone DOS block. Give its MCB self-ownership across PSP exit.
        DPMI_StoreW(linear - 16 + 1, segment);
    }
    STIL();
    if(!keep)
    {
        DPMI_REG r = {0};
        r.w.ax = 0x4900;
        r.w.es = segment;
        DPMI_CallRealModeINT(0x21, &r);
    }
    MAIN_XMSLowSegment = 0;
}

static BOOL MAIN_XMSLowInstall(void)
{
    DPMI_REG r = {0};
    r.w.ax = 0x4300;
    if(DPMI_CallRealModeINT(0x2f, &r) || r.h.al != 0x80)
        return FALSE;
    r.w.ax = 0x4310;
    if(DPMI_CallRealModeINT(0x2f, &r) || (!r.w.es && !r.w.bx))
        return FALSE;
    uint32_t manager = ((uint32_t)r.w.es << 16) | r.w.bx;
    if(atexit(MAIN_XMSLowRollback))
        return FALSE;
    // A real DOS allocation lets rollback retain a passive stub independently
    // of DPMI client teardown if another TSR has acquired a reference.
    unsigned bytes = (uintptr_t)MAIN_XMSLowCodeEnd - (uintptr_t)MAIN_XMSLowCode;
    r.w.ax = 0x4800;
    r.w.bx = (bytes + 15) >> 4;
    if(DPMI_CallRealModeINT(0x21, &r) || (r.w.flags & CPU_CFLAG))
        return FALSE;
    uint16_t segment = r.w.ax;
    uint32_t linear = DPMI_SEGOFF2L(segment, 0);
    DPMI_LMemcpy(linear, DPMI_PTR2L((void*)MAIN_XMSLowCode), bytes);
    DPMI_StoreD(linear + XMSLOW_MANAGER, manager);
    CLIS();
    DPMI_StoreD(linear + XMSLOW_PREVIOUS, DPMI_LoadD(0x2f * 4));
    DPMI_StoreD(0x2f * 4, (uint32_t)segment << 16);
    MAIN_XMSLowSegment = segment;
    STIL();
    return TRUE;
}
#endif

static void
MAIN_Print_Enabled_Newline(bool enabled)
{
    MAIN_CPrintf(enabled ? LIGHTGREEN : LIGHTRED, "%s", enabled ? "enabled" : "disabled");
    cputs(".\r\n");
}

//Geode: VCPI on/off in a running Jemm386/JemmEx, as "JEMMEX NOVCPI" at the prompt does (Jemm src/INIT16.ASM EmmUpdate,
//src/DEV.ASM IoctlWrite): IOCTL write 15 to EMMXXXX0 (EMMQXXX0 with NOEMS), 0FFh = leave unchanged. Only the VCPI API
//(DE00h-DE0Bh) is refused; the DE0Ch mode switch of an already loaded HDPMI keeps working.
//DOS/32A always tries VCPI first and PMODE/W does by default: under VCPI their port I/O cannot be trapped.
// Keep a rollback target even if the host loses the reply after writing.
static int MAIN_PreviousNoVCPI = -1;
// Return previous state (0=on, 1=off), or -1 for failure or uncertain result. Plain DOS calls: not for the TSR interrupt.
static int
MAIN_JemmSetNoVCPI(int novcpi)
{
    static const char* devices[2] = {"EMMXXXX0", "EMMQXXX0"};
    uint32_t dosmem = DPMI_DOSMalloc(4); //64 bytes: name at 0, IOCTL buffer at 16
    if(!dosmem)
        return -1;
    uint16_t seg = (uint16_t)dosmem;
    uint32_t lin = (uint32_t)seg << 4;
    int prev = -1;
    BOOL attempted = FALSE;
    for(int n = 0; n < 2 && !attempted && prev < 0; ++n)
    {
        DPMI_REG r = {0};
        DPMI_LMemcpy(lin, DPMI_PTR2L((void*)devices[n]), 9);
        r.w.ax = 0x3D00; //open
        r.w.ds = seg;
        r.w.dx = 0;
        if(DPMI_CallRealModeINT(0x21, &r) != 0 || (r.w.flags&CPU_CFLAG))
            continue;
        uint16_t handle = r.w.ax;
        uint8_t buf[24];
        memset(buf, 0, sizeof(buf)); //function 0: version, 0028h = Jemm
        DPMI_LMemcpy(lin+16, DPMI_PTR2L(buf), sizeof(buf));
        memset(&r, 0, sizeof(r));
        r.w.ax = 0x4402; r.w.bx = handle; r.w.cx = 6; r.w.ds = seg; r.w.dx = 16;
        BOOL jemm = DPMI_CallRealModeINT(0x21, &r) == 0 && !(r.w.flags&CPU_CFLAG);
        DPMI_LMemcpy(DPMI_PTR2L(buf), lin+16, 6);
        jemm = jemm && r.w.ax == 6 && buf[0] == 0x28 && buf[1] == 0;
        if(jemm)
        {
            memset(buf, 0, sizeof(buf));
            buf[0] = 6; //EMMDEV_SYSVARS: e06_NoVCPI at +3
            DPMI_LMemcpy(lin+16, DPMI_PTR2L(buf), sizeof(buf));
            memset(&r, 0, sizeof(r));
            r.w.ax = 0x4402; r.w.bx = handle; r.w.cx = sizeof(buf); r.w.ds = seg; r.w.dx = 16;
            if(DPMI_CallRealModeINT(0x21, &r) == 0 && !(r.w.flags&CPU_CFLAG) && r.w.ax == sizeof(buf))
            {
                DPMI_LMemcpy(DPMI_PTR2L(buf), lin+16, sizeof(buf));
                int oldstate = buf[3] ? 1 : 0;
                const uint8_t update[5] = {15, 0xFF, 0xFF, (uint8_t)(novcpi ? 1 : 0), 0xFF}; //EMMDEV_UPDATE: VME, A20, VCPI, PGE
                DPMI_LMemcpy(lin+16, DPMI_PTR2L((void*)update), sizeof(update));
                memset(&r, 0, sizeof(r));
                r.w.ax = 0x4403; r.w.bx = handle; r.w.cx = sizeof(update); r.w.ds = seg; r.w.dx = 16;
                attempted = TRUE;
                if(novcpi && !oldstate) MAIN_PreviousNoVCPI = 0;
                if(DPMI_CallRealModeINT(0x21, &r) == 0 && !(r.w.flags&CPU_CFLAG) && r.w.ax == sizeof(update))
                {
                    memset(buf, 0, sizeof(buf));
                    buf[0] = 6;
                    DPMI_LMemcpy(lin+16, DPMI_PTR2L(buf), sizeof(buf));
                    memset(&r, 0, sizeof(r));
                    r.w.ax = 0x4402; r.w.bx = handle; r.w.cx = sizeof(buf); r.w.ds = seg; r.w.dx = 16;
                    if(!DPMI_CallRealModeINT(0x21, &r) && !(r.w.flags&CPU_CFLAG) && r.w.ax == sizeof(buf))
                    {
                        DPMI_LMemcpy(DPMI_PTR2L(buf), lin+16, sizeof(buf));
                        if(!!buf[3] == !!novcpi) prev = oldstate;
                    }
                }
            }
        }
        memset(&r, 0, sizeof(r));
        r.w.ax = 0x3E00; r.w.bx = handle; //close
        DPMI_CallRealModeINT(0x21, &r);
    }
    DPMI_DOSFree(dosmem);
    return prev;
}

static int MAIN_DebugType(void)
{
#if MPU_DEBUG
    if(MAIN_Options[OPT_MDBG].value) return SBEMU_SERIAL_TYPE_FASTDBG;
#endif
    return SBEMU_SERIAL_TYPE_DBG;
}

static BOOL MAIN_MPUActive(const struct MAIN_OPT *opt)
{
    if(!opt[OPT_MPUADDR].value) return FALSE;
#if SBEMU_VMPU
    if(opt[OPT_VMPU_VOICES].value) return TRUE;
#endif
    return opt[OPT_MPUCOMPORT].value != 0;
}

// QPI handles individual ports, HDPMI owns the gaps in its ranges too.
// The PIC is needed even when its tables are installed only during an IRQ.
static BOOL MAIN_ReservedPort(const struct MAIN_OPT *opt, int port)
{
    const int opl = opt[OPT_OPL].value;
    const int offset = port - opt[OPT_ADDR].value;
    if(opl && port >= 0x388 && port <= 0x38B) return TRUE;
    // The 16-bit QEMM wrapper answers IN 388h before consulting the table.
    if(opt[OPT_RM].value && port == 0x388) return TRUE;
    if(opt[OPT_PM].value)
    {
        if(port >= 0xC0 && port <= 0xDE) return TRUE;
        if(opl ? (unsigned)offset <= 15 :
           ((offset >= 4 && offset <= 6) || (offset >= 10 && offset <= 15)))
            return TRUE;
    }
    else
        for(int i = opl ? 0 : MAIN_SB_FM_PORTS; i < countof(MAIN_SB_IODT); ++i)
            if(MAIN_SB_IODT[i].port == offset) return TRUE;
    for(int i = 0; i < countof(MAIN_VIRQ_IODT); ++i)
        if(MAIN_VIRQ_IODT[i].port == port) return TRUE;
    for(int i = 0; i < countof(MAIN_VDMA_IODT); ++i)
        if(MAIN_VDMA_IODT[i].port == port) return TRUE;
#if SBEMU_PCSPEAKER
    if(port == 0x42 || port == 0x43 || port == 0x61) return TRUE;
#endif
    return FALSE;
}

// Check the final profile, never a partial CLI request or the old traps.
// UARTs occupy aligned 8-port blocks even with the MPU pair disabled.
static BOOL MAIN_PortConflict(const struct MAIN_OPT *opt, int midi, int debug)
{
    if(midi && midi == debug) return TRUE;
    for(int i = 0; i < 8; ++i)
        if((midi && MAIN_ReservedPort(opt, midi+i)) ||
           (debug && MAIN_ReservedPort(opt, debug+i))) return TRUE;
    if(MAIN_MPUActive(opt))
        for(int i = 0; i < 2; ++i)
        {
            int port = opt[OPT_MPUADDR].value + i;
            if(MAIN_ReservedPort(opt, port) || (midi && (port & ~7) == midi) ||
               (debug && (port & ~7) == debug)) return TRUE;
        }
    return FALSE;
}

static BOOL MAIN_TSRISRInstalled, MAIN_PMISRInstalled, MAIN_RMISRInstalled;
static BOOL MAIN_IRQRoutingLocked;
static BOOL MAIN_AudioStarted;
static uint16_t MAIN_PICOriginalMask, MAIN_PICChangedBits;
static BOOL MAIN_PCIInterruptWasDisabled;
#define MAIN_PCI_INTX_DISABLE (1u << 10)


static struct
{
    uint8_t irq;
    HDPMIPT_IRQRoutedHandle saved;
} MAIN_Routes[] = {{5}, {7}, {9}, {0}};

static BOOL MAIN_SetIRQRoute(int index, uint16_t cs, uint32_t offset, uint16_t rmcs, uint16_t rmoffset)
{
    HDPMIPT_IRQRoutedHandle* saved = &MAIN_Routes[index].saved;
    const uint8_t irq = MAIN_Routes[index].irq;
    if(!HDPMIPT_GetIRQRoutedHandler(irq, &saved->cs, &saved->offset, &saved->rmcs, &saved->rmoffset))
        return FALSE;
    if(!HDPMIPT_InstallIRQRoutedHandler(irq, cs, offset, rmcs, rmoffset))
        return FALSE;
    saved->valid = TRUE;
    return TRUE;
}

static BOOL MAIN_InstallIRQRoutes(void)
{
    const int physical = countof(MAIN_Routes) - 1;
    for(int i = 0; i < physical; ++i)
    {
        uint8_t irq = MAIN_Routes[i].irq;
        if(irq == aui.card_irq)
            continue; // The physical route below owns this line.
        DPMI_ISR_HANDLE handle;
        // DPMI_GetISR takes an interrupt vector, including for IRQ 5, 7 and 9.
        DPMI_GetISR(PIC_IRQ2VEC(irq), &handle);
        if(!MAIN_SetIRQRoute(i, handle.old_cs, handle.old_offset, handle.old_rm_cs, handle.old_rm_offset))
            return FALSE;
    }

    MAIN_Routes[physical].irq = aui.card_irq;
#if MAIN_INSTALL_RM_ISR
    const uint16_t rmcs = MAIN_IntHandleRM.wrapper_cs;
    const uint16_t rmoffset = MAIN_IntHandleRM.wrapper_offset;
#else
    const uint16_t rmcs = MAIN_IntHandlePM.old_rm_cs;
    const uint16_t rmoffset = MAIN_IntHandlePM.old_rm_offset;
#endif
    if(!MAIN_SetIRQRoute(physical, MAIN_IntHandlePM.wrapper_cs, MAIN_IntHandlePM.wrapper_offset, rmcs, rmoffset))
        return FALSE;
    MAIN_IRQRoutingLocked = HDPMIPT_LockIRQRouting(TRUE);
    return MAIN_IRQRoutingLocked;
}

static void MAIN_Cleanup(void)
{
    // The source and PIC line must be quiet before removing their routes and vectors.
    if(MAIN_AudioStarted)
    {
        PIC_MaskIRQ(aui.card_irq);
        AU_stop(&aui);
        MAIN_AudioStarted = FALSE;
    }
    if(MAIN_PCIInterruptWasDisabled)
    {
        uint16_t command = pcibios_ReadConfig_Word(aui.card_pci_dev, PCIR_PCICMD);
        pcibios_WriteConfig_Word(aui.card_pci_dev, PCIR_PCICMD, command | MAIN_PCI_INTX_DISABLE);
        MAIN_PCIInterruptWasDisabled = FALSE;
    }
    if(MAIN_IRQRoutingLocked)
    {
        HDPMIPT_LockIRQRouting(FALSE);
        MAIN_IRQRoutingLocked = FALSE;
    }
    for(int i = countof(MAIN_Routes) - 1; i >= 0; --i)
    {
        HDPMIPT_IRQRoutedHandle* saved = &MAIN_Routes[i].saved;
        if(saved->valid)
        {
            HDPMIPT_InstallIRQRoutedHandlerH(MAIN_Routes[i].irq, saved);
            saved->valid = FALSE;
        }
    }

    IRQGUARD_Uninstall();
    if(MAIN_RMISRInstalled)
    {
        DPMI_UninstallISR(&MAIN_IntHandleRM);
        MAIN_RMISRInstalled = FALSE;
    }
    if(MAIN_PMISRInstalled)
    {
        DPMI_UninstallISR(&MAIN_IntHandlePM);
        MAIN_PMISRInstalled = FALSE;
    }
    if(MAIN_TSRISRInstalled)
    {
        DPMI_UninstallISR(&MAIN_TSRIntHandle);
        MAIN_TSRISRInstalled = FALSE;
    }
    if(MAIN_ISR_DOSID)
    {
        DPMI_HighFree(MAIN_ISR_DOSID);
        MAIN_ISR_DOSID = 0;
    }

    QEMM_IOPT* const pmTraps[] = {
#if SBEMU_PCSPEAKER
        &MAIN_PCSPEAKER_IOPT_61, &MAIN_PCSPEAKER_IOPT_PM,
#endif
        &MAIN_SB_DSP_IOPT_PM, &MAIN_SB_IOPT_PM, &MAIN_VIRQ_IOPT_PM2, &MAIN_VIRQ_IOPT_PM1,
        &MAIN_VHDMA_IOPT_PM3, &MAIN_VHDMA_IOPT_PM2, &MAIN_VHDMA_IOPT_PM1,
        &MAIN_VDMA_IOPT_PM3, &MAIN_VDMA_IOPT_PM2, &MAIN_VDMA_IOPT_PM1,
        &MPUIOPT_PM, &OPL3IOPT_PM,
    };
    QEMM_IOPT* const rmTraps[] = {
#if SBEMU_PCSPEAKER
        &MAIN_PCSPEAKER_IOPT,
#endif
        &MAIN_SB_IOPT, &MAIN_VIRQ_IOPT, &MAIN_VDMA_IOPT, &MPUIOPT, &OPL3IOPT,
    };
    for(int i = 0; i < countof(pmTraps); ++i)
        if(pmTraps[i]->memory)
            HDPMIPT_Uninstall_IOPortTrap(pmTraps[i]);
    for(int i = 0; i < countof(rmTraps); ++i)
        if(rmTraps[i]->memory)
            QEMM_Uninstall_IOPortTrap(rmTraps[i]);
    QEMM_ReleaseIOPortTrap();

    if(MAIN_PreviousNoVCPI == 0)
    {
        if(MAIN_JemmSetNoVCPI(0) < 0)
            MAIN_CPrintf(LIGHTRED, "JEMM VCPI restore failed or unconfirmed.\n");
        MAIN_PreviousNoVCPI = -1;
    }
    if(MAIN_DMA_MappedAddr && MAIN_DMA_Addr >= 1024*1024)
    {
        DPMI_UnmappMemory(MAIN_DMA_MappedAddr);
        MAIN_DMA_MappedAddr = 0;
    }
    AU_close(&aui, &fm_aui, &mpu401_aui);
    if(MAIN_PICChangedBits)
    {
        uint16_t mask = PIC_GetIRQMask();
        PIC_SetIRQMask((mask & ~MAIN_PICChangedBits) | (MAIN_PICOriginalMask & MAIN_PICChangedBits));
        MAIN_PICChangedBits = 0;
    }
}

// The host searches its own ranges before entering our PM dispatcher.
// Keep the fixed OPL range in place across unrelated SB or RM changes.
static BOOL MAIN_SetPMOPL(BOOL enabled)
{
    if(!enabled || (fm_aui.fm && fm_aui.fm_port == 0x388))
        return HDPMIPT_Uninstall_IOPortTrap(&OPL3IOPT_PM);
    if(OPL3IOPT_PM.memory)
        return TRUE;
    QEMM_IODT* fm = fm_aui.fm ? MAIN_HW_OPL3IODT : MAIN_OPL3IODT;
    return HDPMIPT_Install_IOPortTrap(0x388, 0x38B, fm, 4, &OPL3IOPT_PM);
}

enum { TRAP_RM = 1, TRAP_PM = 2, TRAP_BOTH = TRAP_RM | TRAP_PM };

// Rebuild only the affected host's tables. Both managers copy the entries.
static BOOL MAIN_SetSoundPorts(const struct MAIN_OPT* opt, unsigned modes)
{
    const BOOL rm = opt[OPT_RM].value;
    const BOOL pm = opt[OPT_PM].value;
    const BOOL opl = opt[OPT_OPL].value;
    const int base = opt[OPT_ADDR].value;
    QEMM_IODT sb[countof(MAIN_SB_IODT)];
    const int first = opl ? 0 : MAIN_SB_FM_PORTS;
    for(int i = first; i < countof(sb); ++i)
    {
        sb[i] = MAIN_SB_IODT[i];
        sb[i].port += base;
    }

    if((modes & TRAP_PM) && (!MAIN_SetPMOPL(pm && opl) ||
       !HDPMIPT_Uninstall_IOPortTrap(&MAIN_SB_DSP_IOPT_PM) ||
       !HDPMIPT_Uninstall_IOPortTrap(&MAIN_SB_IOPT_PM)))
        return FALSE;

    if(modes & TRAP_RM)
    {
        if(!QEMM_Uninstall_IOPortTrap(&OPL3IOPT) || !QEMM_Uninstall_IOPortTrap(&MAIN_SB_IOPT))
            return FALSE;
        if(rm && opl && !(fm_aui.fm && fm_aui.fm_port == 0x388))
        {
            QEMM_IODT* fm = fm_aui.fm ? MAIN_HW_OPL3IODT : MAIN_OPL3IODT;
            if(!QEMM_Install_IOPortTrap(fm, 4, &OPL3IOPT)) return FALSE;
        }
        if(rm && !QEMM_Install_IOPortTrap(sb+first, countof(sb)-first, &MAIN_SB_IOPT))
            return FALSE;
    }
    if(!(modes & TRAP_PM) || !pm) return TRUE;
    if(opl)
        return HDPMIPT_Install_IOPortTrap(base, base+0x0F, sb, countof(sb), &MAIN_SB_IOPT_PM);

    // HDPMI traps entire ranges. Leave base+0..3 and base+8..9 free.
    return HDPMIPT_Install_IOPortTrap(base+4, base+6, sb+first, 3, &MAIN_SB_IOPT_PM) &&
           HDPMIPT_Install_IOPortTrap(base+0x0A, base+0x0F, sb+first+3, countof(sb)-first-3, &MAIN_SB_DSP_IOPT_PM);
}

static BOOL MAIN_InstallMPUPorts(const struct MAIN_OPT *opt, unsigned modes)
{
    if(!MAIN_MPUActive(opt)) return TRUE;
    int port = opt[OPT_MPUADDR].value;
#if SBEMU_VMPU
    BOOL synth = opt[OPT_VMPU_VOICES].value != 0;
    MAIN_MPUIODT[0].handler = synth ? VMPU_MPU : MAIN_MPU_330;
    MAIN_MPUIODT[1].handler = synth ? VMPU_MPU : MAIN_MPU_331;
#endif
    MAIN_MPUIODT[0].port = port;
    MAIN_MPUIODT[1].port = port+1;
    if((modes & TRAP_RM) && opt[OPT_RM].value && !QEMM_Install_IOPortTrap(MAIN_MPUIODT, 2, &MPUIOPT))
        return FALSE;
    return !(modes & TRAP_PM) || !opt[OPT_PM].value ||
           HDPMIPT_Install_IOPortTrap(port, port+1, MAIN_MPUIODT, 2, &MPUIOPT_PM);
}

// Reconcile each range with actual ownership. This also repairs a previous
// partial installation without acquiring a range twice.
static BOOL MAIN_SetPMDMA(BOOL enable)
{
    static const struct {
        uint16_t first, last;
        QEMM_IODT *table;
        int count;
        QEMM_IOPT *trap;
    } ranges[] = {
        {0x00, 0x0F, MAIN_VDMA_IODT,    16, &MAIN_VDMA_IOPT_PM1},
        {0x81, 0x83, MAIN_VDMA_IODT+16,  3, &MAIN_VDMA_IOPT_PM2},
        {0x87, 0x87, MAIN_VDMA_IODT+19,  1, &MAIN_VDMA_IOPT_PM3},
        {0xC0, 0xDE, MAIN_VDMA_IODT+20, 16, &MAIN_VHDMA_IOPT_PM1},
        {0x89, 0x8B, MAIN_VDMA_IODT+36,  3, &MAIN_VHDMA_IOPT_PM2},
        {0x8F, 0x8F, MAIN_VDMA_IODT+39,  1, &MAIN_VHDMA_IOPT_PM3},
#if !MAIN_TRAP_PMPIC_ONDEMAND
        {0x20, 0x21, MAIN_VIRQ_IODT,     2, &MAIN_VIRQ_IOPT_PM1},
        {0xA0, 0xA1, MAIN_VIRQ_IODT+2,   2, &MAIN_VIRQ_IOPT_PM2},
#endif
    };
    for(int i = 0; i < countof(ranges); ++i)
    {
        QEMM_IOPT *trap = ranges[i].trap;
        if(enable && !trap->memory)
        {
            if(!HDPMIPT_Install_IOPortTrap(ranges[i].first, ranges[i].last,
                 ranges[i].table, ranges[i].count, trap)) return FALSE;
        }
        else if(!enable && !HDPMIPT_Uninstall_IOPortTrap(trap)) return FALSE;
    }
    return TRUE;
}

static BOOL MAIN_SetRMDMA(BOOL enable)
{
#if !MAIN_TRAP_RMPIC_ONDEMAND
    if(enable ? !QEMM_EnsureIOPortTrap(MAIN_VIRQ_IODT, countof(MAIN_VIRQ_IODT), &MAIN_VIRQ_IOPT)
              : !QEMM_Uninstall_IOPortTrap(&MAIN_VIRQ_IOPT)) return FALSE;
#endif
    return enable ? QEMM_EnsureIOPortTrap(MAIN_VDMA_IODT, countof(MAIN_VDMA_IODT), &MAIN_VDMA_IOPT)
                  : QEMM_Uninstall_IOPortTrap(&MAIN_VDMA_IOPT);
}

// The lock belongs to the cold installation, even for an RM-only client.
// If HDPMI refused to relock, the next recovery must not unlock it again.
static BOOL MAIN_RelockPending;
static BOOL MAIN_SetGuard(int irq)
{
    BOOL matched = IRQGUARD_Matches(irq);
    if(!matched && MAIN_IRQRoutingLocked && !MAIN_RelockPending)
    {
        if(!HDPMIPT_LockIRQRouting(FALSE)) return FALSE;
        MAIN_RelockPending = TRUE;
    }
    BOOL ok = matched || IRQGUARD_Install(irq);
    if(MAIN_RelockPending && HDPMIPT_LockIRQRouting(TRUE)) MAIN_RelockPending = FALSE;
    return ok && !MAIN_RelockPending;
}

struct MAIN_Changes {
    unsigned sound, mpu;
    BOOL rmDMA, pmDMA, guard, audio;
};
static struct MAIN_Changes MAIN_Pending;
static BOOL MAIN_ResumeIRQ;

// Keep the installed card, IRQ vectors and DMA mapping. Redetection can free
// memory still referenced by the ISR and can select a different PCI IRQ.
static BOOL MAIN_RestartAudio(const struct MAIN_OPT *opt)
{
    if(!aui.card_handler || !aui.card_private_data || !aui.card_DMABUFF)
        return FALSE;
#ifdef AU_CARDS_LINK_GEODE
    const BOOL geode = aui.card_handler == &GEODE_sndcard_info;
    if(geode && !GEODE_restart_ready(&aui)) return FALSE;
    if(geode) GEODE_set_isr_context(0); // clear the codec timeout latch
#endif
    MAIN_Pending.audio = TRUE;
    AU_stop(&aui);
    if(aui.card_infobits & AUINFOS_CARDINFOBIT_PLAYING) return FALSE;
#ifdef AU_CARDS_LINK_GEODE
    if(geode && !GEODE_check_bm0(&aui, 0)) return FALSE;
#endif
    aui.card_select_config = opt[OPT_OUTPUT].value;
    aui.card_controlbits |= AUINFOS_CARDCNTRLBIT_UPDATEFREQ;
    aui.freq_card = 0; // detect a skipped setrate, including /R at the same rate
    mpxplay_audio_decoder_info_s adi = {NULL, 0, 1, opt[OPT_RATE].value, SBEMU_CHANNELS,
        SBEMU_CHANNELS, NULL, SBEMU_BITS, SBEMU_BITS/8, 0};
    AU_setrate(&aui, &adi);
    if(aui.freq_card < 4000 || aui.freq_card > 192000 || aui.chan_card != SBEMU_CHANNELS ||
       aui.bits_card != SBEMU_BITS || !aui.card_dmasize || !aui.card_samples_per_int ||
       (aui.card_controlbits & AUINFOS_CARDCNTRLBIT_UPDATEFREQ))
        return FALSE;
#ifdef AU_CARDS_LINK_GEODE
    if(geode && (aui.freq_card != 48000 || GEODE_isr_context_failed())) return FALSE;
#endif
    AU_setmixer_init(&aui);
    AU_setmixer_outs(&aui, MIXER_SETMODE_ABSOLUTE, 100);
    AU_setmixer_one(&aui, AU_MIXCHAN_MASTER, MIXER_SETMODE_ABSOLUTE, opt[OPT_VOL].value);
#ifdef AU_CARDS_LINK_GEODE
    if(geode && GEODE_isr_context_failed()) return FALSE;
#endif
    AU_prestart(&aui);
    AU_start(&aui);
    BOOL running = (aui.card_infobits & AUINFOS_CARDINFOBIT_PLAYING) != 0;
#ifdef AU_CARDS_LINK_GEODE
    if(geode && (!GEODE_restart_ready(&aui) || !GEODE_check_bm0(&aui, 1))) running = FALSE;
#endif
    if(!running)
    {
        AU_stop(&aui);
        return FALSE;
    }
    return TRUE;
}

// Undo in reverse order. Remember every failed undo independently so that
// even a volume-only command can finish recovery without touching other hosts.
// MPU can move onto the old SB/OPL ports and vice versa. Release the
// moving pair before replacing sound, then acquire the new pair last.
// Use this ordering also on undo. Keep both masks pending on partial
// failure so a later retry starts from the actual handles, not the options.
static BOOL MAIN_ReplacePorts(const struct MAIN_OPT *opt, unsigned sound, unsigned mpu)
{
    if((mpu & TRAP_RM) && !QEMM_Uninstall_IOPortTrap(&MPUIOPT)) return FALSE;
    if((mpu & TRAP_PM) && !HDPMIPT_Uninstall_IOPortTrap(&MPUIOPT_PM)) return FALSE;
    if(sound && !MAIN_SetSoundPorts(opt, sound)) return FALSE;
    return !mpu || MAIN_InstallMPUPorts(opt, mpu);
}

static BOOL MAIN_Rollback(void)
{
    struct MAIN_Changes *p = &MAIN_Pending;
    if(p->audio && MAIN_RestartAudio(MAIN_Options)) p->audio = FALSE;
    if(p->guard && MAIN_SetGuard(MAIN_Options[OPT_IRQ].value)) p->guard = FALSE;
    if(p->pmDMA && MAIN_SetPMDMA(MAIN_Options[OPT_PM].value)) p->pmDMA = FALSE;
    if(p->rmDMA && MAIN_SetRMDMA(MAIN_Options[OPT_RM].value)) p->rmDMA = FALSE;
    if((p->sound || p->mpu) && MAIN_ReplacePorts(MAIN_Options, p->sound, p->mpu))
        p->sound = p->mpu = 0;
    return !(p->audio || p->guard || p->pmDMA || p->rmDMA || p->mpu || p->sound);
}

static BOOL MAIN_PrepareTraps(const struct MAIN_OPT *next, unsigned modes, unsigned sound, unsigned mpu)
{
    struct MAIN_Changes *p = &MAIN_Pending;
    p->sound = sound;
    p->mpu = mpu;
    if(!MAIN_ReplacePorts(next, sound, mpu)) return FALSE;
    p->rmDMA = modes & TRAP_RM;
    if(p->rmDMA && !MAIN_SetRMDMA(next[OPT_RM].value)) return FALSE;
    p->pmDMA = modes & TRAP_PM;
    if(p->pmDMA && !MAIN_SetPMDMA(next[OPT_PM].value)) return FALSE;
    p->guard = next[OPT_IRQ].value != MAIN_Options[OPT_IRQ].value;
    return !p->guard || MAIN_SetGuard(next[OPT_IRQ].value);
}

#if SBEMU_VMPU
static char MAIN_SoundFont[_MAX_PATH];

struct MAIN_BankChange {
    struct tsf *bank;
    uint32_t length;
    BOOL released;
};

static BOOL MAIN_PrepareVMPU(struct MAIN_OPT *next, struct MAIN_BankChange *pending)
{
    int voices = next[OPT_VMPU_VOICES].value;
    int base = next[OPT_MPUADDR].value;
    uint32_t src = next[OPT_VMPU_SF].value;
    uint32_t buf = next[OPT_VMPU_SFBUF].value;
    next[OPT_VMPU_SFBUF].value = 0; // never retain a client buffer
    BOOL change = DPMI_LStricmp(src, DPMI_PTR2L((char*)MAIN_Options[OPT_VMPU_SF].value)) != 0;
    if(change)
    {
        pending->length = DPMI_LStrlen(src); // includes the terminating NUL
        if(pending->length <= 1 || pending->length > sizeof(MAIN_SoundFont)) return FALSE;
    }
    if(voices && base && (change || !VMPU_HasBank()))
    {
        if(!buf) return FALSE;
        int size = DPMI_LoadD(buf);
        if(size <= 0) return FALSE;
#if MAIN_VMPU_HDPMI_MEMFIX
        pending->released = VMPU_Mem != NULL;
        MAIN_VMPU_FREEMEM();
#endif
        pending->bank = VMPU_PrepareBank(buf + sizeof(uint32_t), size);
        if(!pending->bank) return FALSE;
    }
    return TRUE;
}

static BOOL MAIN_CommitVMPU(const struct MAIN_OPT *next, const struct MAIN_BankChange *pending)
{
    int voices = next[OPT_VMPU_VOICES].value;
    int base = next[OPT_MPUADDR].value;
    if(voices && base)
    {
        if(!VMPU_Reset(base, voices, aui.freq_card, pending->bank)) return FALSE;
        if(pending->bank) OPL3EMU_MidiPeriod(0, 0);
    }
    else if(VMPU_ENABLED || pending->length)
    {
        VMPU_Disable(pending->length != 0);
        OPL3EMU_MidiPeriod(0, 0);
    }
    if(pending->length)
    {
        DPMI_LMemcpy(DPMI_PTR2L(MAIN_SoundFont), next[OPT_VMPU_SF].value, pending->length);
        MAIN_Options[OPT_VMPU_SF].value = (uintptr_t)MAIN_SoundFont;
    }
    return TRUE;
}
#endif

// DPMI_TSR returns only on failure. Keep the undo copy on the foreground
// stack, so no DOS environment buffer remains allocated in the resident.
static int __attribute__((noinline)) MAIN_FinishInstall(void)
{
    struct DOS_Environment env;
    char value[128];
    MAIN_FormatBlaster(value, MAIN_Options);
    if(DOS_OpenEnvironment(&env))
    {
        MAIN_CPrintf(RED, "Cannot access the DOS environment. Installation cancelled.\n");
        return 1;
    }
    extern uint32_t __djgpp_stack_limit;
    if((uintptr_t)&env < __djgpp_stack_limit + env.size + 8192)
    {
        free(env.data);
        MAIN_CPrintf(RED, "Not enough stack to save the DOS environment.\n");
        return 1;
    }
    char *previous = alloca(env.size);
    DPMI_LMemcpy(DPMI_PTR2L(previous), env.address, env.size);
    int error = DOS_EditEnvironment(&env, "BLASTER", value, TRUE, TRUE);
    free(env.data);
    if(error)
    {
        MAIN_CPrintf(RED, "Cannot update BLASTER. Installation cancelled.\n");
        return 1;
    }
    DPMI_TSR();
    DPMI_LMemcpy(env.address, DPMI_PTR2L(previous), env.size);
    MAIN_CPrintf(RED, "Error: Failed installing TSR.\n");
    return 1;
}

static int MAIN_Install(BOOL enableRM, BOOL enablePM)
{
    // As in 1.0, register enabled OPL before the DMA and PIC ranges.
    if(!MAIN_SetPMOPL(enablePM && MAIN_Options[OPT_OPL].value))
    {
        MAIN_CPrintf(RED, "Error: Failed installing OPL port trap for HDPMI.\n");
        return 1;
    }

    if(enableRM && !MAIN_SetRMDMA(TRUE))
    {
        MAIN_CPrintf(RED, "Error: Failed installing IO port trap for QEMM.\n");
        return 1;
    }
    if(enablePM && !MAIN_SetPMDMA(TRUE))
    {
        MAIN_CPrintf(RED, "Error: Failed installing IO port trap for HDPMI.\n");
        return 1;
    }

#if SBEMU_PCSPEAKER
    //* --- PC Speaker init (andersrodrig) ---
    // Populate PC Speaker IO trap table.
    // 0x42/0x43 = PIT Channel 2 data/command, 0x61 = System Control Port B (speaker gate).
    {
        MAIN_PCSPEAKER_IODT[0].port = 0x42; // PIT Channel 2 Data
        MAIN_PCSPEAKER_IODT[1].port = 0x43; // PIT Command
        MAIN_PCSPEAKER_IODT[2].port = 0x61; // System Control Port B
        for(int i = 0; i < 3; i++) {
            MAIN_PCSPEAKER_IODT[i].handler = (void*)VPCSPEAKER_IOHandler;
        }
    }
#endif // SBEMU_PCSPEAKER

    for(int i = MAIN_TSR_INTSTART_ID; i <= 0xFF; ++i)
    {
        DPMI_REG r = {0};
        r.h.ah = i;
        DPMI_CallRealModeINT(MAIN_TSR_INT, &r);
        if(r.h.al != 0)
            continue;
        MAIN_TSR_INT_FNO = i;
        MAIN_TSRISRInstalled = DPMI_InstallRealModeStatusISR(MAIN_TSR_INT, MAIN_TSR_Interrupt, &MAIN_TSRREG, &MAIN_TSRIntHandle) == 0;
        break;
    }
    if(!MAIN_TSRISRInstalled)
    {
        MAIN_CPrintf(RED, "Error: Failed installing TSR interrupt.\n");
        return 1;
    }
    MAIN_ISR_DOSID = DPMI_HighMalloc((sizeof(MAIN_ISR_DOSID_String)+15)>>4, TRUE);
    if(!MAIN_ISR_DOSID)
    {
        MAIN_CPrintf(RED, "Error: Could not allocate DOS memory for TSR ID.\n");
        return 1;
    }
    DPMI_LMemcpy(DPMI_SEGOFF2L(MAIN_ISR_DOSID,0), DPMI_PTR2L((char*)MAIN_ISR_DOSID_String), sizeof(MAIN_ISR_DOSID_String));

    _LOG("sound card IRQ: %d\n", aui.card_irq);
    MAIN_PICOriginalMask = PIC_GetIRQMask();
    MAIN_PICChangedBits = 1u << aui.card_irq;
    PIC_MaskIRQ(aui.card_irq);
    AU_ini_interrupts(&aui);
    VIRQ_SetRealModeVector(MAIN_Options[OPT_VIRQ].value);
    int samplerate = MAIN_Options[OPT_RATE].value;
    mpxplay_audio_decoder_info_s adi = {NULL, 0, 1, samplerate, SBEMU_CHANNELS, SBEMU_CHANNELS, NULL, SBEMU_BITS, SBEMU_BITS/8, 0};
    AU_setrate(&aui, &adi);
#if SBEMU_VMPU
    VMPU_SetOutputRate(aui.freq_card);
    VMPU_SetIsrShare(MAIN_Options[OPT_MSHARE].value);
#endif
    AU_setmixer_init(&aui);
    AU_setmixer_outs(&aui, MIXER_SETMODE_ABSOLUTE, 100);
    //set volume
    AU_setmixer_one(&aui, AU_MIXCHAN_MASTER, MIXER_SETMODE_ABSOLUTE, MAIN_Options[OPT_VOL].value);
    MAIN_LPF_Build(aui.freq_card);
    MAIN_Resample_Build();
    // Prepare the chip in the foreground even when FM starts disabled.
    if(!MAIN_InitOPL(aui.freq_card, MAIN_Options[OPT_OPLQ].value) || !MAIN_SetSoundPorts(MAIN_Options, TRAP_BOTH))
    {
        MAIN_CPrintf(RED, "Error: Failed initializing OPL or installing sound port traps.\n");
        return 1;
    }

    // Physical interrupts can arrive in either CPU mode, independently of the port traps.
    MAIN_PMISRInstalled = DPMI_InstallISR(PIC_IRQ2VEC(aui.card_irq), MAIN_InterruptPM, &MAIN_IntHandlePM, MAIN_ISR_CHAINED) == 0;
    if(!MAIN_PMISRInstalled)
    {
        MAIN_CPrintf(RED, "Error: Failed installing protected-mode sound card ISR.\n");
        return 1;
    }
#if MAIN_INSTALL_RM_ISR
    MAIN_RMISRInstalled = DPMI_InstallRealModeISR(PIC_IRQ2VEC(aui.card_irq), MAIN_InterruptRM, &MAIN_RMIntREG, &MAIN_IntHandleRM, MAIN_ISR_CHAINED) == 0;
    if(!MAIN_RMISRInstalled)
    {
        MAIN_CPrintf(RED, "Error: Failed installing real-mode sound card ISR.\n");
        return 1;
    }
#endif
    if(!IRQGUARD_Install(MAIN_Options[OPT_IRQ].value))
    {
        MAIN_CPrintf(RED, "Error: Failed installing virtual IRQ guard.\n");
        return 1;
    }

    // An RM-only configuration can also run under the modified HDPMI host.
    if((enablePM || HDPMIPT_Detect()) && !MAIN_InstallIRQRoutes())
    {
        MAIN_CPrintf(RED, "Error: Failed installing HDPMI IRQ routes.\n");
        return 1;
    }

#if SBEMU_PCSPEAKER
    VPCSPEAKER_Init(aui.freq_card);
    BOOL speakerRM = enableRM && QEMM_Install_IOPortTrap(MAIN_PCSPEAKER_IODT, 3, &MAIN_PCSPEAKER_IOPT);
    BOOL speakerPM = enablePM
        && HDPMIPT_Install_IOPortTrap(0x42, 0x43, MAIN_PCSPEAKER_IODT, 2, &MAIN_PCSPEAKER_IOPT_PM)
        && HDPMIPT_Install_IOPortTrap(0x61, 0x61, MAIN_PCSPEAKER_IODT + 2, 1, &MAIN_PCSPEAKER_IOPT_61);
    if(!speakerPM && MAIN_PCSPEAKER_IOPT_PM.memory)
        HDPMIPT_Uninstall_IOPortTrap(&MAIN_PCSPEAKER_IOPT_PM);
    printf("PC Speaker emulation (Ports 42,43,61): ");
    MAIN_Print_Enabled_Newline(speakerRM || speakerPM);
#endif

    MAIN_PCIInterruptWasDisabled =
        (pcibios_ReadConfig_Word(aui.card_pci_dev, PCIR_PCICMD) & MAIN_PCI_INTX_DISABLE) != 0;
    pcibios_enable_interrupt(aui.card_pci_dev);
    if(aui.card_irq >= 8)
        MAIN_PICChangedBits |= 1u << 2; // PIC_UnmaskIRQ also opens the slave cascade.
    MAIN_AudioStarted = TRUE;
    AU_prestart(&aui);
    AU_start(&aui);
    PIC_UnmaskIRQ(aui.card_irq);

    if(MAIN_Options[OPT_NOVCPI].value)
    {
        printf("VCPI off for DOS extenders (JEMM): ");
        if(MAIN_JemmSetNoVCPI(1) >= 0)
            MAIN_Print_Enabled_Newline(TRUE);
        else
            MAIN_CPrintf(LIGHTRED, "JEMM VCPI update failed or unconfirmed. Check VCPI separately.\n");
    }

    MAIN_XMSRelease();
    if(MAIN_XMSHoldHandle)
        MAIN_XMSRelease(); // one bounded retry before going resident
    if(MAIN_XMSHoldHandle)
    {
        MAIN_CPrintf(RED, "Cannot release temporary XMS block.\n");
        return 1;
    }
    if(MAIN_XMSHoldKB)
        printf("Temporary XMS reservation released: %lu KB.\n", (unsigned long)MAIN_XMSHoldKB);

#ifdef __DJ2__
    if(MAIN_Options[OPT_XMSLOW].value && !MAIN_XMSLowInstall())
    {
        MAIN_CPrintf(RED, "Error installing /XMSLOW.\n");
        return 1;
    }
#endif
    return MAIN_FinishInstall();
}

int main(int argc, char* argv[])
{

    MAIN_CPrintf(CYAN, "\r\nSBGEODE ");
    MAIN_CPrintf(LIGHTCYAN, "%s", MAIN_SBEMU_VER);
    MAIN_CPrintf(LIGHTGRAY, " by ");
    MAIN_CPrintf(WHITE, "%s", GEODE_AUTHOR);
    MAIN_CPrintf(LIGHTGRAY, " | ");
    MAIN_CPrintf(WHITE, "%s\r\n", GEODE_URL);
    MAIN_CPrintf(WHITE, "Sound Blaster emulation on Geode CS5536 or experimental CS5535 for DOS.\r\n");
    MAIN_CPrintf(LIGHTGRAY, "Based on %s by crazii (https://github.com/crazii/SBEMU).\r\n", PROGNAME);
    MAIN_CPrintf(LIGHTGRAY, "Based on MPXPlay (drivers) and DOSBox (OPL-3 emulation).\r\n");
#if SBGEODE_VERIFIED_COM1
    printf("COM1 FIFO16 build. Use only with a verified 16-byte TX FIFO.\n");
#endif
    printf("\n");

    if((argc == 2 && stricmp(argv[1],"/?") == 0))
    {
        printf("Usage:\n");

        int i = 0;
        while(MAIN_Options[i].option)
        {
            if(MAIN_Options[i].setcmd&MAIN_SETCMD_INTRL) {++i; continue;}

            printf(" %-7s: %s", MAIN_Options[i].option, MAIN_Options[i].desc);
            if (i != 0) {
                if(MAIN_Options[i].setcmd&MAIN_SETCMD_STR)
                    printf(", default: %s.\n", (const char*)MAIN_Options[i].value);
                else if(MAIN_Options[i].setcmd&MAIN_SETCMD_BASE10)
                    printf(", default: %d.\n", MAIN_Options[i].value);
                else
                    printf(", default: %x.\n", MAIN_Options[i].value);
            } else {
                printf(".\n");
            }
            ++i;
        }

        printf("\n");
        printf("  [*] Values will default to the BLASTER variable if not specified.\n");

        return 0;
    }

    //parse BLASTER env first.
    {
        char* blaster = getenv("BLASTER");
        if(blaster != NULL)
        {
            char c;
            while((c=toupper(*(blaster++))))
            {
                if(c == 'I')
                    MAIN_Options[OPT_IRQ].value = *(blaster++) - '0';
                else if(c == 'D')
                    MAIN_Options[OPT_DMA].value = *(blaster++) - '0';
                else if(c == 'A')
                    MAIN_Options[OPT_ADDR].value = strtol(blaster, &blaster, 16);
                else if(c == 'P')
                    MAIN_Options[OPT_MPUADDR].value = strtol(blaster, &blaster, 16);
                else if(c =='T')
                    MAIN_Options[OPT_TYPE].value = *(blaster++) - '0';
                else if(c =='H')
                    MAIN_Options[OPT_HDMA].value = *(blaster++) - '0';
            }
        }
    }

    for(int i = 1; i < argc; ++i)
    {
        int matched = 0;
        for(int j = 0; j < OPT_COUNT; ++j)
        {
            int len = strlen(MAIN_Options[j].option);
            if(memicmp(argv[i], MAIN_Options[j].option, len) == 0)
            {
                if(argv[i][len] == '=' || argv[i][len] == ':') ++len; //optional separator
                int arglen = strlen(argv[i]);
                if(MAIN_Options[j].setcmd&MAIN_SETCMD_STR)
                    MAIN_Options[j].value = arglen == len ? MAIN_Options[j].value : (uintptr_t)&argv[i][len]; //default set to NULL.
                else
                {
                    int base = (MAIN_Options[j].setcmd&MAIN_SETCMD_BASE10) ? 10 : 16;
                    char* end = NULL;
                    MAIN_Options[j].value = arglen == len ? 1 : strtol(&argv[i][len], &end, base);
                    //Geode: options match by prefix, so "/VOLUME=50" used to set /VOL to 0 ("UME=50" read as a number)
                    if(arglen != len && (end == &argv[i][len] || *end != '\0'))
                    {
                        MAIN_CPrintf(RED, "Error: invalid value in %s (%s expects a %s number).\n", argv[i], MAIN_Options[j].option, base == 10 ? "decimal" : "hexadecimal");
                        return 1;
                    }
                }
                MAIN_Options[j].setcmd |= MAIN_SETCMD_SET;
                matched = 1;
                break;
            }
        }
        if(!matched) //Geode: a mistyped option used to be ignored without a word
            MAIN_CPrintf(YELLOW, "Warning: unknown option %s ignored (/? lists the options).\n", argv[i]);
    }

    if (MAIN_Options[OPT_COMPORTLIST].value) {
      ser_print_com_ports();
      return 0;
    }

#if SBEMU_VMPU
    if(VMPU_ENABLED == 1) // /VMPU or /VMPU=1
        MAIN_Options[OPT_VMPU_VOICES].value = VMPU_DEFAULT_VOICES;
#endif
    enum EOption bad = MAIN_InvalidOption(MAIN_Options, FALSE);
    if(bad != OPT_COUNT)
    {
        if(bad == OPT_IRQ)
            MAIN_CPrintf(RED, "Error: invalid IRQ: %d.\n", MAIN_Options[bad].value);
        else
            MAIN_CPrintf(RED, "Error: invalid value for %s. %s.\n",
                         MAIN_Options[bad].option, MAIN_Options[bad].desc);
        return 1;
    }

#if MPU_DEBUG
    mpu_debug = MAIN_Options[OPT_MDBG].value;
#endif
    int debugBase = ser_resolve(SBEMU_SERIAL_TYPE_DBG, MAIN_Options[OPT_DEBUG_OUTPUT].value);
    if(debugBase < 0)
    {
        MAIN_CPrintf(RED, "Error: invalid debug COM port.\n");
        return 1;
    }

    DPMI_Init();

    MAIN_QEMM_Present = TRUE;
    if(MAIN_Options[OPT_RM].value)
    {
        MAIN_Options[OPT_RM].value = TRUE; //set to known value for compare
        int qemm_version = QEMM_GetVersion();
        int qemm_major = qemm_version >> 8;
        int qemm_minor = qemm_version & 0xFF;

        _LOG("QEMM version: %x.%02x\n", qemm_major, qemm_minor);

        if (qemm_version < 0x0703) {
            if (qemm_major == 0) {
                printf("QEMM or QPIEMU not installed, disabling real mode support.\n");
            } else {
                printf("QEMM or QPIEMU version below 7.03: %d.%02d, disabling real mode support.\n", qemm_major, qemm_minor);
            }

            MAIN_Options[OPT_RM].value = FALSE;
            MAIN_QEMM_Present = FALSE;
        }
    }
    MAIN_HDPMI_Present = FALSE;
    if(MAIN_Options[OPT_PM].value)
    {
        MAIN_Options[OPT_PM].value = TRUE; //set to known value for compare
        BOOL hasHDPMI = HDPMIPT_Detect(); //another DPMI host used other than HDPMI
        if(!hasHDPMI)
            printf("HDPMI not installed, disabling protected mode support.\n");
        MAIN_Options[OPT_PM].value = hasHDPMI;
        MAIN_HDPMI_Present = hasHDPMI;
    }
    MAIN_Options[OPT_OPL].value = !!MAIN_Options[OPT_OPL].value;

#if SBEMU_VMPU

    // A serial MPU route and software MIDI cannot be selected together.
    //should be checked before MAIN_TSR_InstallationCheck
    if(MAIN_MidiConflict(MAIN_Options))
    {
        MAIN_CPrintf(RED, "Conflicting settings: %s and %s.\n",
            MAIN_Options[OPT_VMPU_VOICES].option, MAIN_Options[OPT_MPUCOMPORT].option);
        return -1;
    }
    if(!MAIN_Options[OPT_VMPU_SF].value) //NULL="/VMSF"
        MAIN_Options[OPT_VMPU_SF].value = (uintptr_t)VMPU_DEF_SF2;
#endif

    //TSR installation check: update parameter & exit if already installed
    MAIN_TSR_InstallationCheck();
    MAIN_Options[OPT_RESET].value = 0;
    MAIN_NormalizeHDMA(MAIN_Options);
    // A client must not program a UART before the TSR validates the profile.
    int midiBase = ser_resolve(SBEMU_SERIAL_TYPE_MIDI, MAIN_Options[OPT_MPUCOMPORT].value);
    if(midiBase < 0 || MAIN_PortConflict(MAIN_Options, midiBase, debugBase))
    {
        MAIN_CPrintf(RED, "Error: invalid COM port or conflicting I/O ports.\n");
        return 1;
    }
    ser_configure(MAIN_DebugType(), debugBase);
    ser_configure(SBEMU_SERIAL_TYPE_MIDI, midiBase);

    /* Cache while still in foreground, even with /OPL=0. Rate changes later
     * occur in the resident interrupt handler and must never wait for IRQ0. */
    MAIN_CPUMHz = MAIN_CalibrateCPU();
    if(MAIN_CPUMHz <= 0)
    {
        fprintf(stderr, "Cannot calibrate CPU: BIOS clock unavailable.\n");
        return 1;
    }

    MAIN_XMSHold();
    atexit(MAIN_XMSRelease); //every exit path of the install gives the held block back

#if SBEMU_VMPU && MAIN_VMPU_HDPMI_MEMFIX
    MAIN_VMPU_ALLOCMEM();
#endif

    BOOL enablePM = MAIN_Options[OPT_PM].value;
    BOOL enableRM = MAIN_Options[OPT_RM].value;
    if(!enablePM && !enableRM)
    {
        MAIN_CPrintf(RED, "Both real mode & protected mode support are disabled, exiting.\r\n");
        return 1;
    }

    if(MAIN_Options[OPT_SCLIST].value)
        aui.card_controlbits |= AUINFOS_CARDCNTRLBIT_TESTCARD; //note: this bit will make aui.card_handler == NULL and quit.
    if(MAIN_Options[OPT_SC].value)
        aui.card_select_index = MAIN_Options[OPT_SC].value;
    aui.card_select_config = MAIN_Options[OPT_OUTPUT].value;
    AU_init(&aui, &fm_aui, &mpu401_aui);
    if(!aui.card_handler)
        return 1;
    atexit(&MAIN_Cleanup);

    if(aui.card_irq > 15) //UEFI with CSM may have APIC enabled (16-31) - but we need read APIC, not implemented for now.
    {
        printf("Invalid Sound card IRQ: ");
        MAIN_CPrintf(RED, "%d", aui.card_irq);
        printf(", Trying to assign a valid IRQ...\n");
        aui.card_irq = pcibios_AssignIRQ(aui.card_pci_dev);
        if(aui.card_irq == 0xFF)
        {
            MAIN_CPrintf(RED, "Failed to assign a valid IRQ for sound card, abort.\n");
            return 1;
        }
        printf("Sound card IRQ assigned: ");
        MAIN_CPrintf(LIGHTGREEN, "%d", aui.card_irq);
        printf(".\n");
    }
    if(aui.card_irq == MAIN_Options[OPT_IRQ].value)
    {
        printf("Sound card IRQ %d conflict with options /i%d, abort.\n", aui.card_irq, aui.card_irq);
        printf("Please try use /i5 or /i7 switch, or disable some onboard devices in the BIOS settings to release IRQs.\n");
        return 1;
    }
    printf("Real mode support: ");
    MAIN_Print_Enabled_Newline(enableRM);

    printf("Protected mode support: ");
    MAIN_Print_Enabled_Newline(enablePM);

    if(enablePM) //prefer PM IO since there's no mode switch and thus more faster. previously QEMM IO was used to avoid bugs/crashes.
    {
        UntrappedIO_OUT_Handler = &HDPMIPT_UntrappedIO_Write;
        UntrappedIO_IN_Handler = &HDPMIPT_UntrappedIO_Read;
    }
    else
    {
        UntrappedIO_OUT_Handler = &QEMM_UntrappedIO_Write;
        UntrappedIO_IN_Handler = &QEMM_UntrappedIO_Read;
    }

    if(MAIN_Options[OPT_OPL].value)
    {
        if(fm_aui.fm && fm_aui.fm_port == 0x388)
            printf("Not installing IO port trap. Using hardware OPL3 at port 388.\n");

        const char *emutype = fm_aui.fm ? "hardware" : "emulation";
        char hwdesc[64];
        hwdesc[0] = '\0';
        if (fm_aui.fm)
          sprintf(hwdesc, "(%d:%s)", fm_aui.card_test_index, fm_aui.card_handler->shortname);
        printf("OPL3 %s%s at port 388: ", emutype, hwdesc);
        MAIN_Print_Enabled_Newline(true);
    }

#if SBEMU_VMPU
    if(MAIN_Options[OPT_MPUADDR].value && VMPU_ENABLED)
    {
#if MAIN_VMPU_HDPMI_MEMFIX
        MAIN_VMPU_FREEMEM();
#endif
        get_abs_path(MAIN_SoundFont, sizeof(MAIN_SoundFont), (const char*)MAIN_Options[OPT_VMPU_SF].value);
        if(!VMPU_Init(MAIN_Options[OPT_MPUADDR].value, &MAIN_Options[OPT_VMPU_VOICES].value,
                      aui.freq_card, MAIN_SoundFont))
        {
            MAIN_CPrintf(YELLOW, "Cannot initialize SoundFont %s. VMPU disabled.\n", MAIN_SoundFont);
            MAIN_Options[OPT_VMPU_VOICES].value = 0;
#if MAIN_VMPU_HDPMI_MEMFIX
            VMPU_Mem = malloc(MAIN_VMPU_MEMSIZE);
#endif
        }
        else
        {
            MAIN_CPrintf(LIGHTGRAY, "MPU voices: %d, SoundFont: ", VMPU_ENABLED);
            MAIN_CPrintf(LIGHTBLUE, "%s\n", MAIN_SoundFont);
        }
        MAIN_Options[OPT_VMPU_SF].value = (uintptr_t)MAIN_SoundFont;
    }
#endif
    if(MAIN_MPUActive(MAIN_Options))
    {
        if(!MAIN_InstallMPUPorts(MAIN_Options, TRAP_BOTH))
        {
            MAIN_CPrintf(RED, "Error: Failed installing MPU-401 IO port traps.\n");
            return 1;
        }

        const char *emutype = mpu401_aui.mpu401 ? "hardware" : "emulation";
        char hwdesc[64];
        hwdesc[0] = '\0';
        if (mpu401_aui.mpu401)
          sprintf(hwdesc, "(%d:%s)", mpu401_aui.card_test_index, mpu401_aui.card_handler->shortname);
        printf("MPU-401 UART %s%s at address %x: ",
               emutype, hwdesc, MAIN_Options[OPT_MPUADDR].value);
        MAIN_Print_Enabled_Newline(true);
    }

    VIRQ_Init();

    MAIN_SbemuExtFun.playback = &aui;
    MAIN_SbemuExtFun.RaiseIRQ = NULL;
    MAIN_SbemuExtFun.DMA_Size = &VDMA_GetCounter;
    MAIN_SbemuExtFun.DMA_Write = &VDMA_WriteData;
    SBEMU_Init(
        MAIN_Options[OPT_IRQ].value,
        MAIN_Options[OPT_DMA].value,
        MAIN_Options[OPT_HDMA].value,
        MAIN_SB_DSPVersion[MAIN_Options[OPT_TYPE].value],
        MAIN_Options[OPT_FIX_TC].value,
        &MAIN_SbemuExtFun);
    VDMA_Virtualize(MAIN_Options[OPT_DMA].value, TRUE);
    VDMA_Virtualize(MAIN_Options[OPT_HDMA].value, TRUE);
    {
      char hwdesc[64];
      hwdesc[0] = '\0';
      if (aui.pcm)
        sprintf(hwdesc, "(%d:%s)", aui.card_test_index, aui.card_handler->shortname);
      printf("SB %s%s emulation at address %x, IRQ %x, DMA %x: ",
             MAIN_SBTypeString[MAIN_Options[OPT_TYPE].value],
             hwdesc,
             MAIN_Options[OPT_ADDR].value,
             MAIN_Options[OPT_IRQ].value,
             MAIN_Options[OPT_DMA].value);
    }
    MAIN_Print_Enabled_Newline(true);

    return MAIN_Install(enableRM, enablePM);
}

//with the modified fork of HDPMI, HDPMI will route PM interrupts to IVT.
//IRQ routing path:
//PM: IDT -> PM handlers after SBEMU -> SBEMU MAIN_InterruptPM(*) -> PM handlers befoe SBEMU -> IVT -> SBEMU MAIN_InterruptRM(*) -> DPMI entrance -> IVT handlers before DPMI installed
//RM: IVT -> RM handlers before SBEMU -> SBEMU MAIN_InterruptRM(*) -> RM handlers after SBEMU -> DPMI entrance -> PM handlers after SBEMU -> SBEMU MAIN_InterruptPM(*) -> PM handlers befoe SBEMU -> IVT handlers before DPMI installed
//(*) means SBEMU might early terminate the calling chain if sound irq is handled (when MAIN_ISR_CHAINED==0).
//early terminating is OK because PCI irq are level triggered, IRQ signal will keep high (raised) unless the hardware IRQ is ACKed.

static void MAIN_InterruptPM()
{
    const uint8_t irq = PIC_GetIRQ();
    if(irq != aui.card_irq) //shared IRQ handled by other handlers(EOI sent) or new irq arrived after EOI but not for us
        return;

    //if(MAIN_InINT&MAIN_ININT_PM) return; //skip reentrance. go32 will do this so actually we don't need it
    //DBG_Log("INTPM %d\n", MAIN_InINT);
    MAIN_InINT |= MAIN_ININT_PM;

    //note: we have full control of the calling chain, if the irq belongs to the sound card,
    //we send EOI and skip calling the chain - it will be a little faster. if other devices raises irq at the same time,
    //the interrupt handler will entered again (not nested) so won't be a problem.
    //also we send EOI on our own and terminate, this doesn't rely on the default implementation in IVT - some platform (i.e. VirtualBox)
    //don't send EOI on default handler in IVT.
    //
    //it has one problem that if other drivers (shared IRQ) enables interrupts (because it needs wait or is time consuming)
    //then because we're still in MAIN_InterruptPM, so MAIN_InterruptPM is never entered again (guarded by go32 or MAIN_ININT_PM),
    //so the newly coming irq will never be processed and the IRQ will flood the system (freeze)
    //an alternative chained methods will EXIT MAIN_InterruptPM FIRST and calls next handler, which will avoid this case, see @MAIN_ISR_CHAINED
    //but we need a hack if the default handler in IVT doesn't send EOI or masks the irq - this is done in the RM final wrapper, see @DPMI_RMISR_ChainedWrapper

    //MAIN_IntContext.EFLAGS |= (MAIN_InINT&MAIN_ININT_RM) ? (MAIN_IntContext.EFLAGS&CPU_VMFLAG) : 0;
    HDPMIPT_GetInterrupContext(&MAIN_IntContext);
    if(/*!(MAIN_InINT&MAIN_ININT_RM) && */aui.card_handler->irq_routine && aui.card_handler->irq_routine(&aui)) //check if the irq belong the sound card
    {
        SETIF();
        MAIN_Interrupt();
        RESETIF();
        PIC_SendEOIWithIRQ(aui.card_irq); //some BIOS driver doesn't works well if not sending EOI, there's extra check for EOI in DPMI_RMISR_ChainedWrapper
    }
    #if !MAIN_ISR_CHAINED
    else
    {
        if(/*(MAIN_InINT&MAIN_ININT_RM) || */(MAIN_IntContext.EFLAGS&CPU_VMFLAG))
            DPMI_CallOldISR(&MAIN_IntHandlePM);
        else
            DPMI_CallOldISRWithContext(&MAIN_IntHandlePM, &MAIN_IntContext.regs);
        PIC_UnmaskIRQ(aui.card_irq);
    }
    #endif
    //DBG_Log("INTPME %d\n", MAIN_InINT);
    MAIN_InINT &= ~MAIN_ININT_PM;
}

static void MAIN_InterruptRM()
{
    const uint8_t irq = PIC_GetIRQ();
    if(irq != aui.card_irq) //shared IRQ handled by other handlers(EOI sent) or new irq arrived after EOI but not for us
        return;

    //if(MAIN_InINT&MAIN_ININT_RM) return; //skip reentrance. go32 will do this so actually we don't need it
    //DBG_Log("INTRM %d\n", MAIN_InINT);
    MAIN_InINT |= MAIN_ININT_RM;

    if(/*!(MAIN_InINT&MAIN_ININT_PM) && */aui.card_handler->irq_routine && aui.card_handler->irq_routine(&aui)) //check if the irq belong the sound card
    {
        MAIN_IntContext.regs = MAIN_RMIntREG;
        MAIN_IntContext.EFLAGS = MAIN_RMIntREG.w.flags | CPU_VMFLAG;
        SETIF();
        MAIN_Interrupt();
        RESETIF();
        PIC_SendEOIWithIRQ(aui.card_irq); //some BIOS driver doesn't works well if not sending EOI, there's extra check for EOI in DPMI_RMISR_ChainedWrapper
    }
    #if !MAIN_ISR_CHAINED
    else
    {
        DPMI_REG r = MAIN_RMIntREG; //don't modify MAIN_RMIntREG on hardware interrupt
        DPMI_CallRealModeOldISR(&MAIN_IntHandleRM, &r);
        PIC_UnmaskIRQ(aui.card_irq);
    }
    #endif
    //DBG_Log("INTRME %d\n", MAIN_InINT);
    MAIN_InINT &= ~MAIN_ININT_RM;
}

// Filter each part of a period at the rate that produced it.
static void MAIN_FinishPCM(int16_t* pcm, int frames, uint32_t rate)
{
    if(frames <= 0) return;
    MAIN_DacHold[0] = pcm[(frames-1)*2];
    MAIN_DacHold[1] = pcm[(frames-1)*2+1];
    MAIN_DacHoldOn = 1;
    MAIN_DCBlock(pcm, frames);
    if(MAIN_Options[OPT_FILT].value && rate < aui.freq_card-50 && rate <= MAIN_LPF_MAXRATE)
        MAIN_LPF_Process(pcm, frames, rate);
    else
        MAIN_LPFRate = 0;
}

// Fit the output to the writable part of the ring without changing the
// batch/period conversion ratio. A short period can split two batches.
static int MAIN_DirectPCM(int space)
{
    int period = aui.card_samples_per_int;
    int frames = SBEMU_TakeDirectTail(MAIN_PCM, space);
    int room = space - frames;
    if(room > 0 && period > 0 && period <= MAIN_PCM_SAMPLESIZE/2 - frames &&
       period - room <= SBEMU_DIRECT_TAIL_MAX)
    {
        int n = SBEMU_DrainDirect(MAIN_PCMResample, countof(MAIN_PCMResample));
        if(n)
        {
            cv_bits_n_to_m(MAIN_PCMResample, n, 1, 2);
            frames += mixer_speed_lq(MAIN_PCM + frames, MAIN_PCM_SAMPLESIZE/2 - frames,
                                     MAIN_PCMResample, n, 1, n, period);
            if(frames > space)
            {
                SBEMU_KeepDirectTail(MAIN_PCM + space, frames - space);
                frames = space;
            }
        }
    }
    if(frames)
        cv_channels_1_to_n(MAIN_PCM, frames, 2, 2);
    return frames;
}

#if SBEMU_VMPU
// The existing stereo signal already includes any PCM effects. Render
// FM once, preserve the solo gain, and scale both sides by the same factor
// only when the sum would clip. No allocation or floating point in this mix.
static void MAIN_MixFM(int samples, int held, int ml, int mr, int vl, int vr)
{
    OPL3EMU_GenSamples(MAIN_OPLPCM, samples);
    if(!OPL3EMU_GetMode())
        cv_channels_1_to_n(MAIN_OPLPCM, samples, 2, SBEMU_BITS/8);
    int audible = 0, peak = 32767;
    for(int i = 0; i < samples*2; ++i)
    {
        int x = MAIN_OPLPCM[i];
        audible |= x;
        x = (x + x*SBEMU_OPL_VOLUME_AMPLICATION/2) * SBEMU_OPL_RATIO;
        x = x * ((i&1) ? mr : ml)/256 * ((i&1) ? vr : vl)/256;
        MAIN_OPLPCM[i] = MAIN_Sat16(x);
        int sum = MAIN_PCM[i] + MAIN_OPLPCM[i];
        int mag = sum < 0 ? -sum-1 : sum;
        if(mag > peak) peak = mag;
    }
    if(!held) MAIN_OPLTail = audible ? MAIN_OPLTail - samples : 0;
    int gain = (32767 * 16384) / peak;
    for(int i = 0; i < samples*2; ++i)
        MAIN_PCM[i] = (int16_t)(((MAIN_PCM[i] + MAIN_OPLPCM[i]) * gain) >> 14);
}
#endif

// One address register wraps inside a fixed 64 KiB (byte) or 128 KiB
// (word) bank. The DSP block and the auto-init count have independent ends.
static inline void MAIN_DMARead(uint32_t dst, uint32_t offset, unsigned bytes)
{
    offset &= MAIN_DMA_Size - 1;
    unsigned first = min(bytes, MAIN_DMA_Size - offset);
    DPMI_LMemcpy(dst, MAIN_DMA_MappedAddr + offset, first);
    if(first < bytes)
        DPMI_LMemcpy(dst + first, MAIN_DMA_MappedAddr, bytes - first);
}

static void MAIN_Interrupt()
{
    if(!(aui.card_infobits&AUINFOS_CARDINFOBIT_PLAYING))
    {
        // A claimed card interrupt can still retire the final queued bytes.
        ser_service();
        return;
    }
    uint32_t isr_t0 = MAIN_TSC();
    ser_service();
#if SBEMU_VMPU
    {   // Estimate the VMPU time budget from groups of 32 audio IRQ intervals.
        static uint32_t last_t0, blk_sum, period_est, recovery_min;
        static uint8_t blk_n, have_t0, recovery_n; // maximum counts 32, 1 and 8
        const uint32_t nominal = 6000u * MAIN_CPUMHz;
        uint32_t d = isr_t0 - last_t0;
        last_t0 = isr_t0;
        // Do not budget a firmware/video stall or a catch-up interrupt
        // as synthesis time. Keep the last estimate across a discontinuity.
        if(!have_t0 || d < nominal/2 || d >= 2*nominal)
        {
            have_t0 = 1;
            recovery_n = 0;
            blk_n = 0;
            blk_sum = 0;
        }
        else
        {
            blk_sum += d;
            if(++blk_n >= 32)
            {
                uint32_t avg = blk_sum / 32;
                // A late IRQ on a block boundary can depress one average.
                // Lower the estimate immediately. Raise it only after eight
                // consecutive higher averages, by at most 1/64 of a period.
                if(!period_est || avg <= period_est)
                {
                    period_est = avg;
                    recovery_n = 0;
                }
                else
                {
                    if(!recovery_n || avg < recovery_min) recovery_min = avg;
                    if(++recovery_n == 8)
                    {
                        period_est = min(recovery_min, period_est + nominal/64);
                        recovery_n = 0;
                    }
                }
                blk_n = 0; blk_sum = 0;
            }
        }
        if(VMPU_ENABLED)
            VMPU_BeginPeriod(isr_t0, period_est ? min(period_est, nominal) : nominal);
    }
#endif

    if(SBEMU_IRQTriggered())
    {
        MAIN_InvokeIRQ(SBEMU_GetIRQ());
        SBEMU_SetIRQTriggered(FALSE);
    }
    int32_t vol_l, vol_r;
    int32_t voicevol_l, voicevol_r;
    int32_t midivol_l, midivol_r;
    int32_t cdvol; // 0-100 (percentage)
    static int32_t last_cdvol = -1;
    if(MAIN_Options[OPT_TYPE].value == 1 || MAIN_Options[OPT_TYPE].value == 3) //SB2.0 and before
    {
        vol_l = vol_r = (SBEMU_GetMixerReg(SBEMU_MIXERREG_MASTERVOL) >> 1)*256/7;
        voicevol_l = voicevol_r = (SBEMU_GetMixerReg(SBEMU_MIXERREG_VOICEVOL) >> 1)*256/3;
        midivol_l = midivol_r = (SBEMU_GetMixerReg(SBEMU_MIXERREG_MIDIVOL) >> 1)*256/7;
        cdvol = (SBEMU_GetMixerReg(SBEMU_MIXERREG_CDVOL) >> 1)*100/7;
    }
    else if(MAIN_Options[OPT_TYPE].value == 6) //SB16
    {
        // CT1745 5-bit controls attenuate by 2 dB per step. Odd entries
        // preserve the Q8 gains already verified for legacy 4-bit controls.
        static const uint16_t gain[32] = {
            0, 0, 0, 0, 1, 1, 1, 1, 1, 2, 2, 3, 3, 4, 5, 6,
            8, 10, 13, 16, 20, 26, 32, 41, 51, 64, 81, 102, 128, 162, 203, 256
        };
        vol_l = gain[SBEMU_GetMixerReg(SBEMU_MIXRREG_MASTERL) >> 3];
        vol_r = gain[SBEMU_GetMixerReg(SBEMU_MIXRREG_MASTERR) >> 3];
        voicevol_l = gain[SBEMU_GetMixerReg(SBEMU_MIXRREG_VOICEL) >> 3];
        voicevol_r = gain[SBEMU_GetMixerReg(SBEMU_MIXRREG_VOICER) >> 3];
        midivol_l = gain[SBEMU_GetMixerReg(SBEMU_MIXRREG_MIDIL) >> 3];
        midivol_r = gain[SBEMU_GetMixerReg(SBEMU_MIXRREG_MIDIR) >> 3];
        cdvol = (SBEMU_GetMixerReg(SBEMU_MIXERREG_CDSTEREO)>>4)*100/15; //4:4
    }
    else //SBPro
    {
        uint8_t master = SBEMU_GetMixerReg(SBEMU_MIXERREG_MASTERSTEREO);
        uint8_t voice = SBEMU_GetMixerReg(SBEMU_MIXERREG_VOICESTEREO);
        uint8_t midi = SBEMU_GetMixerReg(SBEMU_MIXERREG_MIDISTEREO);
        vol_l = (master >> 5)*256/7;
        vol_r = ((master >> 1)&7)*256/7;
        voicevol_l = (voice >> 5)*256/7;
        voicevol_r = ((voice >> 1)&7)*256/7;
        midivol_l = (midi >> 5)*256/7;
        midivol_r = ((midi >> 1)&7)*256/7;
        cdvol = (SBEMU_GetMixerReg(SBEMU_MIXERREG_CDSTEREO)>>5)*100/7;
    }

    // User comfort control, applied after the emulated SB voice mixer.
    // Do not attenuate OPL or the physical AC'97 master/headphone output.
    voicevol_l = voicevol_l * MAIN_Options[OPT_SFXVOL].value / 100;
    voicevol_r = voicevol_r * MAIN_Options[OPT_SFXVOL].value / 100;

    if (cdvol != last_cdvol) {
        // Apply CD-Audio volume to device mixer (CDDA mixing is handled purely on soundcard,
        // so plug in your 4-pin audio cable from the CD-ROM drive to the soundcard CD-IN)
#ifdef AU_CARDS_LINK_GEODE
        if(aui.card_handler == &GEODE_sndcard_info)
        {   //integer only (no x87 in the interrupt), bounded codec wait; retry next period if it did not finish
            if(GEODE_set_cdin_isr(&aui, cdvol))
                last_cdvol = cdvol;
        }
        else
#endif
        {
            AU_setmixer_one(&aui, AU_MIXCHAN_CDIN, MIXER_SETMODE_ABSOLUTE, cdvol);
            last_cdvol = cdvol;
        }
    }

    aui.card_outbytes = aui.card_dmasize;
    int samples = AU_cardbuf_space(&aui) / sizeof(int16_t) / SBEMU_CHANNELS; //16 bit, 2 channels
    //_LOG("samples:%d\n",samples);
    if(samples == 0)
        return;

    RESETIF();
    BOOL vmpu_active = VMPU_IsActive();
    SETIF();
    
    BOOL opl_keyon = MAIN_Options[OPT_OPL].value && OPL3EMU_IsActive();
    if(opl_keyon)
        MAIN_OPLTail = aui.freq_card * MAIN_OPL_TAIL_SECONDS;
    BOOL opl_active = MAIN_Options[OPT_OPL].value && (opl_keyon || MAIN_OPLTail > 0);
    BOOL digital = SBEMU_HasStarted();
    int direct;
    int dma = (SBEMU_GetBits() <= 8 /*|| MAIN_Options[OPT_TYPE].value < 6*/) ? SBEMU_GetDMA() : SBEMU_GetHDMA();
    int32_t DMA_Count = VDMA_GetAvailable(dma); //count in bytes
    MAIN_RSHQ = MAIN_Options[OPT_FILT].value == 2;
    // A paused block still owns the phase and the samples read ahead by HQ.
    if(!digital && !SBEMU_IsPaused()) { MAIN_LastSBRate = 0; MAIN_ResampleReset(); MAIN_LPFRate = 0; }
    if(digital && !DMA_Count)
        memset(MAIN_PCM, 0, samples * 2 * sizeof(*MAIN_PCM)); // keep other voices running
    else if(digital)
    {
        uint32_t DMA_Addr = VDMA_GetAddress(dma);
        int32_t DMA_Index = VDMA_GetIndex(dma);
        uint32_t SB_Bytes = SBEMU_GetSampleBytes();
        uint32_t SB_Pos = SBEMU_GetPos();
        int pos = 0, segment = 0;
        do
        {
            // A guest ISR can reprogram the DSP in the middle of this period.
            int bits = SBEMU_GetBits(), channels = SBEMU_GetChannels();
            int samplesize = max(1, bits/8);
            uint32_t SB_Rate = SBEMU_GetSampleRate();
            int format = bits | (channels << 8) | (SBEMU_IsSigned() << 10) | (MAIN_RSHQ << 11);
            if(MAIN_LastSBRate != SB_Rate || MAIN_LastPCMFormat != format)
            {
                if(pos > segment)
                    MAIN_FinishPCM(MAIN_PCM+segment*2, pos-segment, MAIN_LastSBRate);
                segment = pos;
                MAIN_ResampleReset();
                MAIN_LPFRate = 0;
                MAIN_LastSBRate = SB_Rate;
                MAIN_LastPCMFormat = format;
            }
            unsigned span = dma < 4 ? 65536u : 131072u;
            uint32_t bank = DMA_Addr & ~(span - 1);
            if(bank != MAIN_DMA_Addr || span != MAIN_DMA_Size ||
               (bank >= 0x100000 && !MAIN_DMA_MappedAddr))
            {
                if(MAIN_DMA_MappedAddr && MAIN_DMA_Addr >= 0x100000)
                    DPMI_UnmappMemory(MAIN_DMA_MappedAddr);
                MAIN_DMA_Addr = bank;
                MAIN_DMA_Size = span;
                MAIN_DMA_MappedAddr = bank < 0x100000 ? bank : DPMI_MapMemory(bank, span);
            }
            // Linear zero is valid for conventional memory only.
            BOOL accessible = bank < 0x100000 || MAIN_DMA_MappedAddr != 0;

            int count = samples-pos;
            BOOL resample = TRUE; // bypass only for identical rates
            const int want = count; //output frames still needed this interrupt
            if(SB_Rate != aui.freq_card)
                count = MAIN_ResampleNeed(count, SB_Rate, aui.freq_card); //exact source need
            else
                resample = FALSE;
            // DSP lengths count samples, not stereo frames. Render a trailing
            // half-frame locally without reading or charging the next block.
            int frameBytes = samplesize * channels;
            int available = SB_Pos < SB_Bytes ? min(DMA_Count, (int)(SB_Bytes-SB_Pos)) : 0;
            if(available <= 0) break;
            int limit = (available + frameBytes - 1) / frameBytes;
            count = min(count, limit);
            if(bits < 8 && count) //ADPCM 8bit
                count = max(1, count / (9 / bits));
            _LOG("samples:%d %d %d, %d %d, %d %d\n", samples, pos+count, count, DMA_Count, DMA_Index, SB_Bytes, SB_Pos);
            int frameData = count * frameBytes;
            int bytes = min(frameData, available);
            int chunk = bytes; // bytes charged to the current DMA lap

            {
                int16_t* pcm = resample ? MAIN_PCMResample+channels*MAIN_PCM_RESAMPLE_INTERPOLATION  : MAIN_PCM + pos*2;
                if(accessible && bytes)
                    MAIN_DMARead(DPMI_PTR2L(pcm), DMA_Addr + DMA_Index, bytes);
                else if(bytes)
                    memset(pcm, 0, bytes);
                // A DSP frame can straddle the auto-init reload. Finish only
                // this frame, never fetching a byte from the next DSP block.
                while(bits >= 8 && bytes < frameData && SB_Pos+bytes < SB_Bytes &&
                      chunk == DMA_Count && VDMA_GetAuto(dma))
                {
                    RESETIF();
                    DMA_Index = VDMA_SetIndexCounter(dma, DMA_Index+chunk, 0);
                    DMA_Count = VDMA_GetAvailable(dma);
                    SETIF();
                    chunk = min(DMA_Count, min(frameData-bytes, (int)(SB_Bytes-SB_Pos)-bytes));
                    if(!chunk) break;
                    uint8_t* dst = (uint8_t*)pcm + bytes;
                    if(accessible)
                        MAIN_DMARead(DPMI_PTR2L(dst), DMA_Addr + DMA_Index, chunk);
                    else
                        memset(dst, 0, chunk);
                    bytes += chunk;
                }
                if(bits < 8 && bytes) //ADPCM 8bit
                    count = SBEMU_DecodeADPCM((uint8_t*)(pcm), bytes);
                else if(bits == 8 && SBEMU_IsSigned()) //Geode: SB16 8-bit signed -> the unsigned the converter expects
                    for(int i = 0; i < bytes; ++i) ((uint8_t*)pcm)[i] ^= 0x80;
                else if(bits == 16 && !SBEMU_IsSigned()) //Geode: SB16 16-bit unsigned -> signed
                    for(int i = 0; i < bytes / 2; ++i) ((uint16_t*)pcm)[i] ^= 0x8000;
                // At this point 8-bit PCM is unsigned and 16-bit PCM is signed.
                if(bytes < frameData && bits >= 8)
                {
                    int complete = bytes - bytes % samplesize;
                    memset((uint8_t*)pcm + complete, bits == 8 ? 0x80 : 0, frameData - complete);
                }
                // An ADPCM reference byte consumes DMA input without producing PCM.
                if(count > 0 && samplesize != 2)
                    cv_bits_n_to_m(pcm, count*channels, samplesize, 2);
                // A failed map must not turn unsigned zero into full-scale
                // negative audio. Keep DSP/IRQ progress and the other voices.
                if(!accessible && count > 0)
                    memset(pcm, 0, count * channels * sizeof(*pcm));
                // At low rates the whole remainder may come from history.
                if(resample && (count > 0 || !bytes))
                {
                    #if MAIN_PCM_RESAMPLE_INTERPOLATION
                    for(int i = 0; i < channels; ++i)
                    {
                        MAIN_PCMResample[i] = MAIN_LastResample[i]; //put last sample at beginning for interpolation
                        MAIN_LastResample[i] = *(pcm + (count-1)*channels + i); //record last sample
                    }
                    count += channels;
                    #endif
                    count = MAIN_ResampleStream(MAIN_PCM+pos*2, MAIN_PCM_SAMPLESIZE-pos*2, want, MAIN_PCMResample, count, channels, SB_Rate, aui.freq_card);
                }
            }
            if(channels == 1) //should be the last step
                cv_channels_1_to_n(MAIN_PCM+pos*2, count, 2, 2);
            pos += count;
            if(!bytes) break; // history only, no DMA or DSP progress
            //_LOG("samples:%d %d %d\n", count, pos, samples);
            if(chunk)
            {
                RESETIF();
                DMA_Index = VDMA_SetIndexCounter(dma, DMA_Index+chunk, DMA_Count-chunk);
                SETIF();
                DMA_Count = VDMA_GetAvailable(dma);
            }
            SB_Pos = SBEMU_SetPos(SB_Pos+bytes);
            //_LOG("SB bytes: %d %d\n", SB_Pos, SB_Bytes);
            if(SB_Pos >= SB_Bytes)
            {
                //_LOG("INT:%d,%d,%d,%d\n",MAIN_SBBytes,SBEMU_GetSampleBytes(),MAIN_DMAIndex,DMA_Count);
                //_LOG("SBEMU: Auto: %d\n",SBEMU_GetAuto());
                if(!SBEMU_GetAuto())
                    SBEMU_Stop();
                SB_Pos = SBEMU_SetPos(0);

                MAIN_InvokeIRQ(SBEMU_GetIRQ());
                if(SB_Bytes <= 32) //detection routine?
                {
                    int c = SBEMU_GetDetectionCounter();
                    if(++c >= 256) //Miles Sound will "freeze" or crash when we continually send virtual interrupt to it, it seems it processes slow and virtual interrupt keeps happening until crash.
                        SBEMU_Stop(); //fix problem when Miles Sound using SB driver on SBPro emulation
                    SBEMU_SetDetectionCounter(c);
                    break; //fix crash in virtualbox.
                }

                SB_Bytes = SBEMU_GetSampleBytes();
                SB_Pos = SBEMU_GetPos();
                // The new transfer may use a different DMA controller.
                dma = SBEMU_GetBits() <= 8 ? SBEMU_GetDMA() : SBEMU_GetHDMA();
                DMA_Index = VDMA_GetIndex(dma);
                DMA_Count = VDMA_GetAvailable(dma);
                DMA_Addr = VDMA_GetAddress(dma);
                //_LOG("DMACount: %d, DMAIndex:%d, DMA_Addr:%x\n",DMA_Count, DMA_Index, DMA_Addr);
            }
            else if(!VDMA_GetAuto(dma))
                break; // preserve the cadence of a partial single-cycle block
            // The guest may have rearmed a single-cycle transfer in its IRQ.
            // An exhausted or masked controller already reports zero available.
        } while(DMA_Count > 0 && pos < samples && SBEMU_HasStarted());
        //_LOG("digital end %d %d\n", samples, pos);
        //for(int i = pos; i < samples; ++i)
        //    MAIN_PCM[i*2+1] = MAIN_PCM[i*2] = 0;
        samples = min(samples, pos);
        MAIN_FinishPCM(MAIN_PCM+segment*2, samples-segment, MAIN_LastSBRate);
    }
    else if((direct = MAIN_DirectPCM(samples)) != 0)
    {
        samples = direct;
        digital = TRUE;
    }
    else if(MAIN_DacHoldOn) //Geode: the held DAC level, through the same gains as the DMA stream
    {
        for(int i = 0; i < samples; ++i)
        {
            MAIN_PCM[i*2] = MAIN_DacHold[0];
            MAIN_PCM[i*2+1] = MAIN_DacHold[1];
        }
        MAIN_DCBlock(MAIN_PCM, samples);
        //the blocker has settled: stop mixing the held level (its state stays, so the next block continues smoothly)
        if(llabs(MAIN_DCy1[0]) < 65536 && llabs(MAIN_DCy1[1]) < 65536)
            MAIN_DacHoldOn = 0;
        digital = TRUE;
    }
    else if(!opl_active && !vmpu_active)
    {
        _LOG("muted\n");
        memset(MAIN_PCM, 0, samples*sizeof(int16_t)*2); //output muted samples.
    }

    /* A real Sound Blaster keeps DMA and IRQ progress running while the DAC
       speaker is disabled, but does not route those samples to its output.
       Some old players start their DMA engine during initialization and only
       issue D1 when valid music is ready. */
    if(digital && MAIN_Options[OPT_TYPE].value != 6 && !SBEMU_GetDACSpeaker()) //SB16 ignores D1/D3 (as DOSBox)
        memset(MAIN_PCM, 0, samples*sizeof(int16_t)*2);

    /* /SWAP=1: mirror the digital PCM only, before the SB voice L/R gains (what
       the upstream build switch SBEMU_SWAP_STEREO did; for games written for
       the reversed stereo of the SB Pro). FM and MIDI keep their sides. */
    if(digital && MAIN_Options[OPT_SWAP].value == 1)
        for(int i = 0; i < samples*2; i+=2)
        {
            int16_t x = MAIN_PCM[i]; MAIN_PCM[i] = MAIN_PCM[i+1]; MAIN_PCM[i+1] = x;
        }

    if(opl_active && !fm_aui.fm
        && !vmpu_active // The combined path runs after the MIDI render.
    )
    {
        int16_t* pcm = digital ? MAIN_OPLPCM : MAIN_PCM;
        OPL3EMU_GenSamples(pcm, samples); //will generate samples*2 if stereo
        if(!OPL3EMU_GetMode()) //always use 2 channels, convert opl2 samples to 2 channel
            cv_channels_1_to_n(pcm, samples, 2, SBEMU_BITS/8);
        if(!opl_keyon)
        {   //release tail: stop early once the chip is fully silent
            int silent = 1;
            for(int i = 0; i < samples*2 && silent; ++i)
                if(pcm[i]) silent = 0;
            MAIN_OPLTail = silent ? 0 : MAIN_OPLTail - samples;
        }

        if(digital)
        {
            for(int i = 0; i < samples*2; i+=2)
            {
                #if !SBEMU_LINEAR_MIX
                // https://stackoverflow.com/questions/12089662/mixing-16-bit-linear-pcm-streams-and-avoiding-clipping-overflow
                int pcm_l = MAIN_PCM[i], pcm_r = MAIN_PCM[i+1];
                #if SBEMU_SWAP_STEREO
                {int x = pcm_l; pcm_l = pcm_r; pcm_r = x;}
                #endif
                int la = pcm_l * voicevol_l/256 + 32768;
                int ra = pcm_r * voicevol_r/256 + 32768;
                int lb = (int)((MAIN_OPLPCM[i]+MAIN_OPLPCM[i]*SBEMU_OPL_VOLUME_AMPLICATION/2) * midivol_l/256) + 32768;
                int rb = (int)((MAIN_OPLPCM[i+1]+MAIN_OPLPCM[i+1]*SBEMU_OPL_VOLUME_AMPLICATION/2) * midivol_r/256) + 32768;
                int l = (la < 32768 || lb < 32768) ? (la*lb/32768) : ((la+lb)*2 - la*lb/32768 - 65536);
                if(l == 65536) l = 65535;
                int r = (ra < 32768 || rb < 32768) ? (ra*rb/32768) : ((ra+rb)*2 - ra*rb/32768 - 65536);
                if(r == 65536) r = 65535;
                MAIN_PCM[i] = (l - 32768) * vol_l/256;
                MAIN_PCM[i+1] = (r - 32768) * vol_r/256;
                
                #else //simple average: sounds the same as DOSBox

                int pcm_l = MAIN_PCM[i], pcm_r = MAIN_PCM[i+1];
                #if SBEMU_SWAP_STEREO
                {int x = pcm_l; pcm_l = pcm_r; pcm_r = x;}
                #endif
                int la = pcm_l * voicevol_l/256; //SFX PCM
                int ra = pcm_r * voicevol_r/256;

                // Keep the FM branch free of dry digital PCM. A copy here
                // bypasses the voice L/R gains and collapses panned effects.
                int lb = (int)((MAIN_OPLPCM[i]+MAIN_OPLPCM[i]*SBEMU_OPL_VOLUME_AMPLICATION/2) * midivol_l/256); //OPL PCM
                int rb = (int)((MAIN_OPLPCM[i+1]+MAIN_OPLPCM[i+1]*SBEMU_OPL_VOLUME_AMPLICATION/2) * midivol_r/256);
                int l = (la*SBEMU_LINEAR_MIX_COMBINED_SFX_RATIO/SBEMU_LINEAR_MIX_FRACTION + lb*SBEMU_OPL_RATIO) * vol_l/256;
                int r = (ra*SBEMU_LINEAR_MIX_COMBINED_SFX_RATIO/SBEMU_LINEAR_MIX_FRACTION + rb*SBEMU_OPL_RATIO) * vol_r/256;
                MAIN_PCM[i] = MAIN_Sat16(l);
                MAIN_PCM[i+1] = MAIN_Sat16(r);
                #endif
            }
        }
        else for(int i = 0; i < samples*2; i+=2) //MAIN_PCM is opl here
        {
            MAIN_PCM[i] = MAIN_Sat16((MAIN_PCM[i] + MAIN_PCM[i]*SBEMU_OPL_VOLUME_AMPLICATION/2) * SBEMU_OPL_RATIO * midivol_l/256 * vol_l/256);
            MAIN_PCM[i+1] = MAIN_Sat16((MAIN_PCM[i+1] + MAIN_PCM[i+1]*SBEMU_OPL_VOLUME_AMPLICATION/2) * SBEMU_OPL_RATIO * midivol_r/256 * vol_r/256);
        }
    }
    else if(digital)
        for(int i = 0; i < samples*2; i+=2)
        {
            int16_t l = MAIN_PCM[i];
            int16_t r = MAIN_PCM[i+1];
            #if SBEMU_SWAP_STEREO
            {int x = l; l = r; r = x;}
            #endif
            MAIN_PCM[i] = MAIN_Sat16(l * voicevol_l/256 * vol_l/256 * SBEMU_SFX_RATIO);
            MAIN_PCM[i+1] = MAIN_Sat16(r * voicevol_r/256 * vol_r/256 * SBEMU_SFX_RATIO);
        }

#if SBEMU_VMPU
    BOOL mixed_fm = FALSE;
    if(MAIN_FMHoldoff) --MAIN_FMHoldoff;
    if(vmpu_active)
    {
        RESETIF();
        VMPU_GenSamples(MAIN_PCM, samples, aui.freq_card, digital);
        SETIF();

        // Keep MIDI and PCM deadlines first. Admit a light melodic FM part
        // only in a normal period with at least 60% of the ISR budget left.
        if(opl_active && !fm_aui.fm && !MAIN_FMHoldoff && samples > 0 && samples <= 288 &&
           MAIN_CPUMHz >= 350)
        {
            unsigned keys = OPL3EMU_IsActive();
            unsigned more = keys & (keys - 1);
            more &= more - 1; // remove the first two melodic keys
            unsigned third = more & (more - 1);
            // Reserve another 0.9 ms of headroom for a third or fourth key.
            if(!(keys & 0x80000000u) && !(third & (third - 1)) &&
               (!more || MAIN_CPUMHz >= 450) &&
               MAIN_TSC() - isr_t0 < (more ? 1500u : 2400u) * MAIN_CPUMHz)
            {
                MAIN_MixFM(samples, opl_keyon, midivol_l, midivol_r, vol_l, vol_r);
                mixed_fm = TRUE;
                // Avoid repeated excursions when a patch has costly tails.
                if(MAIN_TSC() - isr_t0 > 4800u * MAIN_CPUMHz)
                    MAIN_FMHoldoff = 32;
            }
        }
    }
    if(samples > 0 && VMPU_ENABLED)
        OPL3EMU_MidiPeriod(vmpu_active && MAIN_Options[OPT_OPL].value &&
                           !fm_aui.fm && !mixed_fm ? samples : 0, opl_active);
#endif

#if SBEMU_PCSPEAKER
    // Mix PC Speaker output on top of whatever is already in MAIN_PCM.
    // VPCSPEAKER_GenSamples() uses additive saturating mix (domix=1), so it is
    // safe even when the SB/OPL stream is currently silent.
    if(VPCSPEAKER_IsActive())
    {
        VPCSPEAKER_GenSamples(MAIN_PCM, samples, aui.freq_card, /*domix=*/1);
    }
#endif

    samples *= 2; //to stereo

    aui.samplenum = samples;
    /* /SWAP=2: mirror the finished mix (PCM, FM and MIDI), for a reversed jack. */
    if(MAIN_Options[OPT_SWAP].value == 2)
        for(int i = 0; i < samples; i+=2) //samples counts int16 values here
        {
            int16_t x = MAIN_PCM[i]; MAIN_PCM[i] = MAIN_PCM[i+1]; MAIN_PCM[i+1] = x;
        }
    aui.pcm_sample = MAIN_PCM;
    AU_writedata(&aui);

    {
        uint32_t dt = MAIN_TSC() - isr_t0;
        if(dt > MAIN_IsrMax) MAIN_IsrMax = dt;
        MAIN_IsrSum += dt;
        ++MAIN_IsrCount;
    }
    //_LOG("MAIN INT END\n");
}

// Always start with fresh flags and register values, including on a retry.
static int MAIN_TSRSettings(int id, int fn, struct MAIN_OPT *opt)
{
    DPMI_REG r = {0};
    r.h.ah = id;
    r.h.al = fn;
    r.d.ebx = DPMI_PTR2L(opt);
    r.d.ecx = sizeof(MAIN_Options);
    if(DPMI_CallRealModeINT(MAIN_TSR_INT, &r) != 0) return -1;
    return (r.w.flags & CPU_CFLAG) ? 1 : 0;
}

void MAIN_TSR_InstallationCheck()
{
    for(int i = MAIN_TSR_INTSTART_ID; i <= 0xFF; ++i)
    { //detect TSR existence
        DPMI_REG r = {0};
        r.h.ah = i;
        DPMI_CallRealModeINT(MAIN_TSR_INT, &r);
        if(r.h.al == 0)
            continue;
        //printf("DOSID:%x\n", DPMI_SEGOFF2L(r.w.dx, r.w.di));
        if(DPMI_LMemcmp(DPMI_SEGOFF2L(r.w.dx, r.w.di), DPMI_PTR2L((char*)MAIN_ISR_DOSID_String), 16) == 0)
        {
            printf("SBGEODE is active.\n"); /* Geode: the resident label MAIN_ISR_DOSID_String stays "Crazii  SBEMU" */

            //note: copy array won't copy string pointers in the array, don't reference them, use string in MAIN_Options.
            //except for MAIN_SETCMD_STR, they are converted to linear addresses.
            struct MAIN_OPT* opt = (struct MAIN_OPT*)alloca(sizeof(MAIN_Options));
            if(MAIN_TSRSettings(i, 1, opt))
            {
                MAIN_CPrintf(RED, "Failed to get SBEMU TSR information.\n");
                exit(-1);
            }

#ifdef __DJ2__
            if((MAIN_Options[OPT_XMSLOW].setcmd & MAIN_SETCMD_SET) &&
               MAIN_Options[OPT_XMSLOW].value != opt[OPT_XMSLOW].value)
            {
                MAIN_CPrintf(RED, "/XMSLOW is fixed at installation. Reboot DOS to change it.\n");
                exit(1);
            }
#endif
#if SBEMU_VMPU
            BOOL needBank = !(opt[OPT_VMPU_SF].setcmd & MAIN_SETCMD_CACHED);
#endif
            char original[128];
            MAIN_FormatBlaster(original, opt);
            for(int j = 0; j < OPT_COUNT; ++j)
            {
                if(!(MAIN_Options[j].setcmd&MAIN_SETCMD_SET) || (MAIN_Options[j].setcmd&MAIN_SETCMD_HIDDEN))
                    continue;
                if((MAIN_Options[j].setcmd&MAIN_SETCMD_STR) && 
                    ( (MAIN_Options[j].setcmd&MAIN_SETCMD_STRCS) && DPMI_LStrcmp(opt[j].value, DPMI_PTR2L((char*)MAIN_Options[j].value)) != 0
                        || DPMI_LStricmp(opt[j].value, DPMI_PTR2L((char*)MAIN_Options[j].value)) != 0 ) )
                {
                    uint32_t len = DPMI_LStrlen(opt[j].value);
                    char* buf = alloca(len);
                    DPMI_LMemcpy(DPMI_PTR2L(buf), opt[j].value, len);
                    MAIN_CPrintf(WHITE, "%8s", MAIN_Options[j].option); MAIN_CPrintf(LIGHTGRAY, " changed from ");
                    MAIN_CPrintf(RED, "%s", buf); MAIN_CPrintf(LIGHTGRAY, " to "); MAIN_CPrintf(LIGHTGREEN, "%s\n", (const char*)MAIN_Options[j].value);
                    opt[j].value = DPMI_PTR2L((char*)MAIN_Options[j].value);
#if SBEMU_VMPU
                    if(j == OPT_VMPU_SF) needBank = TRUE;
#endif
                }
                else if(!(MAIN_Options[j].setcmd&MAIN_SETCMD_STR) && MAIN_Options[j].value != opt[j].value)
                {
                    int radix10 = MAIN_Options[j].setcmd&MAIN_SETCMD_BASE10;
                    MAIN_CPrintf(WHITE, "%8s", MAIN_Options[j].option); MAIN_CPrintf(LIGHTGRAY, " changed from ");
                    MAIN_CPrintf(RED, radix10 ? "%d" : "%x", opt[j].value); MAIN_CPrintf(LIGHTGRAY, " to ");
                    MAIN_CPrintf(LIGHTGREEN, radix10 ? "%d\n" : "%x\n", MAIN_Options[j].value);
                    opt[j].value = MAIN_Options[j].value;
                }
            }

            MAIN_NormalizeHDMA(opt);
            // Check the exact merged value, including T5 -> T4 and shared DMA.
            // A dry run never changes COMMAND.COM, even if 02h later refuses.
            const BOOL publish = MAIN_BlasterRequested();
            struct DOS_Environment env = {0};
            char requested[128];
            MAIN_FormatBlaster(requested, opt);
            if(publish && (DOS_OpenEnvironment(&env) ||
               DOS_EditEnvironment(&env, "BLASTER", requested, TRUE, FALSE)))
            {
                MAIN_CPrintf(RED, "Cannot update BLASTER. TSR settings unchanged.\n");
                exit(1);
            }
#if SBEMU_VMPU //special handling for VMPU. the TSR has freed its RM translation buffer so it cannot do IO in PM.
            opt[OPT_VMPU_SFBUF].value = 0;
            if(needBank && opt[OPT_VMPU_VOICES].value && opt[OPT_MPUADDR].value)
            {
                char path[_MAX_PATH], sf[_MAX_PATH];
                uint32_t slen = DPMI_LStrlen(opt[OPT_VMPU_SF].value);
                if(slen <= 1 || slen > sizeof(sf))
                {
                    MAIN_CPrintf(RED, "Invalid SoundFont path.\n");
                    exit(-1);
                }
                DPMI_LMemcpy(DPMI_PTR2L(sf), opt[OPT_VMPU_SF].value, slen);
                uint32_t len = 0;
                void* sf_data = load_file(get_abs_path(path, sizeof(path), sf), sizeof(uint32_t), &len); //freed on exit
                if(!sf_data)
                {
                    MAIN_CPrintf(RED, "Failed to load Soundfont file to memory: %s\n", path); //OOM? should be streaming but unable to do that.
                    exit(-1);
                }
                *(uint32_t*)sf_data = len;
                opt[OPT_VMPU_SFBUF].value = DPMI_PTR2L(sf_data);
            }
#endif

            // /R is a one-shot command, not a resident setting.
            opt[OPT_RESET].value = MAIN_Options[OPT_RESET].value;
            if(opt[OPT_RESET].value)
                printf("Resetting sound card driver...\n");
            printf("\n");

            int status = MAIN_TSRSettings(i, 2, opt);
            if(status > 0)
            {
                MAIN_CPrintf(RED, "Failed to update settings to SBEMU TSR.\n");
                exit(-1);
            }
            BOOL vcpiFailed = FALSE;
            if(!status && (MAIN_Options[OPT_NOVCPI].setcmd&MAIN_SETCMD_SET))
            {
                printf("VCPI (JEMM): ");
                if(MAIN_JemmSetNoVCPI(MAIN_Options[OPT_NOVCPI].value) >= 0)
                    MAIN_CPrintf(LIGHTGREEN, "%s.\n", MAIN_Options[OPT_NOVCPI].value ? "off" : "on");
                else
                {
                    MAIN_CPrintf(LIGHTRED, "JEMM VCPI update failed or unconfirmed. Check VCPI separately.\n");
                    vcpiFailed = TRUE;
                }
            }

            // Only 01h is safe to repeat. A second 02h could restart the card
            // or reload a bank. A failed read may also overwrite the buffer.
            BOOL confirmed = !MAIN_TSRSettings(i, 1, opt) || !MAIN_TSRSettings(i, 1, opt);
            char actual[128];
            if(confirmed) MAIN_FormatBlaster(actual, opt);
            if(status < 0 && !confirmed)
            {
                MAIN_CPrintf(RED, "TSR update status unknown. BLASTER unchanged.\n");
                exit(2);
            }
            // On a successful 02h the six BLASTER fields are committed exactly
            // as submitted. Prefer actual readback for older residents.
            BOOL warning = status < 0 || (confirmed && strcmp(requested, actual) != 0);
            // An undelivered request or an old TSR that silently refused it
            // must not overwrite an existing user-supplied environment.
            BOOL unchanged = warning && !strcmp(original, actual);
            if(publish && !unchanged && DOS_EditEnvironment(&env, "BLASTER", confirmed ? actual : requested, TRUE, TRUE))
            {
                MAIN_CPrintf(RED, "TSR may have changed. Could not synchronize BLASTER.\n");
                exit(2);
            }
            free(env.data);
            if(!confirmed)
            {
                MAIN_CPrintf(YELLOW, "TSR accepted the update, but readback failed.\n");
                exit(2);
            }
            if(warning)
                MAIN_CPrintf(YELLOW, "TSR update not confirmed as requested. Showing actual settings.\n");
#ifdef AU_CARDS_LINK_GEODE
            printf("On Geode, /K and /O are saved for compatibility. Output stays at 48000 Hz.\n");
#endif
            printf("Current settings:\n");
            for(int i = OPT_Help+1; i < OPT_COUNT; ++i)
            {
                if(i == OPT_NOVCPI) continue; // external action, not live Jemm state
                if(!(MAIN_Options[i].setcmd&MAIN_SETCMD_HIDDEN))
                {
                    if((MAIN_Options[i].setcmd&MAIN_SETCMD_STR))
                    {
                        uint32_t len = DPMI_LStrlen(opt[i].value);
                        char* buf = alloca(len);
                        DPMI_LMemcpy(DPMI_PTR2L(buf), opt[i].value, len);
                        printf("%-8s: %s\n", MAIN_Options[i].option, buf);
                    }
                    else
                        printf( (MAIN_Options[i].setcmd&MAIN_SETCMD_BASE10) ? "%-8s: %d\n":"%-8s: %x\n", MAIN_Options[i].option, opt[i].value);
                }
            }
            exit((warning || vcpiFailed) ? 2 : 0);
        }
    }
}

static void MAIN_TSR_Dispatch(void)
{
    if(MAIN_TSRREG.h.ah != MAIN_TSR_INT_FNO)
    {
        //DBG_Log("chain %x ",MAIN_TSRREG.d.eax);
        //DBG_DumpREG(&MAIN_TSRREG);
        DPMI_CallRealModeOldISR(&MAIN_TSRIntHandle, &MAIN_TSRREG);
        return;
    }
    //DBG_Log("call tsr\n");
    switch(MAIN_TSRREG.h.al)
    {
        case 0x00:  //AMIS installation check
            MAIN_TSRREG.h.al = 0xFF;
            MAIN_TSRREG.w.cx = 0x0100; //bcd version
            MAIN_TSRREG.w.dx = (MAIN_ISR_DOSID&0xFFFF); //a real mode string buffer of identification: segment
            MAIN_TSRREG.w.di = 0; //offset
        return;
        case 0x01: //query
        {
            if(MAIN_TSRREG.d.ecx != sizeof(MAIN_Options)) //different version of SBEMU?
            {
                MAIN_TSRREG.w.flags |= CPU_CFLAG;
                return;
            }
            MAIN_TSRREG.w.flags &= ~CPU_CFLAG;
#if SBEMU_VMPU
            if(VMPU_HasBank()) MAIN_Options[OPT_VMPU_SF].setcmd |= MAIN_SETCMD_CACHED;
            else MAIN_Options[OPT_VMPU_SF].setcmd &= ~MAIN_SETCMD_CACHED;
#endif
            //convert string to linear addr, for the SBEMU client to access
            for(int i = 0; i < countof(MAIN_Options); ++i)
            {
                if((MAIN_Options[i].setcmd&MAIN_SETCMD_STR))
                    MAIN_Options[i].value = DPMI_PTR2L((char*)MAIN_Options[i].value);
            }
            DPMI_LMemcpy(MAIN_TSRREG.d.ebx, DPMI_PTR2L(MAIN_Options), sizeof(MAIN_Options));

            for(int i = 0; i < countof(MAIN_Options); ++i) //convert back
            {
                if((MAIN_Options[i].setcmd&MAIN_SETCMD_STR))
                    MAIN_Options[i].value = (uintptr_t)DPMI_L2PTR(MAIN_Options[i].value);
            }
        }
        return;
        case 0x03: //read-only Geode telemetry, BX=selector
        {
#ifdef AU_CARDS_LINK_GEODE
            uint32_t value;
            if(aui.card_handler == &GEODE_sndcard_info)
            {
                if(MAIN_TSRREG.w.bx >= 0x40 && MAIN_TSRREG.w.bx <= 0x4c)
                    value = ser_metric(MAIN_TSRREG.w.bx-0x40);
                else if(MAIN_TSRREG.w.bx == 8)
                    value = MAIN_VirtualIRQCount;
                else if(MAIN_TSRREG.w.bx == 11)
                    value = MAIN_IsrMax;
                else if(MAIN_TSRREG.w.bx == 12)
                    value = MAIN_IsrCount ? (uint32_t)(MAIN_IsrSum / MAIN_IsrCount) : 0;
                else if(MAIN_TSRREG.w.bx == 13)
                    value = (uint32_t)MAIN_IsrCount;
                else if(MAIN_TSRREG.w.bx == 24)
                    value = SBEMU_GetUnknownCommands();
#if SBEMU_VMPU
                else if((MAIN_TSRREG.w.bx >= 14 && MAIN_TSRREG.w.bx <= 22) ||
                        (MAIN_TSRREG.w.bx >= 27 && MAIN_TSRREG.w.bx <= 29))
                {
                    // 23..26 belong to the hardware driver and DSP.
                    int selector = MAIN_TSRREG.w.bx - (MAIN_TSRREG.w.bx >= 27 ? 18 : 14);
                    if(!VMPU_Telemetry(selector, &value))
                    {
                        MAIN_TSRREG.w.flags |= CPU_CFLAG;
                        return;
                    }
                }
#endif
                else if(MAIN_TSRREG.w.bx >= OPL_MIDI_SKIPPED && MAIN_TSRREG.w.bx < OPL_MIDI_END)
                    value = OPL3EMU_MidiCounter(MAIN_TSRREG.w.bx);
                else if(!GEODE_telemetry_read(&aui, MAIN_TSRREG.w.bx, &value))
                {
                    MAIN_TSRREG.w.flags |= CPU_CFLAG;
                    return;
                }
                MAIN_TSRREG.d.eax = value;
                MAIN_TSRREG.d.edx = 0x47454f31UL; // "GEO1" capability tag
                MAIN_TSRREG.w.flags &= ~CPU_CFLAG;
                return;
            }
#endif
            MAIN_TSRREG.w.flags |= CPU_CFLAG;
            return;
        }
        case 0x02: //set
        {
            if(MAIN_TSRREG.d.ecx != sizeof(MAIN_Options)) //different version of SBEMU?
            {
                MAIN_TSRREG.w.flags |= CPU_CFLAG;
                return;
            }
            MAIN_TSRREG.w.flags &= ~CPU_CFLAG;

            struct MAIN_OPT* _opt = (struct MAIN_OPT*)alloca(sizeof(MAIN_Options));
            DPMI_LMemcpy(DPMI_PTR2L(_opt), MAIN_TSRREG.d.ebx, sizeof(MAIN_Options));
#ifdef __DJ2__
            if(_opt[OPT_XMSLOW].value != MAIN_Options[OPT_XMSLOW].value)
            {
                MAIN_TSRREG.w.flags |= CPU_CFLAG;
                return;
            }
#endif

            if(MAIN_InvalidOption(_opt, TRUE) != OPT_COUNT || _opt[OPT_IRQ].value == aui.card_irq)
            {
                MAIN_TSRREG.w.flags |= CPU_CFLAG;
                return;
            }
            _opt[OPT_OPL].value = !!_opt[OPT_OPL].value;
            _opt[OPT_PM].value = _opt[OPT_PM].value && MAIN_HDPMI_Present;
            _opt[OPT_RM].value = _opt[OPT_RM].value && MAIN_QEMM_Present;
            if(!_opt[OPT_PM].value && !_opt[OPT_RM].value)
            {
                MAIN_TSRREG.w.flags |= CPU_CFLAG;
                return;
            }
            unsigned modes = 0;
            if(_opt[OPT_RM].value != MAIN_Options[OPT_RM].value) modes |= TRAP_RM;
            if(_opt[OPT_PM].value != MAIN_Options[OPT_PM].value) modes |= TRAP_PM;
            unsigned sound = modes, mpu = modes;
            if(_opt[OPT_OPL].value != MAIN_Options[OPT_OPL].value ||
               _opt[OPT_ADDR].value != MAIN_Options[OPT_ADDR].value)
                sound = TRAP_BOTH;
            if(_opt[OPT_MPUADDR].value != MAIN_Options[OPT_MPUADDR].value ||
               _opt[OPT_MPUCOMPORT].value != MAIN_Options[OPT_MPUCOMPORT].value)
                mpu = TRAP_BOTH;
#if SBEMU_VMPU
            if(MAIN_MidiConflict(_opt))
            {
                MAIN_TSRREG.w.flags |= CPU_CFLAG;
                return;
            }
            if(!!_opt[OPT_VMPU_VOICES].value != !!VMPU_ENABLED) mpu = TRAP_BOTH;
#endif
            // An unchanged COM number still uses the base configured earlier,
            // even if another program has since modified the BIOS table.
            int debugBase = ser_current_base(SBEMU_SERIAL_TYPE_DBG);
            int midiBase = ser_current_base(SBEMU_SERIAL_TYPE_MIDI);
            if(_opt[OPT_DEBUG_OUTPUT].value != MAIN_Options[OPT_DEBUG_OUTPUT].value)
                debugBase = ser_resolve(SBEMU_SERIAL_TYPE_DBG, _opt[OPT_DEBUG_OUTPUT].value);
            if(_opt[OPT_MPUCOMPORT].value != MAIN_Options[OPT_MPUCOMPORT].value)
                midiBase = ser_resolve(SBEMU_SERIAL_TYPE_MIDI, _opt[OPT_MPUCOMPORT].value);
            if(debugBase < 0 || midiBase < 0 || MAIN_PortConflict(_opt, midiBase, debugBase))
            {
                MAIN_TSRREG.w.flags |= CPU_CFLAG;
                return;
            }
            const BOOL changeDebug = debugBase != ser_current_base(SBEMU_SERIAL_TYPE_DBG)
#if MPU_DEBUG
                || !!_opt[OPT_MDBG].value != !!MAIN_Options[OPT_MDBG].value
#endif
                ;
            if(!ser_can_change(midiBase,
                _opt[OPT_MPUADDR].value != MAIN_Options[OPT_MPUADDR].value, changeDebug))
            {
                MAIN_TSRREG.w.flags |= CPU_CFLAG;
                return;
            }
            // The old options remain authoritative until every host accepts.
            // Keep a previously masked IRQ masked, including across a failed undo.
            const int irq = aui.card_irq;
            if(!PIC_MaskIRQ(irq)) MAIN_ResumeIRQ = TRUE;
#ifdef DJGPP
            unsigned char fpustate[108];
            asm volatile("fsave %0\n\t finit":"=m"(fpustate));
#endif
            BOOL ready = MAIN_Rollback();
            if(!ready)
            {
                MAIN_TSRREG.w.flags |= CPU_CFLAG;
                goto finish;
            }
            BOOL outputChanged = _opt[OPT_OUTPUT].value != MAIN_Options[OPT_OUTPUT].value ||
                _opt[OPT_RATE].value != MAIN_Options[OPT_RATE].value;
#ifdef AU_CARDS_LINK_GEODE
            // Geode has fixed 48 kHz output and no /O routing. Keep the
            // requested values in MAIN_Options without disturbing BM0 or FM.
            if(aui.card_handler == &GEODE_sndcard_info) outputChanged = FALSE;
#endif
            const BOOL restartAudio = _opt[OPT_RESET].value || outputChanged;
            _opt[OPT_RESET].value = 0;
            const BOOL resetOPL = restartAudio || _opt[OPT_OPLQ].value != MAIN_Options[OPT_OPLQ].value ||
                (!_opt[OPT_OPL].value && MAIN_Options[OPT_OPL].value);
            const BOOL resetDSP = _opt[OPT_DMA].value != MAIN_Options[OPT_DMA].value ||
                _opt[OPT_HDMA].value != MAIN_Options[OPT_HDMA].value ||
                _opt[OPT_IRQ].value != MAIN_Options[OPT_IRQ].value ||
                _opt[OPT_TYPE].value != MAIN_Options[OPT_TYPE].value ||
                _opt[OPT_FIX_TC].value != MAIN_Options[OPT_FIX_TC].value;
            // Never redirect a live block or detach the ports needed to finish it.
            if(SBEMU_PCMInUse() && (resetDSP || sound || restartAudio ||
               _opt[OPT_VIRQ].value != MAIN_Options[OPT_VIRQ].value))
            {
                MAIN_TSRREG.w.flags |= CPU_CFLAG;
                goto finish;
            }
            BOOL ok = MAIN_PrepareTraps(_opt, modes, sound, mpu);
#if SBEMU_VMPU
            struct MAIN_BankChange bank = {0};
            if(ok) ok = MAIN_PrepareVMPU(_opt, &bank);
#endif
            if(ok && restartAudio) ok = MAIN_RestartAudio(_opt);
            if(ok && resetOPL) ok = MAIN_InitOPL(aui.freq_card, _opt[OPT_OPLQ].value);
#if SBEMU_VMPU
            if(ok) ok = MAIN_CommitVMPU(_opt, &bank);
#endif
            if(!ok)
            {
#if SBEMU_VMPU
                VMPU_CancelBank(bank.bank);
#if MAIN_VMPU_HDPMI_MEMFIX
                if(bank.released && !VMPU_HasBank() && !VMPU_Mem) VMPU_Mem = malloc(MAIN_VMPU_MEMSIZE);
#endif
#endif
                MAIN_TSRREG.w.flags |= CPU_CFLAG;
                ready = MAIN_Rollback();
                goto finish;
            }
            memset(&MAIN_Pending, 0, sizeof(MAIN_Pending));

            for(int i = 0; i < countof(MAIN_Options); ++i)
            {
                // /VMSF is the only string and was copied into resident storage.
                if(MAIN_Options[i].setcmd & MAIN_SETCMD_STR) continue;
                if(MAIN_Options[i].value != _opt[i].value)
                    MAIN_Options[i].setcmd |= MAIN_SETCMD_CHGD;
                swapi(MAIN_Options[i].value, _opt[i].value);
            }

#if MPU_DEBUG
            mpu_debug = MAIN_Options[OPT_MDBG].value;
#endif
            if(changeDebug)
                ser_configure(MAIN_DebugType(), debugBase);
            if(midiBase != ser_current_base(SBEMU_SERIAL_TYPE_MIDI))
                ser_configure(SBEMU_SERIAL_TYPE_MIDI, midiBase);

#if SBEMU_VMPU
            if(restartAudio) VMPU_SetOutputRate(aui.freq_card);
#endif
            if(OPT_CHANGED(OPT_VIRQ))
                VIRQ_SetRealModeVector(MAIN_Options[OPT_VIRQ].value);
#if SBEMU_VMPU
            if(OPT_CHANGED(OPT_MSHARE))
                VMPU_SetIsrShare(MAIN_Options[OPT_MSHARE].value);
#endif
            if(OPT_CHANGED(OPT_VOL) && !restartAudio)
            {
                _LOG("Reset volume\n");
                AU_setmixer_one(&aui, AU_MIXCHAN_MASTER, MIXER_SETMODE_ABSOLUTE, MAIN_Options[OPT_VOL].value);
            }
            if(OPT_CHANGED(OPT_DMA) || OPT_CHANGED(OPT_HDMA))
            {
                // D and H can share one channel. Rebuild their union in one pass.
                for(int ch = 0; ch < 8; ++ch)
                    VDMA_Virtualize(ch, ch == MAIN_Options[OPT_DMA].value || ch == MAIN_Options[OPT_HDMA].value);
            }
            if(resetDSP)
            {
                _LOG("Reinit SBEMU\n");
                SBEMU_Init(
                    MAIN_Options[OPT_IRQ].value,
                    MAIN_Options[OPT_DMA].value,
                    MAIN_Options[OPT_HDMA].value,
                    MAIN_SB_DSPVersion[MAIN_Options[OPT_TYPE].value],
                    MAIN_Options[OPT_FIX_TC].value,
                    &MAIN_SbemuExtFun);
            }

            if(modes)
            {
                BOOL pm = MAIN_Options[OPT_PM].value;
                UntrappedIO_OUT_Handler = pm ? HDPMIPT_UntrappedIO_Write : QEMM_UntrappedIO_Write;
                UntrappedIO_IN_Handler = pm ? HDPMIPT_UntrappedIO_Read : QEMM_UntrappedIO_Read;
            }

            //cleanup changed states for all
            for(int i = 0; i < countof(MAIN_Options); ++i)
                MAIN_Options[i].setcmd &= ~MAIN_SETCMD_CHGD;
finish:
#ifdef DJGPP
            asm volatile("frstor %0" ::"m"(fpustate));
#endif
            if(ready && MAIN_ResumeIRQ)
            {
                MAIN_ResumeIRQ = FALSE;
                PIC_UnmaskIRQ(irq);
            }
        }
        return;
    }
}

static uint32_t MAIN_TSR_Interrupt(void)
{
    // GEO1 replaces EAX. Decide whether CF is a result before dispatch.
    const BOOL status = MAIN_TSRREG.h.ah == MAIN_TSR_INT_FNO &&
                        MAIN_TSRREG.h.al >= 1 && MAIN_TSRREG.h.al <= 3;
    MAIN_TSR_Dispatch();
    return status ? CPU_CFLAG : 0;
}
