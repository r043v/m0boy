/* The chip's status reads are computed, not rendered: random journals of
 * dated YM2612 writes (timers, CSM, keys and the general registers), status
 * reads and renders, driven through the chip (md_chip.h) and through the
 * per-sample reference (writes applied at their sample, the timers stepped
 * by md_ym_sample itself).  Every status byte is compared as it is read,
 * the whole rendered PCM at the end, and the full YM state once the journal
 * is done — the jumps must leave the same counters, flags, envelopes and
 * phases the per-sample loop kept.  One seed also runs the MD_PERF
 * ablation (md_chip_skip): same writes, same clock, same reads, the
 * synthesis itself discarded. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "md_chip.h"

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

/* The registers the schedule walks: the timer space first (0x27 weighted,
 * the reloads biased to short periods so overflows and CSM key-ons come
 * often), then keys, DAC and the operator, frequency and panning spaces. */
static const uint8_t regs[] = {
    0x22, 0x24, 0x24, 0x25, 0x26, 0x26, 0x27, 0x27, 0x27, 0x28, 0x28,
    0x2a, 0x2b,
    0x30, 0x34, 0x38, 0x3c, 0x40, 0x44, 0x48, 0x4c, 0x50, 0x54, 0x58, 0x5c,
    0x60, 0x64, 0x68, 0x6c, 0x70, 0x74, 0x78, 0x7c, 0x80, 0x84, 0x88, 0x8c,
    0x90, 0x94, 0x98, 0x9c,
    0xa0, 0xa1, 0xa2, 0xa4, 0xa5, 0xa6, 0xa8, 0xa9, 0xaa, 0xac, 0xad, 0xae,
    0xb0, 0xb4,
};
/* 0x27 values: enables, flag clears, CSM and special modes, in every mix. */
static const uint8_t reg27[] = {
    0x00, 0x01, 0x04, 0x05, 0x11, 0x15, 0x21, 0x25, 0x31, 0x41, 0x45,
    0x51, 0x61, 0x65, 0x81, 0x85, 0x91, 0x95, 0xa1, 0xa5, 0xc1, 0xc5,
    0x84, 0xa4, 0xc4, 0x26, 0x2a,
};

enum { EV_WRITE, EV_READ, EV_RENDER };
typedef struct { uint64_t date; uint8_t kind, bank, reg, value; } Ev;

/* The per-sample reference: étape 1's chip was exactly this — a FIFO of
 * dated writes flushed at each sample's boundary, md_ym_sample stepping the
 * timers inside. */
typedef struct { MdYm2612 ym; uint64_t count; } Ref;
typedef struct { uint64_t date; uint8_t bank, reg, value; } RefWrite;
static RefWrite rpend[64];
static unsigned rpend_n;
static Ref ref;

/* Both PCM streams, compared once the journal is done. */
typedef struct { int32_t *s; size_t samples, cap; } Pcm;
static void pcm_push(Pcm *p, int l, int r) {
    if (p->samples + 1u > p->cap) {
        p->cap = p->cap ? p->cap * 2u : 65536u;
        p->s = (int32_t *)realloc(p->s, p->cap * 2u * sizeof *p->s);
    }
    p->s[2u * p->samples] = l;
    p->s[2u * p->samples + 1u] = r;
    ++p->samples;
}

static void ref_flush(uint64_t date) {
    unsigned w = 0;
    for (unsigned i = 0; i < rpend_n; ++i)
        if (rpend[i].date <= date)
            md_ym_write(&ref.ym, rpend[i].bank, rpend[i].reg, rpend[i].value);
        else rpend[w++] = rpend[i];
    rpend_n = w;
}
static void ref_render_to(uint64_t k, Pcm *pcm) {
    while (ref.count < k) {
        ref_flush(ref.count);
        int l, r;
        md_ym_sample(&ref.ym, &l, &r);
        if (pcm) pcm_push(pcm, l, r);
        ++ref.count;
    }
}
static uint8_t ref_status(uint64_t k, Pcm *pcm) {
    ref_render_to(k, pcm);
    ref_flush(k);   /* the writes dated the read itself, like étape 1's flush */
    return ref.ym.status;
}

static void chip_render_to(MdChip *c, uint64_t k, Pcm *pcm) {
    while (c->count < k) {
        unsigned n = (unsigned)(k - c->count);
        if (n > 256u) n = 256u;
        int buf[2 * 256];
        md_chip_render(c, n, buf);
        if (pcm)
            for (unsigned i = 0; i < n; ++i) pcm_push(pcm, buf[2 * i], buf[2 * i + 1]);
    }
}

