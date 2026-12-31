#ifndef M0BOY_MD_CHIP_H
#define M0BOY_MD_CHIP_H
#include <string.h>
#include "md_ym2612.h"

/* The YM2612 as a library chip, no processor clock in it: writes carry their
 * date (the FM sample they precede), a status read and a render take a date
 * or a block length.  md_ym_write is a state transition reading no clock, so
 * applying a dated write just before its sample — instead of when it was
 * issued, after the catch-up the machine already did — gives the same
 * registers at every sample and every read.
 *
 *   chip_write(chip, k, bank, reg, value);   the write precedes sample k
 *   chip_render(chip, n, out);               n FM samples, writes applied at
 *                                            their sample (2 ints per sample)
 *   chip_status(chip, k);                    the timers at k, no synthesis
 *
 * Two streams move through the same samples.  The renders advance `count`;
 * the timers advance `timed`, in jumps between the dated writes
 * (md_ym_timers_jump), so a status read computes its byte without
 * synthesizing — and the CSM key-on effects (timer A overflows keying
 * channel 3) reach the renders as dated sequences: a first sample and a
 * period, stretching while the control registers hold.  A read ahead of
 * the renders opens a stretch where the timers ran without synthesis;
 * renders consume it block by block, so a journal never dates a write
 * behind the
 * timer stream (the machine and the replayer never do: their dates never
 * go back past a read).  The busy flag stays the machine's: its window is
 * 32*6*7 master clocks, four thirds of a sample — a sample date cannot
 * carry it. */

/* MD_CHIP_PEND holds the writes of one render window: a same-date burst
 * for the machine, a whole frame's worth for the true port (a thousand
 * writes per frame on the busy games). */
enum { MD_CHIP_PEND = 1024, MD_CHIP_CSM = 256 };

typedef struct {
    uint64_t date;             /* the FM sample the write precedes */
    uint8_t bank, reg, value;
    uint8_t seen;              /* the timer stream's boundary consumed it */
} MdChipWrite;

/* CSM key-on samples: first, first+period, ... before `until` (exclusive;
 * the next stretch's key-ons start one sample past it, an overflow of the
 * stretch's own last sample still keys inside). */
typedef struct {
    uint64_t first, until, period;
} MdChipCsm;

typedef struct {
    MdYm2612 ym;               /* first: MdFull keeps the offsets it had */
    uint64_t count;            /* FM samples rendered; the next is dated count */
    unsigned pend_n;
    MdChipWrite pend[MD_CHIP_PEND];
    uint64_t timed;            /* FM samples the timers have stepped through */
    uint8_t tim_reg[4];        /* 0x24, 0x25, 0x26, 0x27 as the timer stream
                                * sees them: it runs ahead of the synthesis
                                * and its register view moves with its own
                                * dated writes, never with the chip's file */
    unsigned csm_n;
    MdChipCsm csm[MD_CHIP_CSM];
} MdChip;

static inline void md_chip_reset(MdChip *c) {
    memset(c, 0, sizeof *c);
    md_ym_reset(&c->ym);
    memcpy(c->tim_reg, c->ym.reg[0] + 0x24, 4);
}

/* A timer-register write on the stream's shadow: the same reload edges
 * the register write carries, on the shared counters, from the shadow's
 * own reload values. */
static inline void md_chip_tim_reg(MdChip *c, uint8_t bank, uint8_t reg, uint8_t value) {
    if (bank || reg < 0x24u || reg > 0x27u) return;
    const uint8_t old = c->tim_reg[reg - 0x24u];
    c->tim_reg[reg - 0x24u] = value;
    if (reg == 0x27u) {
        if ((value & 1u) && !(old & 1u))
            c->ym.timer_a = (uint16_t)(c->tim_reg[0] << 2 | (c->tim_reg[1] & 3u));
        if ((value & 2u) && !(old & 2u)) { c->ym.timer_b = c->tim_reg[2]; c->ym.timer_b_sub = 0; }
    }
}

/* The write's timer-stream effects at its date: the shadow of registers
 * 0x24-0x27 (with its reload edges) and the status flag clears.  The
 * caller picks the position — a boundary the stream reaches, or the
 * synthesis flush when the write's date is the stream's own position. */
static inline void md_chip_tim_effects(MdChip *c, const MdChipWrite *w) {
    md_chip_tim_reg(c, w->bank, w->reg, w->value);
    if (!w->bank && w->reg == 0x27u)
        c->ym.status &= (uint8_t)~((w->value >> 4) & 3u);
}

/* The write's register effects on the chip's file.  An entry the timer
 * stream consumed (`seen`) had its 0x27 side effects — the reload edges and
 * the status flag clears — applied at its own date already; repeating them
 * here would rewrite counters the stream stepped on and clear flags that
 * set again since. */
