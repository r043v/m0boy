/* SN76489 as a library chip: the Sega PSG of the Mega Drive VDP and the
 * Game Gear, and the SG-1000's SN76489AN — one state, one register write,
 * one edge-computing span, the machines' differences in a variant:
 *   - the noise LFSR: Sega, 16 bits with the white-noise taps on bits 0
 *     and 3; TI, 17 bits with the taps on bits 2 and 3;
 *   - a tone divider of 0 or 1: Sega holds the output high (samples are
 *     played back through the volume); TI acts as 0x400;
 *   - the noise period: Mega Drive 0x10 << rate, Game Gear 0x20 << rate
 *     (rate 3 borrows the second tone, ×1 on the Mega Drive, ×2 on the
 *     Game Gear, floor 2); TI like the Game Gear but floor 2048 at 0.
 * Every behaviour above is what the machines did before the library; the
 * variants carry them, nothing is corrected here. */
#ifndef M0BOY_PSG76489_H
#define M0BOY_PSG76489_H
#include <stdint.h>
#include <string.h>

enum { PSG_SEGA_MD, PSG_SEGA_GG, PSG_TI };

typedef struct {
    uint16_t tone[3];
    uint16_t counter[4];   /* ticks to the edge (<= 1: due on the next tick) */
    uint32_t lfsr;         /* 16 bits Sega, 17 bits TI */
    uint8_t high[4];
    uint8_t volume[4], noise, latch;
} Psg76489;

static inline void psg76489_reset(Psg76489 *p, int variant) {
    memset(p, 0, sizeof *p);
    for (unsigned i = 0; i < 4; ++i) p->volume[i] = 15;
    p->lfsr = variant == PSG_TI ? 0x10000u : 0x8000u;
}

static inline void psg76489_write(Psg76489 *p, uint8_t value, int variant) {
    if (value & 0x80u) p->latch = (value >> 4) & 7u;
    const unsigned r = p->latch, ch = r >> 1;
    if (r & 1u) p->volume[ch] = value & 15u;
    else if (ch == 3u) {
        p->noise = value & 7u;
        p->lfsr = variant == PSG_TI ? 0x10000u : 0x8000u;
        if (variant == PSG_TI) { p->counter[3] = 0; p->high[3] = 0; }   /* the AN's edge comes due again */
    } else if (value & 0x80u) p->tone[ch] = (uint16_t)((p->tone[ch] & 0x3f0u) | (value & 15u));
    else p->tone[ch] = (uint16_t)((p->tone[ch] & 15u) | ((value & 63u) << 4));
}

static inline uint32_t psg76489_lfsr_step(uint32_t lfsr, unsigned white, int variant) {
    if (variant == PSG_TI) {
        const unsigned feedback = white ? ((lfsr >> 2) ^ (lfsr >> 3)) & 1u : (lfsr >> 2) & 1u;
        return (lfsr >> 1) | (feedback << 16);
    }
    const unsigned feedback = white ? (lfsr ^ (lfsr >> 3)) & 1u : lfsr & 1u;
    return (lfsr >> 1) | (feedback << 15);
}

/* The tone's period as this variant divides it (0: Sega holds it high). */
static inline unsigned psg76489_tone_period(const Psg76489 *p, unsigned ch, int variant) {
    const unsigned t = p->tone[ch];
    if (variant != PSG_TI && t <= 1u) return 0u;
    return t ? t : 1024u;   /* TI: a 0 divider acts as 0x400 */
}

/* The noise period as this variant divides it. */
static inline unsigned psg76489_noise_period(const Psg76489 *p, int variant) {
    const unsigned rate = p->noise & 3u;
    if (variant == PSG_SEGA_MD) return rate == 3u ? (p->tone[2] ? p->tone[2] : 1u) : 0x10u << rate;
    const unsigned period = rate == 3u ? (unsigned)p->tone[2] * 2u : 0x20u << rate;
    if (variant == PSG_TI) return period ? period : 2048u;
    return period < 2u ? 2u : period;
}

