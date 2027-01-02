
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <dos.h>
#include <string.h>
#include <stdlib.h>

#include <dpmi/dbgutil.h>
#include "vmpu.h"

#if SBEMU_VMPU

struct tsf;
static int VMPU_ReserveNote(struct tsf *f, int preset, int key, int velocity);
#define TSF_RESERVE_NOTE VMPU_ReserveNote
#define TSF_IMPLEMENTATION
#define TSF_FLOAT_LUT
#define TSF_INT_MIX /* Geode: voices mix in 32-bit integers (tsf.h) */
#include "tsf.h"

static unsigned char fpu_buffer[512] __attribute__((aligned(16)));

/* Geode: ISR time budget. A 500 MHz LX cannot render 24+ voices and start many
   notes inside one 6 ms buffer period, and an overrun stalls the game. The ISR
   passes its start time and the measured period (TSC cycles) through
   VMPU_BeginPeriod(). MIDI messages are then processed only while within
   VMPU_MSG_SHARE of the period (the rest stay queued for the next period, at
   least one is always handled), and the voice count is limited so that
   rendering finishes within VMPU_ISR_SHARE of the period (voice stealing). */
#define VMPU_DEF_PERIOD   3000000UL /* until the period has been measured */
#define VMPU_MSG_SHARE    4         /* x/16 of the period for message handling */
#define VMPU_ISR_SHARE    10        /* x/16 of the period for the whole VMPU part */
#define VMPU_MIN_VOICES   4         /* never steal below this */
#define VMPU_COST_INIT    500       /* cycles per voice and rendered frame */
#define VMPU_BACKLOG_PANIC 2048     /* queued bytes: allow a small catch-up increment */

static inline uint32_t vmpu_tsc(void)
{
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return lo;
}

static uint32_t vmpu_t0;                       /* ISR start */
static uint32_t vmpu_period = VMPU_DEF_PERIOD; /* cycles per buffer period */
// Preserve the fractional part of the 1/16 decay. Otherwise a cost
// 1..15 cycles above a constant observation stays there indefinitely.
static uint32_t VMPU_UpdateCost(uint32_t peak, uint32_t observed, uint8_t *remainder)
{
    if(observed >= peak)
    {
        *remainder = 0;
        return observed;
    }
    uint32_t diff = peak - observed;
    unsigned fraction = (diff & 15u) + *remainder;
    *remainder = fraction & 15u;
    return peak - (diff >> 4) - (fraction >> 4);
}
static uint8_t vmpu_mix_remainder, vmpu_voice_remainder;
static uint32_t vmpu_mix_cost; // shared output work per half-rate frame
static uint32_t vmpu_cost = VMPU_COST_INIT;    /* peak-held cost estimate */
static int vmpu_isr_share = VMPU_ISR_SHARE;    /* /MSHARE: x/16 of the period for the VMPU part */
static bool vmpu_rendered, vmpu_first_queue;
static uint32_t vmpu_msg_cost;                 /* message cycles in this ISR */
static BOOL vmpu_ready;                        /* VMPU_BeginPeriod() seen */

/* telemetry (read through VMPU_Telemetry) */
static uint32_t vmpu_t_msgmax, vmpu_t_notemax, vmpu_t_rendermax;
static uint32_t vmpu_t_backlog, vmpu_t_stolen, vmpu_t_voicesmax, vmpu_t_deferred;

/* 0x330: data port
 * 0x331: read: status port
 *       write: command port
 * status port:
 * bit 6: 0=ready to write cmd or MIDI data; 1=interface busy
 * bit 7: 0=data ready to read; 1=no data at data port
 * command port:
 *  0xff: reset - triggers ACK (FE) to be read from data port
 *  0x3f: set to UART mode - triggers ACK (FE) to be read from data port
 */

/* Geode: the synth renders at half rate (see VMPU_GenSamples). Voices bind the
   output rate when they start, so the rate must already be right when the
   first note-on is processed (before any GenSamples call). */
#ifndef SBEMU_VMPU_HALFRATE
#define SBEMU_VMPU_HALFRATE 1
#endif
#if SBEMU_VMPU_HALFRATE
#define VMPU_RENDER_RATE(f) ((f)/2)
#else
#define VMPU_RENDER_RATE(f) (f)
#endif

/* Input realtime F9 is ignored. Internally it is one ordered Stop operation.
 * The existing writer limit 4092 leaves room for this token even after a
 * synthesized running-status byte. No synth work is done in the port trap. */
static bool bReset = false;
#define VMPU_STOP_MARKER 0xF9
static uint8_t bUART = 0;

static const int midi_lengths[8] = {3, 3, 3, 3, 2, 2, 3, 1};
static unsigned char midi_buffer[4096];
static unsigned int midi_ptr = 0;
static unsigned int midi_available_ptr = 0;
static unsigned int midi_message_cntr = 0;
static bool midi_in_sysex = false;
static unsigned char midi_running = 0; //running status (0 = none)
static unsigned char midi_mpu_status = 0x80;
static const unsigned char gm_reset[6] = {0xF0, 0x7E, 0x7F, 0x09, 0x01, 0xF7};
static const unsigned char gs_reset[11] = {0xF0, 0x41, 0x10, 0x42, 0x12, 0x40, 0x00, 0x7F, 0x00, 0x41, 0xF7};

