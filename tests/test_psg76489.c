/* The PSG library's span (psg76489.h) against the tick-by-tick stepping it
 * replaces: random register writes, spans of 0..12 ticks (edges due, held
 * dividers, multi-edge spans, the borrowed noise period), every variant —
 * the summed outputs and the whole state must agree to the byte. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "psg76489.h"

static int failures;
static void check(const char *what, long got, long want, int line) {
    if (got == want) return;
    printf("FAIL line %d: %s: got %ld, want %ld\n", line, what, got, want);
    failures++;
}

static uint32_t rng_state;
static uint32_t rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}

/* The machines' level tables: the Mega Drive's and the 8-bit ones'. */
static const uint16_t md_amp[16] = {
    1800, 1430, 1136, 902, 717, 569, 452, 359, 285, 227, 180, 143, 114, 90, 72, 0,
};
static const uint16_t level8[16] = { 30, 24, 19, 15, 12, 10, 8, 6, 5, 4, 3, 2, 2, 1, 1, 0 };

/* The reference: one tick, exactly as the machines stepped it. */
static void ref_tick(Psg76489 *p, int variant) {
    for (unsigned ch = 0; ch < 3; ++ch) {
        unsigned period;
        if (variant != PSG_TI && p->tone[ch] <= 1u) { p->high[ch] = 1; continue; }   /* Sega holds it */
        period = variant == PSG_TI && !p->tone[ch] ? 1024u : p->tone[ch];
        if (p->counter[ch] <= 1u) { p->counter[ch] = (uint16_t)period; p->high[ch] ^= 1u; }
        else --p->counter[ch];
    }
    const unsigned period = psg76489_noise_period(p, variant);
    if (p->counter[3] <= 1u) {
        p->counter[3] = (uint16_t)period;
        p->high[3] ^= 1u;
        if (p->high[3]) p->lfsr = psg76489_lfsr_step(p->lfsr, p->noise & 4u, variant);
    } else --p->counter[3];
}
static int ref_output(const Psg76489 *p, const uint16_t *amp) {
    int mix = 0;
    for (unsigned ch = 0; ch < 3; ++ch)
        mix += p->high[ch] ? amp[p->volume[ch]] : -amp[p->volume[ch]];
    return mix + ((p->lfsr & 1u) ? amp[p->volume[3]] : -amp[p->volume[3]]);
}

static void one_variant(int variant, const uint16_t *amp, uint32_t seed) {
    Psg76489 ref, fast;
    psg76489_reset(&ref, variant);
    psg76489_reset(&fast, variant);
    /* the schedules diverge only through the writes, shared by both */
    rng_state = seed;
    long span_sums = 0, tick_sums = 0;
    for (unsigned span = 0; span < 40000; ++span) {
        if (rnd() % 3u == 0u) {   /* a write before the span */
            const uint8_t value = (uint8_t)rnd();
            psg76489_write(&ref, value, variant);
            psg76489_write(&fast, value, variant);
        }
        const unsigned ticks = rnd() % 13u;
        const Psg76489 before = ref;
        int s = 0;
        for (unsigned t = 0; t < ticks; ++t) { ref_tick(&ref, variant); s += ref_output(&ref, amp); }
        const int f = psg76489_span(&fast, ticks, variant, amp);
        span_sums += f;
        tick_sums += s;
        if (s != f || memcmp(&ref, &fast, sizeof(Psg76489))) {
            printf("FAIL variant %d seed %u span %u: ticks %u, sum %d vs %d\n",
                   variant, seed, span, ticks, f, s);
            printf("  before: tone %u %u %u noise %x latch %x vol %u %u %u %u\n  c %u %u %u %u h %u %u %u %u lfsr %x\n",
                   before.tone[0], before.tone[1], before.tone[2], before.noise, before.latch,
                   before.volume[0], before.volume[1], before.volume[2], before.volume[3],
                   before.counter[0], before.counter[1], before.counter[2], before.counter[3],
                   before.high[0], before.high[1], before.high[2], before.high[3], before.lfsr);
            ++failures;
            if (memcmp(&ref, &fast, sizeof(Psg76489)))
                printf("  state differs: c %u %u %u %u h %u %u %u %u lfsr %x/%x\n",
                       ref.counter[0], ref.counter[1], ref.counter[2], ref.counter[3],
                       ref.high[0], ref.high[1], ref.high[2], ref.high[3],
                       ref.lfsr, fast.lfsr);
            if (failures > 4) return;
        }
    }
    check("variant sums", span_sums, tick_sums, (int)__LINE__);
    printf("variant=%d seed=%u: %ld ticks, sums ok, %s\n", variant, seed, tick_sums,
           failures ? "MISMATCH" : "ok");
}

int main(void) {
    one_variant(PSG_SEGA_MD, md_amp, 21);
    one_variant(PSG_SEGA_MD, md_amp, 22);
    one_variant(PSG_SEGA_GG, level8, 23);
    one_variant(PSG_TI, level8, 24);
    if (failures) printf("%d failure(s)\n", failures);
    else printf("psg76489: the spans are the tick-by-tick mixes to the byte\n");
    return failures != 0;
}
