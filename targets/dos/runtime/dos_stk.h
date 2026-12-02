#ifndef M0BOY_DOS_STK_H
#define M0BOY_DOS_STK_H

#include "dos_x86.h"

enum { DOS_AUDIO_RATE = 48000, DOS_STK_VOICES = 8 };

typedef struct {
    uint32_t data, frames, cursor, fraction;
    uint16_t rate, id, repeats;
    uint8_t channels, bits;
} DosStkVoice;

typedef struct {
    uint32_t carrier, modulator, step;
    float level, gain, velocity;
    uint8_t patch[11];
    bool keyed, attacking;
} DosStkFmVoice;

typedef struct {
    DosStkFmVoice voices[16];
    uint32_t start, end, patches, cursor, events, remaining, delay;
    uint64_t phase;
    uint16_t repeats;
    bool active, paused;
} DosStkMusic;

typedef struct {
    DosStkMusic music;
    DosStkVoice voices[DOS_STK_VOICES];
    uint32_t ram_size, sample_fraction;
    uint32_t music_divisor;
    uint16_t error, next_id, volume, music_volume, digital_rate;
    bool digital_paused;
} DosStk;

bool dos_stk_call(DosStk *stk, const DosX86Bus *bus, DosX86 *cpu);
void dos_stk_mix(DosStk *stk, const DosX86Bus *bus, unsigned frames);

#endif
