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
 *   chip_status(chip, k);                    samples < k rendered, the writes
 *                                            dated k applied, status byte
 *
 * The machine (md_full_audio.c) catches up before every access, so its dates
 * equal `count` and the queue only holds the writes of the sample being
 * issued; the journal replayer dates ahead and chip_write renders the way to
 * its date first. */

enum { MD_CHIP_PEND = 64 };   /* same-date burst cap; the machine never nears it */

typedef struct {
    uint64_t date;             /* the FM sample the write precedes */
    uint8_t bank, reg, value;
} MdChipWrite;

typedef struct {
    MdYm2612 ym;               /* first: MdFull keeps the offsets it had */
    uint64_t count;            /* FM samples rendered; the next is dated count */
    unsigned pend_n;
    MdChipWrite pend[MD_CHIP_PEND];
} MdChip;

static inline void md_chip_reset(MdChip *c) {
    memset(c, 0, sizeof *c);
    md_ym_reset(&c->ym);
}

static inline void md_chip_apply(MdChip *c, const MdChipWrite *w) {
    md_ym_write(&c->ym, w->bank, w->reg, w->value);
}

/* Applies the writes dated at or before `date` (a status read at the write's
 * own sample sees it without synthesizing, like the machine's writes did). */
static inline void md_chip_flush(MdChip *c, uint64_t date) {
    unsigned w = 0;
    for (unsigned i = 0; i < c->pend_n; ++i)
        if (c->pend[i].date <= date) md_chip_apply(c, &c->pend[i]);
        else c->pend[w++] = c->pend[i];
    c->pend_n = w;
}

/* The samples count..count+n-1, the queue applied at each sample's date.
 * Under MD_PERF the ablated machine calls md_chip_skip instead: no
 * synthesis, but the same writes and the same clock. */
static inline void md_chip_render(MdChip *c, unsigned n, int *out) {
    for (unsigned i = 0; i < n; ++i) {
        md_chip_flush(c, c->count);
        md_ym_sample(&c->ym, &out[2 * i], &out[2 * i + 1]);
        ++c->count;
    }
}

static inline void md_chip_skip(MdChip *c, unsigned n) {
    md_chip_flush(c, c->count + n - 1u);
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
    if (c->pend_n == MD_CHIP_PEND) { md_chip_apply(c, &c->pend[0]); c->pend_n = 0; }
    c->pend[c->pend_n++] = (MdChipWrite){date, (uint8_t)bank, reg, value};
}

/* The status byte at `date`: the samples before it rendered, the writes
 * dated it applied.  The busy flag stays the machine's (its clock is the
 * master clock, not the chip's samples). */
static inline uint8_t md_chip_status(MdChip *c, uint64_t date) {
    if (date > c->count) {
        int scratch[2 * 256];
        while (date - c->count > 256u) md_chip_render(c, 256u, scratch);
        md_chip_render(c, (unsigned)(date - c->count), scratch);
    }
    md_chip_flush(c, date);
    return c->ym.status;
}

#endif