#if SBEMU_VMPU_HALFRATE
#define VMPU_HALF_CHUNK 256 /* half-rate frames per render call */
static int16_t vmpu_half[VMPU_HALF_CHUNK*2];
static int16_t vmpu_prev[2];  /* last half-rate frame of the previous chunk */
static int16_t vmpu_carry[2]; /* output frame left over by an odd request */
static int vmpu_has_carry = 0;
#endif

static uint32_t vmpu_t_rejected, vmpu_t_rejected_layers, vmpu_t_after;
static tsf *cached_bank; // owned while disabled, never visible to the ISR

// A Note On may need several voices (including both halves of a stereo pair).
// Admit all its regions or none. Only reclaim whole notes already releasing.
static int VMPU_ReserveNote(tsf *f, int preset, int key, int velocity)
{
    const struct tsf_preset *p = &f->presets[preset];
    int needed = 0;
    for(int i = 0; i < p->regionNum; ++i)
    {
        const struct tsf_region *r = &p->regions[i];
        if(key >= r->lokey && key <= r->hikey && velocity >= r->lovel && velocity <= r->hivel)
            ++needed;
    }
    if(!needed) return 1;
    int missing = needed;
    struct tsf_voice *v = f->voices;
    int releasing = 0;
    for(int i = 0; i < f->voiceNum; ++i)
    {
        if(v[i].playingPreset == -1)
        {
            if(!--missing) return 1;
        }
        else if(v[i].ampenv.segment == TSF_SEGMENT_RELEASE)
            ++releasing;
    }

    if(releasing >= missing)
    {
        // Defer changes until the entire request fits. Prefer older tails.
        unsigned char reclaim[VMPU_POOL_SIZE] = {0};
        while(missing > 0)
        {
            int pick = -1, best = 0;
            for(int i = 0; i < f->voiceNum; ++i)
            {
                if(v[i].playingPreset == -1 || reclaim[i] || v[i].ampenv.segment != TSF_SEGMENT_RELEASE)
                    continue;
                int age = tsf_voice_envelope_release_samples(&v[i].ampenv, f->outSampleRate)
                        - v[i].ampenv.samplesUntilNextSegment;
                if(pick < 0 || age > best) { pick = i; best = age; }
            }
            if(pick < 0) break;
            int count = 0;
            BOOL whole = TRUE;
            for(int i = 0; i < f->voiceNum; ++i)
                if(v[i].playingPreset != -1 && v[i].playIndex == v[pick].playIndex)
                {
                    if(v[i].ampenv.segment != TSF_SEGMENT_RELEASE) whole = FALSE;
                    ++count;
                }
            for(int i = 0; i < f->voiceNum; ++i)
                if(v[i].playingPreset != -1 && v[i].playIndex == v[pick].playIndex)
                    reclaim[i] = whole ? 1 : 2;
            if(whole) missing -= count;
        }
        if(missing <= 0)
        {
            for(int i = 0; i < f->voiceNum; ++i)
                if(reclaim[i] == 1) tsf_voice_kill(&v[i]);
            return 1;
        }
    }
    ++vmpu_t_rejected;
    vmpu_t_rejected_layers += needed;
    return 0;
}
static tsf *tsfrenderer;
static int VMPU_base;

