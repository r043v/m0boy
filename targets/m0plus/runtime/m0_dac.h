#ifndef M0BOY_M0_DAC_H
#define M0BOY_M0_DAC_H
/* The audio output of both M0+ boards: a DAC (the SAMD21's, the Pokitto's
 * resistor ladder) whose level changes are logged with their cycle during a
 * frame, then resampled (zero-order hold, AC coupled) to unsigned 8 bits. */
#include <stdint.h>

#define M0_DAC_LEVELS 4096u

typedef struct {
    struct { uint32_t t; int16_t v; } lev[M0_DAC_LEVELS];
    unsigned lev_n;
    int16_t lev_cur;
    uint64_t base;                  /* cycle count of the frame's start */
    uint64_t t;                     /* read cursor in this frame, cycles x 256 */
    uint32_t step;                  /* cycles per sample, 24.8 */
    unsigned k;
    int16_t cur;
    int hp;                         /* one-pole high-pass state */
} M0Dac;

static inline void m0_dac_level(M0Dac *d, uint64_t cycle, int16_t v) {
    if (d->lev_n < M0_DAC_LEVELS) {
        d->lev[d->lev_n].t = (uint32_t)(cycle - d->base);
        d->lev[d->lev_n++].v = v;
    }
    d->lev_cur = v;
}
/* A frame starts at `cycle`: the cursor stays where the last one left it. */
static inline void m0_dac_frame(M0Dac *d, uint64_t cycle) {
    const uint64_t span = (cycle - d->base) << 8;
    d->t = d->t > span ? d->t - span : 0;
    d->cur = d->lev_cur;            /* the level held at the frame's end */
    d->lev_n = 0;
    d->k = 0;
    d->base = cycle;
}
static inline void m0_dac_rate(M0Dac *d, uint32_t cpu_hz, unsigned hz) {
    d->step = hz ? (uint32_t)(((uint64_t)cpu_hz << 8) / hz) : 0;
}
/* Samples of the frame just run, in as many calls as the caller wants. */
static inline void m0_dac_read(M0Dac *d, uint8_t *out, unsigned n) {
    unsigned k = d->k;
    int16_t cur = d->cur;
    for (unsigned i = 0; i < n; ++i) {
        const uint32_t t = (uint32_t)(d->t >> 8);
        while (k < d->lev_n && d->lev[k].t <= t) cur = d->lev[k++].v;
        d->t += d->step;
        d->hp += ((int)cur - d->hp) >> 10;
        out[i] = (uint8_t)(((int)cur - d->hp) / 256 + 128);
    }
    d->k = k;
    d->cur = cur;
}
#endif
