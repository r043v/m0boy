#ifndef M0BOY_NEOGEO_AUDIO_H
#define M0BOY_NEOGEO_AUDIO_H

#include "md_ym2612.h"

typedef struct {
    uint32_t nibble;
    int32_t sample, previous, step;
    uint8_t active;
} NgAdpcm;

typedef struct {
    MdYm2612 fm;
    NgAdpcm a[6], b;
    uint32_t fraction, noise, tone[3], noise_phase, envelope_phase;
    int8_t envelope_step;
    uint8_t envelope_attack, envelope_hold, divider, eos, mask, bank;
    uint64_t next, busy_until;
} NgAudioState;
#endif