static void VMPU_Process_Messages(BOOL budgeted)
{
    unsigned char *temp_buffer = midi_buffer;
    unsigned int index = 0;
    uint32_t tstart = 0, tmsg;
    BOOL first = TRUE;
    uint32_t limit = vmpu_period / 16 * VMPU_MSG_SHARE;
    if(!tsfrenderer)
    {
        midi_ptr = 0;
        midi_available_ptr = 0;
        midi_message_cntr = 0;
        midi_running = 0;
        midi_in_sysex = false;
        return;
    }
    /* Leave time for voice selection, stolen tails and PCM even on a
       deep queue. Spending a whole period here overruns the audio IRQ. */
    if(midi_available_ptr > VMPU_BACKLOG_PANIC) //game is outrunning the synth
        limit = vmpu_period / 32 * 9;

    if(index < midi_available_ptr)
    {
        #if _LOG_ENABLE
        DBG_Logi("[");
        for(int i = 0; i < midi_available_ptr; ++i)
            DBG_Logi("%x ", temp_buffer[i]);
        DBG_Logi("]");
        #endif
    }
    else
        return;

    if(midi_available_ptr > vmpu_t_backlog)
        vmpu_t_backlog = midi_available_ptr;
    tstart = vmpu_tsc();
    while (index < midi_available_ptr)
    {
        if(budgeted && vmpu_ready && !first && (vmpu_tsc() - vmpu_t0 > limit))
        {
            ++vmpu_t_deferred; //rest of the queue is handled in the next period
            break;
        }
        first = FALSE;
        tmsg = vmpu_tsc();
        _LOG("MIDI:%x, i=%d, a=%d\n", *temp_buffer, index, midi_available_ptr);
        switch (*temp_buffer & 0xF0)
        {
        case 0xD0:
            tsf_channel_set_pressure(tsfrenderer, temp_buffer[0] & 0xf, temp_buffer[1] / 127.f);
        case 0xA0:
        {
            index += midi_lengths[(temp_buffer[0] >> 4) - 0x8];
            temp_buffer += midi_lengths[(temp_buffer[0] >> 4) - 0x8];
            break;
        }
        case 0x80:
            tsf_channel_note_off(tsfrenderer, temp_buffer[0] & 0xf, temp_buffer[1]);
            index += midi_lengths[(temp_buffer[0] >> 4) - 0x8];
            temp_buffer += midi_lengths[(temp_buffer[0] >> 4) - 0x8];
            break;
        case 0x90:
            tsf_channel_note_on(tsfrenderer, temp_buffer[0] & 0xf, temp_buffer[1], temp_buffer[2] / 127.0f);
            index += midi_lengths[(temp_buffer[0] >> 4) - 0x8];
            temp_buffer += midi_lengths[(temp_buffer[0] >> 4) - 0x8];
            break;
        case 0xE0:
            tsf_channel_set_pitchwheel(tsfrenderer, temp_buffer[0] & 0xf, (temp_buffer[1] & 0x7f) | ((temp_buffer[2] & 0x7f) << 7));
            index += midi_lengths[(temp_buffer[0] >> 4) - 0x8];
            temp_buffer += midi_lengths[(temp_buffer[0] >> 4) - 0x8];
            break;
        case 0xC0:
            tsf_channel_set_presetnumber(tsfrenderer, temp_buffer[0] & 0xf, temp_buffer[1], (temp_buffer[0] & 0xf) == 0x9);
            index += midi_lengths[(temp_buffer[0] >> 4) - 0x8];
            temp_buffer += midi_lengths[(temp_buffer[0] >> 4) - 0x8];
            break;
        case 0xB0:
            tsf_channel_midi_control(tsfrenderer, temp_buffer[0] & 0xf, temp_buffer[1], temp_buffer[2]);
            index += midi_lengths[(temp_buffer[0] >> 4) - 0x8];
            temp_buffer += midi_lengths[(temp_buffer[0] >> 4) - 0x8];
            break;
        case 0xF0:
        {
            if (*temp_buffer == VMPU_STOP_MARKER)
            {
                for (unsigned ch = 0; ch < 16; ++ch)
                    tsf_channel_midi_control(tsfrenderer, ch, 121, 0);
            }
            if (*temp_buffer == 0xFF)
            {
                {
                    tsf_reset(tsfrenderer);
                    tsf_channel_set_bank_preset(tsfrenderer, 9, 128, 0);
                    tsf_set_volume(tsfrenderer, 1.0f);
                }
            }
            if (*temp_buffer == 0xF0)
            {
                unsigned char *sysexbuf = temp_buffer;
                unsigned int sysexlen = 0;
                while (index < midi_available_ptr && *temp_buffer != 0xF7) //never scan past the queue
                {
                    index++;
                    temp_buffer += 1;
                    sysexlen++;
                }

                index++;
                temp_buffer += 1;
                sysexlen++;

                //						_dprintf("SYSEX MESSAGE: ");
                //						for (i = 0; i < sysexlen; i++) {
                //							_dprintf("0x%02X ", sysexbuf[i]);
                //						}
                //						_dprintf("\n");

                /* Only the single-data-byte GS DT1 volume command is supported.
                 * Address, data and checksum must all be 7-bit, with EOX last. */
                if (sysexlen == 11 && sysexbuf[1] == 0x41 && sysexbuf[2] < 0x80 &&
                    sysexbuf[3] == 0x42 && sysexbuf[4] == 0x12 && sysexbuf[10] == 0xF7)
                {
                    unsigned checksum = 0;
                    bool valid = true;
                    for (unsigned i = 5; i <= 9; ++i)
                    {
                        valid = valid && sysexbuf[i] < 0x80;
                        checksum += sysexbuf[i];
                    }
                    if (valid && !(checksum & 0x7F) && sysexbuf[5] == 0x40 &&
                        sysexbuf[6] == 0 && sysexbuf[7] == 4)
                        tsf_set_volume(tsfrenderer, sysexbuf[8] / 127.f);
                }
                if (tsfrenderer && sysexlen >= 8 && sysexbuf[1] == 0x7f && sysexbuf[2] == 0x7f &&
                    sysexbuf[3] == 0x04 && sysexbuf[4] == 0x01)
                {
                    //                                                        _dprintf("GM Master Vol 0x%02X\n", sysexbuf[6]);
                    tsf_set_volume(tsfrenderer, sysexbuf[6] / 127.f);
                }
                // TODO: Differentiate between GS and GM Resets.
                if ((sysexlen == sizeof(gs_reset) && !memcmp(sysexbuf, gs_reset, sizeof(gs_reset))) ||
                    (sysexlen == sizeof(gm_reset) && !memcmp(sysexbuf, gm_reset, sizeof(gm_reset))))
                {
                    tsf_reset(tsfrenderer);
                    tsf_channel_set_bank_preset(tsfrenderer, 9, 128, 0);
                    tsf_set_volume(tsfrenderer, 1.0f);
                }
            }
            else
            {
                index += midi_lengths[(temp_buffer[0] >> 4) - 0x8];
                temp_buffer += midi_lengths[(temp_buffer[0] >> 4) - 0x8];
            }
            break;
        }
        default: //stray data byte (no status): drop it, never spin in the ISR
            ++index;
            ++temp_buffer;
            break;
        }
        tmsg = vmpu_tsc() - tmsg;
        if(tmsg > vmpu_t_notemax) vmpu_t_notemax = tmsg;
    }
    //safe clamp, not needed, but just in case
    if(index > midi_available_ptr) index = midi_available_ptr;

    memmove(midi_buffer, midi_buffer + index, midi_ptr - index);
    midi_ptr -= index;
    midi_available_ptr -= index;
    midi_message_cntr = midi_ptr - midi_available_ptr; //bytes of the incomplete message
    tstart = vmpu_tsc() - tstart;
    vmpu_msg_cost += tstart;
    if(vmpu_msg_cost > vmpu_t_msgmax) vmpu_t_msgmax = vmpu_msg_cost;
}

