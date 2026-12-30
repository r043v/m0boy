#ifndef M0BOY_NEOGEO_AUDIO_H
#define M0BOY_NEOGEO_AUDIO_H

#include "md_ym2612.h"

typedef struct {
    uint32_t nibble;
    int32_t sample, previous, step;
    uint8_t active;
} NgAdpcm;

/* The OPNB board as a library chip: the FM core, the ADPCM-A/B channels,
 * the SSG counters, the register file and one dated write in flight (the
 * chip_write of the interface, date in OPNB samples; the machine only ever
 * has the write of the sample being issued).  `next` is the board-cycle
 * start of the next sample; busy_until is the board's (it needs the write's
 * exact cycle, which a sample date does not carry). */
typedef struct {
    MdYm2612 fm;
    NgAdpcm a[6], b;
    uint32_t fraction, noise, tone[3], noise_phase, envelope_phase;
    int8_t envelope_step;
    uint8_t envelope_attack, envelope_hold, divider, eos, mask, bank;
    uint64_t next, busy_until;
    uint8_t regs[2][256];
    uint8_t pend_n;
    uint64_t pend_date;
    uint8_t pend_bank, pend_reg, pend_value;
} NgAudioState;
#endif