static inline void md_chip_apply(MdChip *c, const MdChipWrite *w) {
    if (w->seen) md_ym_write_regs(&c->ym, w->bank, w->reg, w->value);
    else md_ym_write(&c->ym, w->bank, w->reg, w->value);
}

/* An entry leaving the queue with its effects applied: the timer stream's
 * first (an entry no boundary consumed gets them here, at the flush — its
 * date is the stream's own position), then the registers. */
static inline void md_chip_consume(MdChip *c, const MdChipWrite *w) {
    if (!w->seen) md_chip_tim_effects(c, w);
    md_chip_apply(c, w);
}

/* Applies the writes dated at or before `date` (a status read at the write's
 * own sample sees it without synthesizing, like the machine's writes did). */
static inline void md_chip_flush(MdChip *c, uint64_t date) {
    unsigned w = 0;
    for (unsigned i = 0; i < c->pend_n; ++i)
        if (c->pend[i].date <= date) md_chip_consume(c, &c->pend[i]);
        else c->pend[w++] = c->pend[i];
    c->pend_n = w;
}

/* The queue's writes dated at or before `date`, applied to the chip's
 * registers — the synthesis position's flush. */
static inline void md_chip_flush_timed(MdChip *c, uint64_t date) {
    md_chip_flush(c, date);
}

/* The timer stream to `k`: jumps between the queued writes (each applies
 * before its sample's step, like the per-sample loop did), the CSM effects
 * of each stretch recorded.  A write dated behind the stream applies at the
 * render's flush; its register bits reach the synthesis, its timer bits
 * would rewrite a history the stream already walked — the machine's and the
 * journals' dates never go back, so this is a guard, not a path. */
static inline void md_chip_timers_to(MdChip *c, uint64_t k) {
    while (c->timed < k) {
        uint64_t d = k;
        for (unsigned i = 0; i < c->pend_n; ++i)
            if (!c->pend[i].seen && c->pend[i].date >= c->timed && c->pend[i].date < d)
                d = c->pend[i].date;
        if (d > c->timed) {
            uint64_t first, period;
            md_ym_timers_jump(&c->ym, d - c->timed, c->timed, c->tim_reg, &first, &period);
            if (period) {
                /* a sequence continues the previous one when the dates line
                 * up: one progression, longer (the per-sample renders would
                 * overflow the table otherwise) */
                MdChipCsm *const q = c->csm_n ? &c->csm[c->csm_n - 1] : 0;
                if (q && q->period == period && first >= q->first && (first - q->first) % period == 0)
                    q->until = d + 1;
                else {
                    if (c->csm_n == MD_CHIP_CSM) {
                        unsigned w = 0;
                        for (unsigned s = 0; s < c->csm_n; ++s)
                            if (c->csm[s].until > c->count) c->csm[w++] = c->csm[s];
                        c->csm_n = w;
                        if (c->csm_n == MD_CHIP_CSM) {   /* unreachable in use: compact then drop */
                            memmove(c->csm, c->csm + 1, (MD_CHIP_CSM - 1u) * sizeof *c->csm);
                            c->csm_n = MD_CHIP_CSM - 1u;
                        }
                    }
                    c->csm[c->csm_n++] = (MdChipCsm){first, d + 1, period};
                }
            }
            c->timed = d;
        }
        /* the boundary's new writes — the target `k` itself included: a
           status read at the write's own sample sees its reload edges and
           its flag clears, like the machine's writes did (a write dated
           behind the stream — the port's clamped posts — is consumed at
           the next boundary, never re-applied after that) */
        for (unsigned i = 0; i < c->pend_n; ++i) {
            if (c->pend[i].seen || c->pend[i].date > d) continue;
            md_chip_tim_effects(c, &c->pend[i]);
            c->pend[i].seen = 1;
        }
    }
}

/* The CSM key bits sample `i` sees: the key-on an overflow of its previous
 * sample's timer step produced, surviving a mode change the write in
 * between made (the key-on was set, the per-sample loop samples it before
 * the write's registers could say otherwise). */
static inline unsigned md_chip_csm_at(const MdChip *c, uint64_t i) {
    for (unsigned s = 0; s < c->csm_n; ++s) {
        const MdChipCsm *const q = &c->csm[s];
        if (i < q->first) break;
        if (i < q->until && (i - q->first) % q->period == 0) return 15u;
    }
    return 0u;
}

/* The samples count..count+n-1, the queue applied at each sample's date,
 * the timers brought ahead per stretch.  The render cuts at the queued
 * writes: between two of them the block renderer (md_ym_block) runs with
 * the registers fixed, the per-sample CSM key state in a table.  Under
 * MD_PERF the ablated machine calls md_chip_skip instead: no synthesis,
 * but the same writes and the same clock. */