static void VMPU_Write(uint16_t port, uint8_t value)
////////////////////////////////////////////////////
{
    //if(VMPU_base == port)
    {
        _LOG("VMPU_Write(%X)=%X\n", port, value);
    }
    if (port == VMPU_base+1)
    {
        if (value == 0x3f)
        {
            midi_mpu_status &= ~0x80;
        }
        if (value == 0xff)
        {
            fpu_save(fpu_buffer);
            VMPU_Process_Messages(FALSE);
            fpu_restore(fpu_buffer);
            bReset = true;
            midi_ptr = 0;
            midi_available_ptr = 0;
            midi_message_cntr = 0;
            midi_running = 0;
            midi_in_sysex = false;
            midi_mpu_status &= ~0x80;
        }
        if (value == 0x05)
        {
            /* Drop only the incomplete tail. The queued reset stays behind all
             * complete earlier messages and ahead of subsequent MIDI data. */
            midi_ptr = midi_available_ptr;
            midi_message_cntr = 0;
            midi_running = 0;
            midi_in_sysex = false;
            /* Consecutive Stops with no intervening event are idempotent. */
            if (!midi_ptr || midi_buffer[midi_ptr - 1] != VMPU_STOP_MARKER)
                midi_buffer[midi_ptr++] = VMPU_STOP_MARKER;
            midi_available_ptr = midi_ptr;
        }
    }
    else
    {
        if (!bReset)
        {
            {
                if (midi_ptr >= 4092)
                {
                    // Only the unfinished SysEx can be discarded. Never remove
                    // complete events or swallow a new channel status (Note Off).
                    if (!midi_in_sysex || value >= 0xF8)
                        return;
                    midi_ptr = midi_available_ptr;
                    midi_message_cntr = 0;
                    midi_in_sysex = false;
                    if (value < 0x80 || value == 0xF7 || midi_ptr >= 4092)
                        return;
                }

                //Geode: a status byte other than F7 ends a SysEx that was never
                //closed (the unfinished SysEx is dropped, the byte is handled as
                //usual below); real-time bytes inside a SysEx are ignored
                if (midi_in_sysex && value >= 0xF8)
                    return;
                if (midi_in_sysex && value >= 0x80 && value != 0xF7)
                {
                    midi_ptr = midi_available_ptr;
                    midi_message_cntr = 0;
                    midi_in_sysex = false;
                }

                if (midi_in_sysex)
                {
                    midi_buffer[midi_ptr++] = value;
                    if (value == 0xF7)
                    {
                        midi_available_ptr = midi_ptr;
                        midi_message_cntr = 0;
                        midi_in_sysex = false;
                    }
                    return;
                }

                //Geode: real-time bytes (clock, start/stop, active sensing) carry no
                //synth data and would corrupt a message in progress
                if (value >= 0xF8 && value != 0xFF)
                    return;
                //Geode: running status. A data byte at a message start repeats the
                //last channel status; without one it is stray and dropped (the
                //length lookup below would index with a data byte otherwise).
                if (value < 0x80)
                {
                    if (midi_message_cntr == 0)
                    {
                        if (!midi_running)
                            return;
                        midi_buffer[midi_ptr++] = midi_running;
                        midi_message_cntr++;
                    }
                }
                else if (value < 0xF0)
                    midi_running = value;
                else if (value < 0xF8)
                    midi_running = 0;

                //Handling incomplete messages
                //some game (e.g. PAL) have complete message like (E1, 0), (91,4A,F), where (E1,0) misses one byte data
                //most MIDI softwares discard incomplete messages
                unsigned int data_inserted = 0;
                if ((value & 0xF0) >= 0x80 && midi_message_cntr > 0)
                {
                    unsigned int lastptr = midi_ptr-1;
                    while(lastptr > 0 && (midi_buffer[lastptr] & 0xF0) < 0x80) --lastptr;
                    unsigned int lastcnt = midi_lengths[(midi_buffer[lastptr] >> 4) - 0x8];
                    if((midi_buffer[lastptr] & 0xF0) >= 0x80 && midi_ptr-lastptr < lastcnt)
                    {
                        #if 0 // 0 insertion
                        while(midi_ptr-lastptr < lastcnt)
                        {
                            _LOG("insert: p=%d,%d b=%x s=%d, c=%d\n", lastptr, midi_ptr, midi_buffer[lastptr], midi_lengths[(midi_buffer[lastptr] >> 4) - 0x8], midi_ptr-lastptr);
                            midi_buffer[midi_ptr++] = 0;
                            ++midi_message_cntr;
                            ++data_inserted;
                        }
                        #else // discard
                        midi_ptr = lastptr;
                        midi_message_cntr = 0;
                        #endif
                    }
                }

                midi_buffer[midi_ptr++] = value;
                midi_message_cntr++;

                unsigned int cnt = midi_lengths[(midi_buffer[midi_available_ptr] >> 4) - 0x8];
                if (midi_message_cntr >= cnt)
                {
                    if (value == 0xF0)
                    {
                        midi_message_cntr = 0;
                        midi_in_sysex = true;
                        return;
                    }
                    midi_available_ptr = midi_ptr - data_inserted;
                    //_LOG("a=%d b=%x, m=%d\n", midi_available_ptr, midi_buffer[midi_available_ptr], midi_message_cntr);
                    midi_message_cntr -= cnt;
                }
            }
        }
    }
    return;
}