/* count after `total` edges of a channel of this period, and the number of
 * times it reloaded (a silent channel keeps only its phase). */
static inline uint32_t psg76489_skip(uint16_t *counter, unsigned period, uint32_t total) {
    int32_t c = (int32_t)*counter - (int32_t)total;
    if (c > 0) { *counter = (uint16_t)c; return 0; }
    const uint32_t over = (uint32_t)-c;
    *counter = (uint16_t)(period - over % period);
    return over / period + 1u;
}

/* One span of `ticks` PSG ticks, the edges computed from the periods
 * instead of stepping tick by tick.  The per-tick output signs are the
 * high bits (the noise's LFSR bit, stepped once per rising edge), the
 * sums add up to the tick-by-tick mix to the byte.  `amp` is the
 * machine's 16-entry level table.  Returns the span's summed output. */
static inline int psg76489_span(Psg76489 *p, unsigned ticks, int variant, const uint16_t *amp) {
    int mix = 0;
    for (unsigned ch = 0; ch < 3; ++ch) {
        const int a = amp[p->volume[ch]];
        const unsigned period = psg76489_tone_period(p, ch, variant);
        if (!period) {   /* held high: every tick reads 1, a zero-tick span changes nothing */
            if (ticks) p->high[ch] = 1;
            mix += a * (int)ticks;
            continue;
        }
        unsigned c = p->counter[ch], h = p->high[ch];
        const unsigned first = c >= 2u ? c : 1u;   /* the first edge's tick */
        int sign = h ? a : -a;
        if (ticks < first) {
            mix += sign * (int)ticks;
            p->counter[ch] = (uint16_t)(c - ticks);
            continue;
        }
        const uint32_t toggles = 1u + (ticks - first) / period;
        const unsigned last = first + (unsigned)(toggles - 1u) * period;
        const unsigned rem = ticks - last;
        mix += sign * (int)(first - 1u);
        sign = -sign;
        for (uint32_t k = 1u; k < toggles; ++k) {   /* the full periods between edges */
            mix += sign * (int)period;
            sign = -sign;
        }
        mix += sign * (int)(rem + 1u);
        p->counter[ch] = (uint16_t)(period - rem);
        p->high[ch] = (uint8_t)(h ^ (toggles & 1u));
    }
    {   /* the noise: the LFSR bit is the output, it changes at the rises */
        const int a = amp[p->volume[3]];
        const unsigned period = psg76489_noise_period(p, variant);
        const unsigned white = p->noise & 4u;
        uint32_t lfsr = p->lfsr;
        unsigned c = p->counter[3], h = p->high[3];
        const unsigned first = c >= 2u ? c : 1u;
        int sign = (lfsr & 1u) ? a : -a;
        if (ticks < first) {
            mix += sign * (int)ticks;
            p->counter[3] = (uint16_t)(c - ticks);
            p->lfsr = lfsr;
            return mix;
        }
        const uint32_t toggles = 1u + (ticks - first) / period;
        const unsigned last = first + (unsigned)(toggles - 1u) * period;
        const unsigned rem = ticks - last;
        const unsigned rise1 = first + (h ? period : 0u);   /* the first rising edge */
        if (rise1 > ticks) {
            mix += sign * (int)ticks;
        } else {
            mix += sign * (int)(rise1 - 1u);
            unsigned at = rise1;
            while (at <= ticks) {
                lfsr = psg76489_lfsr_step(lfsr, white, variant);
                sign = (lfsr & 1u) ? a : -a;
                const unsigned next = at + 2u * period;
                const unsigned len = (next <= ticks ? next : ticks + 1u) - at;
                mix += sign * (int)len;
                at = next;
            }
        }
        p->counter[3] = (uint16_t)(period - rem);
        p->high[3] = (uint8_t)(h ^ (toggles & 1u));
        p->lfsr = lfsr;
    }
    return mix;
}
#endif
