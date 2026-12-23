#ifndef M0_SATURN_SCSP_SOUND_H
#define M0_SATURN_SCSP_SOUND_H

#include <stdint.h>

/* Per-slot SCSP sound source state: envelope, noise oscillator, SOUS delay
   history for FM modulation, and the last mixed slot sample. */
typedef enum {
    SCSP_EG_ATTACK = 0,
    SCSP_EG_DECAY1,
    SCSP_EG_DECAY2,
    SCSP_EG_RELEASE,
    SCSP_EG_STOP,
} SaturnScspEgState;

typedef struct {
    uint8_t active;        /* sound source produces samples */
    uint8_t key_down;      /* KEY_ON registered and not yet KEY_OFF */
    uint8_t eg_state;      /* SaturnScspEgState */
    uint8_t reverse;       /* reverse/alternate loop direction */
    uint16_t eg_atten;     /* 0 = loudest, 0x3ff = silent */
    uint16_t eg_frac;      /* fractional EG attenuation (Q16 remainder) */
    uint16_t eg_hold;      /* unused, keeps the state's layout */
    uint16_t noise;        /* LFSR state */
    uint32_t lfo_phase;    /* 32-bit phase of the slot LFO */
    uint16_t lfo_noise;    /* LFO noise LFSR state */
    uint8_t lfo_am;        /* latest ALFO 8-bit attenuation output */
    int8_t lfo_pm;         /* latest PLFO signed pitch output */
    int16_t sample;        /* current slot output after EG/TL */
    int16_t hist_last;     /* SOUS latest generation */
    int16_t hist_prev;     /* SOUS previous generation */
} SaturnScspSlot;

typedef struct {
    SaturnScspSlot slot[32];
} SaturnScspSound;

void saturn_scsp_sound_key_on(void *saturn, unsigned slot);
void saturn_scsp_sound_key_off(void *saturn, unsigned slot);
/* The most samples rendered at once (saturn.h: sound_due). */
#define SATURN_SOUND_BLOCK 32u
/* Advance the 32 slots by `count` samples at 44.1 kHz (EG, PG/loops, sources, SOUS), their registers being constant over the
   block.  Returns the slots that played; out[n] is written for those only. */
uint32_t saturn_scsp_sound_render(void *saturn, int16_t out[32][SATURN_SOUND_BLOCK], unsigned count);

#endif