static uint8_t VMPU_Read(uint16_t port)
///////////////////////////////////////
{
    _LOG("VMPU_Read(%X)\n", port);
    if (port == VMPU_base)
    {
        midi_mpu_status |= 0x80;
        if (bReset)
        {
            bReset = false;
            return 0xfe;
        }
        return 0xfe; // Always return Active Sensing.
    }
    else
    {
        // A sender polling BUSY must be able to finish an oversized SysEx.
        // Complete messages ahead of it can drain normally. With no complete
        // prefix, the synth has nothing to consume until another byte arrives.
        bool blocked = midi_ptr >= 4092 && (!midi_in_sysex || midi_available_ptr);
        return midi_mpu_status | (blocked ? 0x40 : 0);
    }
}


static int tsf_stream_linear_memory_read(struct tsf_stream_memory* m, void* ptr, unsigned int size) { if (size > m->total - m->pos) size = m->total - m->pos; DPMI_LMemcpy(DPMI_PTR2L(ptr), (uintptr_t)m->buffer+m->pos, size); m->pos += size; return size; }
static int tsf_stream_linear_memory_skip(struct tsf_stream_memory* m, unsigned int count) { if (m->pos + count > m->total) return 0; m->pos += count; return 1; }
static tsf* tsf_load_linear_memory(uint32_t linear_mem, int size)
{
	struct tsf_stream stream = { TSF_NULL, (int(*)(void*,void*,unsigned int))&tsf_stream_linear_memory_read, (int(*)(void*,unsigned int))&tsf_stream_linear_memory_skip };
	struct tsf_stream_memory f = { 0, 0, 0 };
	f.buffer = (const char*)linear_mem;
	f.total = size;
	stream.data = &f;
	return tsf_load(&stream);
}

static int VMPU_LimitVoices(int active, int allowed, BOOL immediate, int frames, uint32_t work);

static void VMPU_ClearState(void)
{
    midi_ptr = midi_available_ptr = midi_message_cntr = midi_running = 0;
    midi_in_sysex = bReset = false;
    midi_mpu_status = 0x80;
    vmpu_ready = FALSE;
    vmpu_rendered = vmpu_first_queue = false;
    vmpu_msg_cost = 0;
#if SBEMU_VMPU_HALFRATE
    vmpu_has_carry = 0;
    vmpu_prev[0] = vmpu_prev[1] = 0;
    vmpu_carry[0] = vmpu_carry[1] = 0;
#endif
}

BOOL VMPU_HasBank(void)
{
    return tsfrenderer != NULL || cached_bank != NULL;
}

void VMPU_Disable(BOOL discard_bank)
{
    if(tsfrenderer)
    {
        cached_bank = tsfrenderer;
        tsfrenderer = NULL;
        for(int i = 0; i < cached_bank->voiceNum; ++i)
            tsf_voice_kill(&cached_bank->voices[i]);
        tsf_reset(cached_bank);
        cached_bank->voicePlayIndex = 0;
    }
    if(discard_bank)
    {
        tsf_close(cached_bank);
        cached_bank = NULL;
    }
    VMPU_ClearState();
}

// maxVoiceNum keeps the allocated capacity. TinySoundFont iterates voiceNum
// slots for allocation, mixing and MIDI control. Never resize in the ISR.
static void VMPU_SetLimit(int limit)
{
    tsf *f = tsfrenderer;
    if(limit < f->voiceNum)
    {
        int active = tsf_active_voice_count(f);
        if(active > limit) VMPU_LimitVoices(active, limit, TRUE, 0, 0);
        int dst = 0;
        for(int i = 0; i < f->voiceNum; ++i)
            if(f->voices[i].playingPreset != -1)
            {
                if(i != dst)
                {
                    f->voices[dst] = f->voices[i];
                    tsf_voice_kill(&f->voices[i]);
                }
                ++dst;
            }
    }
    f->voiceNum = limit;
}

static tsf *VMPU_ReserveBank(tsf *bank)
{
    if(!bank) return NULL;
    // Channel 15 allocates the entire MIDI channel array. Neither array
    // may be grown later by a note or controller message in the ISR.
    if(!tsf_set_max_voices(bank, VMPU_POOL_SIZE) || !tsf_channel_init(bank, 15))
    {
        tsf_close(bank);
        return NULL;
    }
    return bank;
}

tsf *VMPU_PrepareBank(uint32_t data, int bytes)
{
    if(!data || bytes <= 0) return NULL;
    return VMPU_ReserveBank(tsf_load_linear_memory(data, bytes));
}

void VMPU_CancelBank(tsf *bank)
{
    tsf_close(bank);
}

static BOOL VMPU_InstallBank(tsf *bank, int baseaddr, int voices, int freq)
{
    if(!bank) return FALSE;
    tsf_set_output(bank, TSF_STEREO_INTERLEAVED, VMPU_RENDER_RATE(freq), 0);
    for(int channel = 15; channel >= 0; --channel)
        tsf_channel_midi_control(bank, channel, 121, 0);
    tsf_channel_set_bank_preset(bank, 9, 128, 0);
    // A replacement is ready. Until this point failure leaves the old bank intact.
    if(bank != cached_bank) tsf_close(cached_bank);
    cached_bank = NULL;
    tsf_close(tsfrenderer);
    tsfrenderer = bank;
    bank->voiceNum = voices;
    VMPU_base = baseaddr;
    VMPU_ClearState();
    return TRUE;
}