static void one_run(uint32_t seed, int ablated) {
    rng_state = seed;
    static MdChip chip;
    md_chip_reset(&chip);
    memset(&ref, 0, sizeof ref);
    md_ym_reset(&ref.ym);
    rpend_n = 0;

    /* the schedule: monotone sample dates, dense writes, status reads that
     * mostly sit a few samples out and sometimes thousands (the jump), the
     * renders between them consuming the CSM stretches */
    Ev *ev = NULL;
    size_t n = 0, cap = 0;
    uint64_t t = 200u + rnd() % 400u;
    for (unsigned k = 0; k < 12000; ++k) {
        const uint32_t pick = rnd() % 100u;
        if (pick < 58) {
            const uint8_t reg = regs[rnd() % sizeof regs];
            unsigned value = rnd() % 256u;
            if (reg == 0x24 || reg == 0x26) value = (unsigned)0xe0 + rnd() % 32u;
            if (reg == 0x27) value = reg27[rnd() % sizeof reg27];
            /* mostly at the current sample, sometimes dated a few samples
             * out — a dated-ahead write cuts the next render like the
             * replayer's journals do */
            t += rnd() % 15u == 0u ? 1u + rnd() % 4u : rnd() % 4u;
            if (n == cap) ev = (Ev *)realloc(ev, (cap = cap ? cap * 2u : 1024u) * sizeof *ev);
            ev[n++] = (Ev){t, EV_WRITE, (uint8_t)(rnd() & 1u), reg, (uint8_t)value};
        } else if (pick < 79) {
            uint64_t lead = 1u + rnd() % 5u;
            if (rnd() % 20u == 0u) lead = 100u + rnd() % 30000u;   /* the far read */
            t += lead;
            if (n == cap) ev = (Ev *)realloc(ev, (cap = cap ? cap * 2u : 1024u) * sizeof *ev);
            ev[n++] = (Ev){t, EV_READ, 0, 0, 0};
        } else {
            t += rnd() % 6u;
            if (n == cap) ev = (Ev *)realloc(ev, (cap = cap ? cap * 2u : 1024u) * sizeof *ev);
            ev[n++] = (Ev){t, EV_RENDER, 0, 0, 0};
        }
    }

    Pcm chip_pcm = {0}, ref_pcm = {0};
    for (size_t k = 0; k < n; ++k) {
        const Ev *const e = &ev[k];
        if (e->kind == EV_WRITE) {
            const uint64_t at = e->date < chip.count ? chip.count : e->date;
            chip_render_to(&chip, at, &chip_pcm);
            ref_render_to(at, &ref_pcm);
            /* the two queues, the same FIFO at the same sample */
            if (chip.pend_n == MD_CHIP_PEND) { md_chip_apply(&chip, &chip.pend[0]); chip.pend_n = 0; }
            chip.pend[chip.pend_n++] = (MdChipWrite){at, e->bank, e->reg, e->value};
            if (rpend_n == 64u) { memmove(rpend, rpend + 1, --rpend_n * sizeof *rpend); }
            rpend[rpend_n++] = (RefWrite){at, e->bank, e->reg, e->value};
        } else if (e->kind == EV_READ) {
            const uint8_t got = md_chip_status(&chip, e->date);
            const uint8_t want = ref_status(e->date, &ref_pcm);
            check("status byte", (long)got, (long)want, (int)__LINE__);
            if (got != want)
                printf("  at sample %llu seed %u\n", (unsigned long long)e->date, seed);
        } else if (ablated) {
            /* the ablation: the chip advances without synthesis, the
             * reference synthesizes into a discarded stream */
            md_chip_skip(&chip, (unsigned)(e->date - chip.count));
            ref_render_to(e->date, NULL);
        } else {
            chip_render_to(&chip, e->date, &chip_pcm);
            ref_render_to(e->date, &ref_pcm);
        }
    }
    /* everything up past the last date rendered, the whole PCM and the
     * whole YM state compared */
    const uint64_t end = ev[n - 1].date + 300u;
    if (!ablated) {
        chip_render_to(&chip, end, &chip_pcm);
        ref_render_to(end, &ref_pcm);
        check("pcm samples", (long)chip_pcm.samples, (long)ref_pcm.samples, (int)__LINE__);
        if (chip_pcm.samples == ref_pcm.samples && chip_pcm.samples &&
            memcmp(chip_pcm.s, ref_pcm.s, ref_pcm.samples * 2u * sizeof *ref_pcm.s))
            { printf("FAIL seed %u: PCM differs\n", seed); ++failures; }
        check("ym state", memcmp(&chip.ym, &ref.ym, sizeof(MdYm2612)) != 0, 0, (int)__LINE__);
    } else {
        /* the ablation keeps the timers and the flags, not the envelopes */
        const uint8_t got = md_chip_status(&chip, end);
        const uint8_t want = ref_status(end, NULL);
        check("ablated status", (long)got, (long)want, (int)__LINE__);
        check("ablated timers", chip.ym.timer_a != ref.ym.timer_a || chip.ym.timer_b != ref.ym.timer_b ||
              chip.ym.timer_b_sub != ref.ym.timer_b_sub, 0, (int)__LINE__);
    }
    printf("seed=%u%s: %zu events, %llu samples, chip %llu, %s\n", seed,
           ablated ? " (ablated)" : "", n, (unsigned long long)ref.count,
           (unsigned long long)chip.count, failures ? "MISMATCH" : "ok");
    free(ev);
    free(chip_pcm.s);
    free(ref_pcm.s);
}

int main(void) {
    one_run(11, 0);
    one_run(12, 0);
    one_run(13, 0);
    one_run(14, 1);
    if (failures) printf("%d failure(s)\n", failures);
    else printf("md chip state: reads and samples identical to the per-sample core\n");
    return failures != 0;
}