static inline void md_chip_render(MdChip *c, unsigned n, int *out) {
    unsigned done = 0;
    while (done < n) {
        uint64_t stop = c->count + (n - done);
        for (unsigned i = 0; i < c->pend_n; ++i)
            if (c->pend[i].date > c->count && c->pend[i].date < stop) stop = c->pend[i].date;
        md_chip_flush_timed(c, c->count);
        while (c->count < stop) {
            unsigned m = (unsigned)(stop - c->count);
            if (m > 256u) m = 256u;
            md_chip_timers_to(c, c->count + m);
            uint8_t csm_tab[256];
            for (unsigned i = 0; i < m; ++i) csm_tab[i] = (uint8_t)md_chip_csm_at(c, c->count + i);
            md_ym_block(&c->ym, m, out + 2 * done, 0x3f, 0, 0, csm_tab);
            c->count += m;
            done += m;
        }
    }
}

static inline void md_chip_skip(MdChip *c, unsigned n) {
    md_chip_flush_timed(c, c->count + n - 1u);
    md_chip_timers_to(c, c->count + n);
    c->count += n;
}

/* Registers the write: renders the samples before its date (the machine's
 * dates are already there), then queues it — a full queue first applies its
 * oldest write, which keeps the FIFO of a same-date burst. */
static inline void md_chip_write(MdChip *c, uint64_t date, unsigned bank, uint8_t reg, uint8_t value) {
    if (date > c->count) {
        int scratch[2 * 256];
        while (date - c->count > 256u) md_chip_render(c, 256u, scratch);
        md_chip_render(c, (unsigned)(date - c->count), scratch);
    }
    if (c->pend_n == MD_CHIP_PEND) { md_chip_consume(c, &c->pend[0]); c->pend_n = 0; }
    c->pend[c->pend_n++] = (MdChipWrite){date, (uint8_t)bank, reg, value, 0};
}

/* Accumulation mode (the true port): the write joins the queue dated at
 * its sample and nothing renders — the frame-end block applies it there.
 * The dates never go back, and a status read in between computes its byte
 * without touching the queue's future.  A full queue first applies its
 * oldest write. */
static inline void md_chip_post(MdChip *c, uint64_t date, unsigned bank, uint8_t reg, uint8_t value) {
    if (c->pend_n == MD_CHIP_PEND) { md_chip_consume(c, &c->pend[0]); c->pend_n = 0; }
    c->pend[c->pend_n++] = (MdChipWrite){date, (uint8_t)bank, reg, value, 0};
}

/* The status byte at `date`: the timers jumped there, the flag clears
 * dated on the way applied — no synthesis, and the chip's register file
 * untouched (it moves at the synthesis position only; a read ahead of the
 * renders must not drag the writes' effects with it).  The busy flag stays
 * the machine's (its clock is the master clock, not the chip's samples). */
static inline uint8_t md_chip_status(MdChip *c, uint64_t date) {
    md_chip_timers_to(c, date);
    return c->ym.status;
}

/* The YM reset at `date`, the timer stream restarted at `date` (the caller
 * picks the position: the renders for the machine's reset line, its own
 * stream for the audio thread's status chip).  The queued writes dated at
 * or before it apply, the ones dated after it are dropped (the immediate
 * path applied them at issue, ahead of the reset, and the reset wiped what
 * they had done — the flush's register effects land on state md_ym_reset
 * zeroes right after, only the stream's own view survives through
 * tim_reg), the CSM sequences die with the counters. */
static inline void md_chip_ym_reset_at(MdChip *c, uint64_t date) {
    md_chip_flush_timed(c, date);
    unsigned w = 0;
    for (unsigned i = 0; i < c->pend_n; ++i)
        if (c->pend[i].date <= date) c->pend[w++] = c->pend[i];
    c->pend_n = w;
    c->csm_n = 0;
    c->timed = date;
    md_ym_reset(&c->ym);
    memcpy(c->tim_reg, c->ym.reg[0] + 0x24, 4);
}

/* The machine's reset line: the timer stream restarts at the renders. */
static inline void md_chip_ym_reset(MdChip *c, uint64_t date) {
    md_chip_ym_reset_at(c, date);
    if (c->timed > c->count) c->timed = c->count;
}

/* Drops the queue entries the timer stream consumed (seen: dated at or
 * before `timed`, their effects applied, the renders' flush is the only one
 * left to read them).  The status chip never renders — without this its
 * queue would only shrink at the 1024 fallback.  The status bytes do not
 * depend on it: timers_to never looks at a seen entry again, and the
 * flush's register applies of seen entries go through md_ym_write_regs,
 * which repeats no 0x27 side effect. */
static inline void md_chip_prune(MdChip *c) {
    unsigned w = 0;
    for (unsigned i = 0; i < c->pend_n; ++i)
        if (!c->pend[i].seen) c->pend[w++] = c->pend[i];
    c->pend_n = w;
}

#endif