BOOL VMPU_Init(int baseaddr, int* voices, int freq, const char* sf2)
{
    if(!VMPU_VALID_LIMIT(*voices)) return FALSE;
    return VMPU_InstallBank(VMPU_ReserveBank(tsf_load_filename(sf2)), baseaddr, *voices, freq);
}

BOOL VMPU_Reset(int baseaddr, int voices, int freq, tsf *bank)
{
    if(!VMPU_VALID_LIMIT(voices)) return FALSE;
    if(bank) return VMPU_InstallBank(bank, baseaddr, voices, freq);
    if(!tsfrenderer) return VMPU_InstallBank(cached_bank, baseaddr, voices, freq);
    VMPU_base = baseaddr;
    VMPU_SetLimit(voices);
    return TRUE;
}

void VMPU_SetOutputRate(int freq)
{
    /* Voices bind the output rate when a note starts: the first note-on is
       processed before any VMPU_GenSamples call, so the rate must be set here. */
    if (tsfrenderer && freq >= 4000)
        tsf_set_samplerate_output(tsfrenderer, VMPU_RENDER_RATE(freq));
}

/* /MSHARE: the longest audio interrupt under MIDI holds every other interrupt (HDPMI32i does not nest
   interrupts), so the share is a trade-off between that hold and the notes cut by the voice limiter. */
void VMPU_SetIsrShare(int sixteenths)
{
    if(sixteenths >= 4 && sixteenths <= 14)
        vmpu_isr_share = sixteenths;
}

void VMPU_BeginPeriod(uint32_t t0, uint32_t period_cycles)
{
    vmpu_t0 = t0;
    vmpu_first_queue = !vmpu_rendered && midi_available_ptr != 0;
    vmpu_msg_cost = 0;
    if(period_cycles)
        vmpu_period = period_cycles;
    vmpu_ready = TRUE;
}

BOOL VMPU_IsActive()
{
    if(!tsfrenderer) return FALSE;
    // This probe runs in every audio IRQ. Incomplete messages cannot
    // change the voices and checking playingPreset uses integer loads only.
    if(midi_available_ptr)
    {
        fpu_save(fpu_buffer);
        VMPU_Process_Messages(TRUE);
        fpu_restore(fpu_buffer);
    }
#if SBEMU_VMPU_HALFRATE
    // The last voice may already have stopped. Its last nonzero frame
    // still feeds the interpolator (and is also the carry for an odd block).
    if(vmpu_prev[0] || vmpu_prev[1]) return TRUE;
#endif
    for(int i = 0; i < tsfrenderer->voiceNum; ++i)
        if(tsfrenderer->voices[i].playingPreset != -1)
            return TRUE;
    return FALSE;
}

/* Voice stealing by time: if natural releases do not fit, keep at most
   'allowed' voices playing. The victim is
   the quietest note (envelope level x note gain; whole note-ons, so layered
   regions of one note leave together and the stereo image holds). A note is
   as loud as its loudest layer, and a layer still in its delay or attack
   counts at full level: its envelope starts from zero, so a note that has
   just been struck would otherwise be the first one cut. Stolen
   voices get a 1.5 ms release: rendered for one more 64-frame block, then
   freed, instead of the 10 ms default fast release that would keep them in
   the next two periods as well. Voices already in such a release are not
   counted. */
#define VMPU_STEAL_RELEASE 0.0015f
static inline int VMPU_Quieter(const float *score, unsigned a, unsigned b)
{
    return score[a] < score[b] || (score[a] == score[b] && a < b);
}

static void VMPU_Sift(uint16_t *heap, const float *score, int root, int count)
{
    unsigned first = heap[root];
    while(root*2+1 < count)
    {
        int child = root*2+1;
        if(child+1 < count && VMPU_Quieter(score, heap[child+1], heap[child])) ++child;
        if(!VMPU_Quieter(score, heap[child], first)) break;
        heap[root] = heap[child];
        root = child;
    }
    heap[root] = first;
}

