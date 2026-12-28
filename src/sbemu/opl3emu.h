#ifndef _OPL3EMU_H_
#define _OPL3EMU_H_
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

int OPL3EMU_Init(int samplerate, int halfrate, int cpu_mhz); //halfrate: render at samplerate/2 and interpolate
int OPL3EMU_IsActive();
//get mode set by client. 0: OPL2, other:OPL3
int OPL3EMU_GetMode();
int OPL3EMU_GenSamples(int16_t* pcm16, int count);

// GEO1 selectors following the VMPU counters. Passing zero frames closes the MIDI window.
enum {
    OPL_MIDI_SKIPPED = 30, OPL_MIDI_HELD, OPL_MIDI_TAIL, OPL_MIDI_RHYTHM_IDLE,
    OPL_MIDI_MAX_FRAMES, OPL_MIDI_BLOCKED_KEYS, OPL_MIDI_ON, OPL_MIDI_OFF,
    OPL_MIDI_PAIRS, OPL_MIDI_END
};
void OPL3EMU_MidiPeriod(uint32_t frames, int opl_active);
uint32_t OPL3EMU_MidiCounter(unsigned selector);

uint32_t OPL3EMU_PrimaryRead(uint32_t val);
uint32_t OPL3EMU_PrimaryWriteIndex(uint32_t val);
uint32_t OPL3EMU_PrimaryWriteData(uint32_t val);

uint32_t OPL3EMU_SecondaryRead(uint32_t val);
uint32_t OPL3EMU_SecondaryWriteIndex(uint32_t val);
uint32_t OPL3EMU_SecondaryWriteData(uint32_t val);

#ifdef __cplusplus
}
#endif


#endif//_OPL3EMU_H_
