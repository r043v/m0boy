#ifndef M0BOY_MD_YM2612_H
#define M0BOY_MD_YM2612_H
#include <stdint.h>

/* YM2612 operator; op index 0..3 is S1..S4 (registers +0, +8, +4, +12).
 * The prepared fields (rate, tl8, sl, ssg, dt_*, mul2, det_d) are derived
 * from the registers by md_ym_write, so the per-sample loop never re-reads
 * or re-computes them. */
typedef struct {
    uint32_t phase;
    uint16_t att;
    uint16_t tl8, sl;          /* total level << 3, sustain level */
    uint8_t rate[4];           /* envelope rate of each state */
    uint8_t am_on;             /* LFO AM enable (register 0x60 bit 7) */
    uint8_t state, key, ssg_invert;
    uint8_t ssg;               /* register 0x90 */
    uint8_t dt_idx, dt_neg;    /* detune index and negation bit */
    uint16_t mul2;             /* phase multiplier */
    uint8_t det_d;             /* detune amount at the current key code */
    int16_t next, out, prev;   /* S1 only: its outputs, for the feedback */
} MdFmOperator;
typedef struct {
    uint8_t addr[2], reg[2][256], fnum_latch, special_latch, status;
    uint16_t fnum[6], special_fnum[3];
    uint8_t block[6], special_block[3];
    MdFmOperator op[6][4];
    uint32_t env_counter, lfo_counter;
    uint16_t timer_a, timer_b;
    uint8_t timer_b_sub;
    uint8_t reg_key[6], csm_key;   /* key bits from register 0x28 and from CSM */
    uint64_t busy_until;           /* master clock */
} MdYm2612;

void md_ym_reset(MdYm2612 *y);
/* A data write to register `reg` of part `bank` (0: ports 0/1, 1: ports 2/3). */
void md_ym_write(MdYm2612 *y, unsigned bank, uint8_t reg, uint8_t value);
/* The same write's register effects alone: the 0x27 timer reload edges and
 * the status flag clears left out (the chip's timer stream applies them at
 * the write's own sample; its flush of a consumed write must not repeat
 * them). */
void md_ym_write_regs(MdYm2612 *y, unsigned bank, uint8_t reg, uint8_t value);
/* One sample (fM/144): the six channels through the 9-bit DAC, summed, in
 * 14-bit channel units.  The timers step inside — the reference entry; the
 * chip renders through md_ym_block. */
void md_ym_sample(MdYm2612 *y, int *left, int *right);
/* n samples between two register events, in one call: the channels run
 * channel by channel over the whole block with the registers held in
 * locals, one loop per algorithm — byte-identical to n calls of
 * md_ym_sample, whose per-sample order each channel keeps.  `csm` holds
 * the per-sample CSM key state channel 3 samples (NULL: none); the output
 * accumulates into `out` (2 ints per sample, zeroed here), `mask` picks
 * the channels, `mute` drops the mix. */
void md_ym_block(MdYm2612 *y, unsigned n, int *out, unsigned mask, int opnb,
                 int mute, const uint8_t *csm);
/* The timers of n samples in one jump, exactly as stepping them per sample:
 * counters, sticky overflow flags, and channel 3's CSM key-on effect the
 * jump produces — the first key-on sample and the period of the following
 * ones, *csm_period 0 when the jump produces none.  `tim` is the caller's
 * shadow of the timer registers 0x24, 0x25, 0x26, 0x27 as of `at`: the
 * timer stream runs ahead of the synthesis, and its register view moves
 * with its own dated writes, never with the chip's register file. */
void md_ym_timers_jump(MdYm2612 *y, uint64_t n, uint64_t at, const uint8_t tim[4],
                       uint64_t *csm_first, uint64_t *csm_period);
void md_ym_sample_opnb(MdYm2612 *y, int *left, int *right);
/* The same state change as md_ym_sample_opnb when the output is discarded. */
void md_ym_clock_opnb(MdYm2612 *y);
#endif