static int VMPU_LimitVoices(int active, int allowed, BOOL immediate, int frames, uint32_t work)
{
    uint32_t demand = (uint32_t)active * frames;
    float score[VMPU_POOL_SIZE];
    unsigned char extra[VMPU_POOL_SIZE], head[VMPU_POOL_SIZE];
    uint16_t slot[VMPU_POOL_SIZE]; // 0xffff leaves index 255 usable
    struct tsf_voice *v;
    int n = tsfrenderer->voiceNum;
    for(int i = 0; i < n; ++i)
    {
        v = tsfrenderer->voices + i;
        extra[i] = 0;
        head[i] = (unsigned char)i;
        score[i] = -1.0f;
        if(v->playingPreset == -1)
            continue;
        if(!immediate && v->ampenv.segment >= TSF_SEGMENT_RELEASE)
        {
            // TSF finishes a release at the end of an effects block. Round
            // up before crediting frames the voice will never render.
            const unsigned block = TSF_RENDER_EFFECTSAMPLEBLOCK;
            unsigned left = v->ampenv.samplesUntilNextSegment;
            if(!left) left = 1;
            if(left < (unsigned)frames)
            {
                unsigned end = (left + block - 1) / block * block;
                if(end < (unsigned)frames) demand -= frames - end;
            }
            if(left <= block)
            {
                --active;
                continue;
            }
        }
        // Reuse a matching render gain without changing the cache of a new or modulated voice.
        float gain = v->memoGainOk && v->memoGainDB == v->noteGainDB ?
                     v->memoGain : tsf_decibelsToGain(v->noteGainDB);
        score[i] = (v->ampenv.segment < TSF_SEGMENT_HOLD ? 1.0f : v->ampenv.level) * gain;
        if(v->ampenv.segment >= TSF_SEGMENT_RELEASE)
            score[i] *= 0.5f; //a tail goes before a held note
    }
    // Only bypass selection when all layers fit. Otherwise retain the
    // conservative steal budget, without crediting any release twice.
    if(active <= allowed || (!immediate && demand <= work)) return active;
    //every layer takes the level of the loudest layer of its note (open-addressed table keyed by playIndex)
    memset(slot, 0xff, sizeof(slot));
    for(int i = 0; i < n; ++i)
    {
        if(score[i] < 0.0f)
            continue;
        unsigned int h = tsfrenderer->voices[i].playIndex & (VMPU_POOL_SIZE-1);
        while(slot[h] != 0xffff && tsfrenderer->voices[slot[h]].playIndex != tsfrenderer->voices[i].playIndex)
            h = (h + 1) & (VMPU_POOL_SIZE-1);
        if(slot[h] == 0xffff)
            slot[h] = i;
        else if(score[i] > score[slot[h]])
            score[slot[h]] = score[i];
        head[i] = slot[h];
    }
    // Reuse the hash table as a min-heap of note heads. Equal scores
    // retain the old first-slot ordering. Count extra layers (0..255).
    int groups = 0;
    for(int i = 0; i < n; ++i)
        if(score[i] >= 0.0f)
        {
            if(head[i] == i) slot[groups++] = i;
            else ++extra[head[i]];
        }
    for(int i = groups/2; i > 0; --i)
        VMPU_Sift(slot, score, i-1, groups);
    while(active > allowed && groups)
    {
        unsigned pick = slot[0];
        active -= 1 + extra[pick];
        score[pick] = (immediate || score[pick] < 0.0005f) ? -3.0f : -2.0f;
        slot[0] = slot[--groups];
        if(groups) VMPU_Sift(slot, score, 0, groups);
        if(!immediate) ++vmpu_t_stolen;
    }
    for(int i = 0; i < n; ++i)
    {
        float mark = score[head[i]];
        if(mark > -2.0f) continue;
        v = tsfrenderer->voices + i;
        if(mark == -3.0f)
            tsf_voice_kill(v);
        else
        {
            v->ampenv.parameters.release = VMPU_STEAL_RELEASE;
            tsf_voice_envelope_nextsegment(&v->ampenv, TSF_SEGMENT_SUSTAIN, tsfrenderer->outSampleRate);
        }
    }
    return active;
}

uint32_t VMPU_Telemetry(unsigned int selector, uint32_t* value)
{
    switch(selector)
    {
        case 0: *value = vmpu_t_msgmax; break;     //max message cycles per ISR
        case 1: *value = vmpu_t_notemax; break;    //max cycles of one MIDI message
        case 2: *value = vmpu_t_rendermax; break;  //max render cycles per ISR
        case 3: *value = vmpu_t_backlog; break;    //max queued bytes
        case 4: *value = vmpu_t_stolen; break;     //voices stolen for the time budget
        case 5: *value = vmpu_t_voicesmax; break;  //max simultaneous voices
        case 6: *value = vmpu_t_deferred; break;   //periods that left messages queued
        case 7: *value = vmpu_period; break;       //period estimate in TSC cycles
        case 8: *value = vmpu_cost; break;         //peak-held cycles per voice-frame
        case 9: *value = vmpu_t_after; break; //peak after selection, excluding newly stolen tails
        case 10: *value = vmpu_t_rejected; break; //rejected Note On groups
        case 11: *value = vmpu_t_rejected_layers; break;
        default: return 0;
    }
    return 1;
}

void VMPU_GenSamples(int16_t* pcm16, int samples, int freq, BOOL domix)
{
    if (tsfrenderer)
    {
        uint32_t trender, shared = 0;
        int nvoices, frames, allowed;
        fpu_save(fpu_buffer);
        if(midi_available_ptr) VMPU_Process_Messages(TRUE);
#if SBEMU_VMPU_HALFRATE
        // A frame carried from the previous block has already been rendered.
        // Emit it before budgeting the remaining work, even for a single frame.
        if (samples > 0 && vmpu_has_carry)
        {
            for (int c = 0; c < 2; ++c)
                pcm16[c] = domix ? (int16_t)max(-32768, min(32767, pcm16[c] + vmpu_carry[c])) : vmpu_carry[c];
            vmpu_has_carry = 0;
            pcm16 += 2;
            --samples;
        }
#endif
        // An ADPCM reference byte or a short resampler input may yield no PCM.
        // Keep processing MIDI, but skip voice limiting and the per-frame cost.
        if(samples <= 0)
        {
            fpu_restore(fpu_buffer);
            return;
        }
        nvoices = tsf_active_voice_count(tsfrenderer);
#if SBEMU_VMPU_HALFRATE
        frames = (samples + 1) / 2;
#else
        frames = samples;
#endif
        if(nvoices > (int)vmpu_t_voicesmax) vmpu_t_voicesmax = nvoices;
        int selected = nvoices;
        if(vmpu_ready && nvoices > VMPU_MIN_VOICES)
        {   //time left until the ISR share is used up, in voices of the measured cost
            uint32_t deadline = vmpu_period / 16 * vmpu_isr_share;
            uint32_t used = vmpu_tsc() - vmpu_t0;
            uint32_t left = used < deadline ? deadline - used : 0;
            // Count voice-frames before rounding to whole voices. With a
            // 64-frame release, keeping S of N costs 64*N + (frames-64)*S.
            // For a short period no release saves work until the next IRQ.
            // Interpolation and stereo mix run once per frame, independent
            // of polyphony. Reserve that cost once, including after a solo.
            uint32_t mix = vmpu_mix_cost * (uint32_t)frames;
            uint32_t work = left > mix ? (left - mix) / (vmpu_cost ? vmpu_cost : 1) : 0;
#if SBEMU_VMPU_HALFRATE
            // No MIDI history precedes the first attack. If a late refill
            // spans at least 1.5 periods and would steal voices, start near
            // the end, keeping 4..6 ms for synthesis. Preserve earlier PCM.
            // The normal limiter still applies if even 4 ms cannot fit.
            if(vmpu_first_queue && !vmpu_rendered && freq == 48000 &&
               samples >= 432 && work < (uint32_t)nvoices * frames)
            {
                unsigned fit = work / (unsigned)nvoices;
                frames = fit >= 144 ? 144 : fit < 96 ? 96 : (int)fit;
                int prefix = samples - frames * 2;
                if(!domix) memset(pcm16, 0, prefix*2*sizeof(*pcm16));
                pcm16 += prefix*2;
                samples = frames * 2;
            }
#endif
            if(work >= (uint32_t)nvoices * frames)
                allowed = nvoices;
            else if(frames <= 64)
                allowed = work / frames;
            else
            {
                uint32_t tails = 64u * nvoices;
                allowed = work > tails ? (work - tails) / (frames - 64) : 0;
            }
            if(allowed < VMPU_MIN_VOICES) allowed = VMPU_MIN_VOICES;
            if(nvoices > allowed)
            {
                selected = VMPU_LimitVoices(nvoices, allowed, FALSE, frames, work);
                nvoices = tsf_active_voice_count(tsfrenderer);
            }
        }
        if(nvoices) vmpu_rendered = true;
        if(selected > (int)vmpu_t_after) vmpu_t_after = selected;
        trender = vmpu_tsc();
#if SBEMU_VMPU_HALFRATE
        /* TinySoundFont voices dominate the ISR on a 500 MHz Geode LX (24
           voices needed 2.6M cycles per 6 ms period). Render at half rate and
           interpolate: y[2j] = (h[j-1]+h[j])/2, y[2j+1] = h[j]. */
        tsf_set_samplerate_output(tsfrenderer, freq/2);
        int done = 0;
        while (done < samples)
        {
            int want = samples - done;
            int half = (want + 1) / 2;
            if (half > VMPU_HALF_CHUNK) half = VMPU_HALF_CHUNK;
            tsf_render_short(tsfrenderer, vmpu_half, half, 0);
            uint32_t mix_start = vmpu_tsc();
            for (int j = 0; j < half; ++j)
            {
                int16_t h[2] = { vmpu_half[j*2], vmpu_half[j*2+1] };
                int16_t y0[2], y1[2];
                for (int c = 0; c < 2; ++c)
                {
                    y0[c] = (int16_t)(((int)vmpu_prev[c] + h[c]) >> 1);
                    y1[c] = h[c];
                    vmpu_prev[c] = h[c];
                }
                for (int k = 0; k < 2; ++k)
                {
                    const int16_t* y = k ? y1 : y0;
                    if (done < samples)
                    {
                        for (int c = 0; c < 2; ++c)
                            pcm16[done*2+c] = domix ? (int16_t)max(-32768, min(32767, pcm16[done*2+c] + y[c])) : y[c];
                        ++done;
                    }
                    else
                    {
                        vmpu_carry[0] = y[0]; vmpu_carry[1] = y[1];
                        vmpu_has_carry = 1;
                    }
                }
            }
            shared += vmpu_tsc() - mix_start;
        }
#else
        tsf_set_samplerate_output(tsfrenderer, freq);
        tsf_render_short(tsfrenderer, pcm16, samples, domix);
#endif
        trender = vmpu_tsc() - trender;
        if(trender > vmpu_t_rendermax) vmpu_t_rendermax = trender;
        if(nvoices > 0)
        {   //cost per voice and frame: rises at once, decays slowly (peak hold)
            uint32_t m = min(shared / (uint32_t)frames, 65535u);
            vmpu_mix_cost = VMPU_UpdateCost(vmpu_mix_cost, m, &vmpu_mix_remainder);
            uint32_t c = (trender - shared) / ((uint32_t)nvoices * (uint32_t)frames);
            vmpu_cost = VMPU_UpdateCost(vmpu_cost, c, &vmpu_voice_remainder);
        }
        fpu_restore(fpu_buffer);
    }
}

/* SB-MIDI data written with DSP cmd 0x38 */

void VMPU_SBMidi_RawWrite(uint8_t value)
//////////////////////////////////////////
{
}

uint32_t VMPU_MPU(uint32_t port, uint32_t val, uint32_t out)
////////////////////////////////////////////////////////////
{
    return out ? (VMPU_Write(port, val), val) : (val &= ~0xff, val |= VMPU_Read(port));
}
#endif
