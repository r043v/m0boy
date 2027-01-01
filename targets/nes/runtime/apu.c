#include "apu.h"
#ifndef M0_TL
#define M0_TL   /* deepeel builds with -DM0_TL=__thread */
#endif

/* The sampled APU: every output sample advances each channel by the CPU
 * cycles it spans (fractional cycles carried), and the envelope, length
 * and sweep counters at their own 240/120 Hz marks.  Mixing is the plain
 * sum the console's DACs approximate. */
static const uint8_t duty_table[4][8] = {
    {0, 0, 0, 0, 0, 0, 0, 1}, {0, 0, 0, 0, 0, 0, 1, 1},
    {0, 0, 0, 0, 1, 1, 1, 1}, {1, 1, 1, 1, 1, 1, 0, 0},
};
static const uint8_t triangle_steps[32] = {
    15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0,
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
};
static const uint16_t noise_period[16] = {
    4, 8, 16, 32, 64, 96, 128, 160, 202, 254, 380, 508, 762, 1016, 2034, 4068
};
static const uint8_t length_table[32] = {
    10, 254, 20, 2, 40, 4, 80, 6, 160, 8, 60, 10, 14, 12, 26, 14,
    12, 16, 24, 18, 48, 20, 96, 22, 192, 24, 72, 26, 16, 28, 32, 30
};

#define NES_APU_CPU_HZ 1789773u
#define NES_APU_PAL_CPU_HZ 1662607u /* 26.601712 MHz / 16 */
static const uint16_t noise_period_pal[16] = {
    4, 8, 14, 30, 60, 88, 118, 148, 188, 236, 354, 472, 708, 944, 1890, 3778
};
/* The linear approximation of the console's mixer (0.00752 per pulse step,
 * 0.00851 per triangle step, 0.00494 per noise step), scaled so that all
 * voices at full stay under 127 * 256: the sample is 128 + sum >> 8, with
 * no table, clipping or division. */
#define MIX_PULSE 572u
#define MIX_TRIANGLE 647u
#define MIX_NOISE 376u
#define MIX_DMC 255u /* 0.00335 per step */
/* CPU cycles per output bit */
static const uint16_t dmc_period[16] = {
    428, 380, 340, 320, 286, 254, 226, 214, 190, 160, 142, 128, 106, 84, 72, 54
};
static const uint16_t dmc_period_pal[16] = {
    398, 354, 316, 298, 276, 236, 210, 198, 176, 148, 132, 118, 98, 78, 66, 50
};
/* the DMC level at each line since the last render */
#define DMC_TRACE 320u
static M0_TL uint8_t dmc_trace[DMC_TRACE];
static M0_TL unsigned dmc_traced;

void nes_apu_reset(nes_apu_t *apu) {
    for (unsigned i = 0; i < 4; i++) {
        apu->timer[i] = apu->counter[i] = 0;
        apu->length[i] = apu->seq[i] = 0;
    }
    for (unsigned i = 0; i < 2; i++) {
        apu->duty[i] = apu->envelope[i] = apu->envelope_vol[i] = 0;
        apu->envelope_const[i] = apu->envelope_halt[i] = 0;
        apu->sweep_on[i] = apu->sweep_period[i] = apu->sweep_negate[i] = 0;
        apu->sweep_shift[i] = apu->sweep_reload[i] = 0;
    }
    apu->envelope3 = apu->envelope3_vol = apu->envelope3_const = apu->envelope3_halt = 0;
    for (unsigned i = 0; i < 4; i++) apu->env_count[i] = 0;
    apu->env_start = apu->noise_short = 0;
    apu->timer[3] = 3; /* noise period 4 */
    apu->triangle_halt = apu->triangle_linear = apu->triangle_value = 0;
    for (unsigned i = 0; i < 4; i++) apu->cpu_length[i] = 0;
    apu->frame_mode = apu->frame_irq = 0;
    apu->dmc_ctrl = apu->dmc_level = apu->dmc_start = apu->dmc_length = 0;
    apu->dmc_irq = apu->dmc_full = apu->dmc_buffer = apu->dmc_shift = 0;
    apu->dmc_bits = 8;
    apu->dmc_silent = 1;
    apu->dmc_at = apu->dmc_left = 0;
    apu->dmc_timer = 428;
    dmc_traced = 0;
    apu->seq_pos = 0;
    apu->enable = 0;
    apu->lfsr = 1;
    apu->env_div = apu->len_div = apu->sweep_div[0] = apu->sweep_div[1] = 0;
    apu->triangle_reload = 0;
    apu->sample_frac = 0;
}

/* a half frame of the CPU-time length counters */
static void half_frame(nes_apu_t *apu) {
    const uint8_t halt[4] = { apu->envelope_halt[0], apu->envelope_halt[1], apu->triangle_halt, apu->envelope3_halt };
    for (unsigned i = 0; i < 4; i++)
        if (apu->cpu_length[i] && !halt[i]) apu->cpu_length[i]--;
}

static void dmc_restart(nes_apu_t *apu) {
    apu->dmc_at = (uint16_t)(0xC000u | (unsigned)apu->dmc_start << 6);
    apu->dmc_left = (uint16_t)(((unsigned)apu->dmc_length << 4) + 1u);
}

void nes_apu_dmc_fill(nes_apu_t *apu, uint8_t byte) {
    apu->dmc_buffer = byte;
    apu->dmc_full = 1;
    apu->dmc_at = (uint16_t)((apu->dmc_at + 1u) | 0x8000u);
    if (--apu->dmc_left) return;
    if (apu->dmc_ctrl & 0x40) dmc_restart(apu);
    else if (apu->dmc_ctrl & 0x80) apu->dmc_irq = 1;
}

/* One output bit.  An idle channel is not clocked at all: its phase is not
 * observable enough to be worth a state that never stands still. */
static void dmc_run(nes_apu_t *apu, unsigned cycles) {
    if (apu->dmc_silent && !apu->dmc_full && !apu->dmc_left) return;
    const unsigned period = (apu->pal ? dmc_period_pal : dmc_period)[apu->dmc_ctrl & 15u];
    int t = apu->dmc_timer - (int)cycles;
    while (t <= 0) {
        t += (int)period;
        if (!apu->dmc_silent) {
            if (apu->dmc_shift & 1) { if (apu->dmc_level <= 125) apu->dmc_level += 2; }
            else if (apu->dmc_level >= 2) apu->dmc_level -= 2;
        }
        apu->dmc_shift >>= 1;
        if (!--apu->dmc_bits) {
            apu->dmc_bits = 8;
            apu->dmc_silent = !apu->dmc_full;
            if (apu->dmc_full) { apu->dmc_shift = apu->dmc_buffer; apu->dmc_full = 0; }
        }
    }
    apu->dmc_timer = (int16_t)t;
}

/* The frame sequencer: half frames at 14913 and at its last step (29829, or
 * 37281 with five steps), which in the four-step mode also raises the IRQ. */
void nes_apu_line(nes_apu_t *apu, unsigned cycles) {
    const unsigned half = apu->pal ? 16627u : 14913u;
    const unsigned last = apu->frame_mode & 0x80 ? (apu->pal ? 41565u : 37281u) : (apu->pal ? 33253u : 29829u);
    const unsigned old = apu->seq_pos;
    unsigned pos = old + cycles;
    if (old < half && pos >= half) half_frame(apu);
    if (old < last && pos >= last) {
        half_frame(apu);
        if (!(apu->frame_mode & 0xC0)) apu->frame_irq = 1;
    }
    if (pos > last) pos -= last + 1u;
    apu->seq_pos = (uint16_t)pos;
    dmc_run(apu, cycles);
    if (dmc_traced < DMC_TRACE) dmc_trace[dmc_traced++] = apu->dmc_level;
}

void nes_apu_write(nes_apu_t *apu, unsigned reg, uint8_t value) {
    const unsigned voice = reg >> 2;
    if (reg > 0x13) {
        if (reg == 0x15) {
            apu->enable = value & 0x1F;
            for (unsigned i = 0; i < 4; i++)
                if (!(value & (1u << i))) apu->length[i] = apu->cpu_length[i] = 0;
            apu->dmc_irq = 0;
            if (!(value & 0x10)) apu->dmc_left = 0;
            else if (!apu->dmc_left) dmc_restart(apu);
        } else if (reg == 0x17) {
            apu->frame_mode = value & 0xC0;
            apu->seq_pos = 0;
            if (value & 0x40) apu->frame_irq = 0;
            if (value & 0x80) half_frame(apu);
        }
        return;
    }
    if (voice == 4) { /* $4010-$4013 */
        switch (reg & 3) {
        case 0:
            apu->dmc_ctrl = value;
            if (!(value & 0x80)) apu->dmc_irq = 0;
            break;
        case 1: apu->dmc_level = value & 0x7F; break;
        case 2: apu->dmc_start = value; break;
        default: apu->dmc_length = value; break;
        }
        return;
    }
    switch (reg & 3) {
    case 0:
        if (voice < 2) {
            apu->duty[voice] = value >> 6;
            apu->envelope_halt[voice] = value & 0x20;
            apu->envelope_const[voice] = value & 0x10;
            apu->envelope_vol[voice] = value & 0x0F;
        } else if (voice == 2) {
            apu->triangle_halt = value & 0x80;
            apu->triangle_value = value & 0x7F;
        } else {
            apu->envelope3_halt = value & 0x20;
            apu->envelope3_const = value & 0x10;
            apu->envelope3_vol = value & 0x0F;
        }
        break;
    case 1:
        if (voice < 2) {
            apu->sweep_on[voice] = value & 0x80;
            apu->sweep_period[voice] = (value >> 4) & 7;
            apu->sweep_negate[voice] = value & 0x08;
            apu->sweep_shift[voice] = value & 7;
            apu->sweep_reload[voice] = 1;
        }
        break;
    case 2:
        if (voice == 3) { /* timer[3] is timer_run's reload: period - 1 */
            apu->timer[3] = (uint16_t)((apu->pal ? noise_period_pal : noise_period)[value & 0x0F] - 1);
            apu->noise_short = value & 0x80;
        } else apu->timer[voice] = (uint16_t)((apu->timer[voice] & 0x0700) | value);
        break;
    case 3:
        if (voice != 3)
            apu->timer[voice] = (uint16_t)((apu->timer[voice] & 0x00FF) | ((value & 7) << 8));
        if (apu->enable & (1u << voice))
            apu->length[voice] = apu->cpu_length[voice] = length_table[(value >> 3) & 0x1F];
        if (voice == 2) apu->triangle_reload = 1;
        else {
            apu->env_start |= (uint8_t)(1u << voice);
            if (voice < 2) apu->seq[voice] = 0;
        }
        break;
    }
}

uint8_t nes_apu_read(nes_apu_t *apu) {
    uint8_t out = (uint8_t)(apu->dmc_irq << 7 | apu->frame_irq << 6 | (apu->dmc_left ? 0x10 : 0));
    for (unsigned i = 0; i < 4; i++)
        if (apu->cpu_length[i]) out |= 1u << i;
    apu->frame_irq = 0;   /* the read acknowledges it */
    return out;
}

/* the frame sequencer's clocks, voice by voice: 240 Hz envelopes, 120 Hz
 * lengths and sweeps */
/* the envelope unit: a start flag, a divider of period V + 1 and the decay
 * level; it runs whether or not the constant volume is selected */
static void envelope_clock(nes_apu_t *apu, unsigned v, uint8_t *decay, unsigned period, unsigned loop) {
    if (apu->env_start >> v & 1) {
        apu->env_start &= (uint8_t)~(1u << v);
        *decay = 15;
        apu->env_count[v] = (uint8_t)period;
    } else if (apu->env_count[v]) apu->env_count[v]--;
    else {
        apu->env_count[v] = (uint8_t)period;
        if (*decay) (*decay)--;
        else if (loop) *decay = 15;
    }
}
static void pulse_envelope(nes_apu_t *apu, unsigned i) {
    envelope_clock(apu, i, &apu->envelope[i], apu->envelope_vol[i], apu->envelope_halt[i]);
}
static void noise_envelope(nes_apu_t *apu) {
    envelope_clock(apu, 3, &apu->envelope3, apu->envelope3_vol, apu->envelope3_halt);
}
static void linear_clock(nes_apu_t *apu) {
    if (apu->triangle_reload) apu->triangle_linear = apu->triangle_value;
    else if (apu->triangle_linear) apu->triangle_linear--;
    if (!apu->triangle_halt) apu->triangle_reload = 0;
}
static void length_clock(nes_apu_t *apu, unsigned i) {
    const int halted = i < 2 ? apu->envelope_halt[i] : i == 2 ? apu->triangle_halt : apu->envelope3_halt;
    if (apu->length[i] && !halted) apu->length[i]--;
}
/* pulse 1 adds the ones' complement, pulse 2 the two's */
static unsigned sweep_target(const nes_apu_t *apu, unsigned i) {
    const unsigned t = apu->timer[i], delta = t >> apu->sweep_shift[i];
    if (!apu->sweep_negate[i]) return t + delta;
    const unsigned down = delta + !i;
    return down > t ? 0 : t - down;
}
/* silenced by a short period or a target over $7FF, sweep enabled or not */
static int pulse_muted(const nes_apu_t *apu, unsigned i) {
    return apu->timer[i] < 8 || sweep_target(apu, i) > 0x7FF;
}
static void sweep_clock(nes_apu_t *apu, unsigned i) {
    if (!apu->sweep_div[i] && apu->sweep_on[i] && apu->sweep_shift[i] && !pulse_muted(apu, i))
        apu->timer[i] = (uint16_t)sweep_target(apu, i);
    if (!apu->sweep_div[i] || apu->sweep_reload[i]) {
        apu->sweep_reload[i] = 0;
        apu->sweep_div[i] = apu->sweep_period[i];
    } else apu->sweep_div[i]--;
}

/* Reciprocals of 1..32, rounded up, 18 fractional bits: with them a
 * division by any short period is a multiply and a shift, exact for the
 * runs the render loop passes (under 8192 cycles; the correction keeps
 * longer runs right, the Cortex-M0+ has no hardware division and its
 * __udivsi3 was the APU's first cost). */
#define APU_RECIP_SHIFT 18
#define APU_SHORT_RECIP(d) (((1u << APU_RECIP_SHIFT) + (d) - 1u) / (d))
static const uint32_t apu_recip[33] = {
    0,
    APU_SHORT_RECIP(1), APU_SHORT_RECIP(2), APU_SHORT_RECIP(3), APU_SHORT_RECIP(4),
    APU_SHORT_RECIP(5), APU_SHORT_RECIP(6), APU_SHORT_RECIP(7), APU_SHORT_RECIP(8),
    APU_SHORT_RECIP(9), APU_SHORT_RECIP(10), APU_SHORT_RECIP(11), APU_SHORT_RECIP(12),
    APU_SHORT_RECIP(13), APU_SHORT_RECIP(14), APU_SHORT_RECIP(15), APU_SHORT_RECIP(16),
    APU_SHORT_RECIP(17), APU_SHORT_RECIP(18), APU_SHORT_RECIP(19), APU_SHORT_RECIP(20),
    APU_SHORT_RECIP(21), APU_SHORT_RECIP(22), APU_SHORT_RECIP(23), APU_SHORT_RECIP(24),
    APU_SHORT_RECIP(25), APU_SHORT_RECIP(26), APU_SHORT_RECIP(27), APU_SHORT_RECIP(28),
    APU_SHORT_RECIP(29), APU_SHORT_RECIP(30), APU_SHORT_RECIP(31), APU_SHORT_RECIP(32),
};

/* A channel's timer over `run` cycles, in closed form: the per-cycle rule
 * is "at 0, reload the period and step, else count down", so the first
 * step comes after counter + 1 cycles and the next ones every timer + 1.
 * Returns the steps taken; the counter is left where the cycles leave it. */
static inline unsigned timer_run(unsigned *counter, unsigned timer, unsigned run) {
    unsigned c = *counter;
    if (run <= c) { *counter = c - run; return 0; }
    run -= c + 1;
    unsigned steps = 1;
    if (timer < 32) { /* short periods (or none: a silent voice's 0) */
        unsigned d = timer + 1, q = (run * apu_recip[d]) >> APU_RECIP_SHIFT;
        while (q * d > run) q--; /* rounded-up reciprocal: never short of the quotient */
        steps += q;
        run -= q * d;
    } else {
        while (run > timer) { run -= timer + 1; steps++; }
    }
    *counter = timer - run;
    return steps;
}

/* The noise's 15-bit LFSR, k steps at once.  A step shifts right and puts
 * bit 0 ^ bit 1 in bit 14; the bits a step reads are still the original
 * ones for the first 14 steps, so k <= 14 steps insert (lfsr ^ lfsr >> 1)'s
 * low k bits, landing from bit 15 - k up.  A short period steps it some
 * forty times a sample: one at a time it was the APU's main cost. */
static inline uint16_t lfsr_run(uint32_t r, unsigned k) {
    for (; k >= 14; k -= 14) r = (r >> 14) | (((r ^ (r >> 1)) & 0x3FFFu) << 1);
    if (k) r = (r >> k) | (((r ^ (r >> 1)) & ((1u << k) - 1)) << (15 - k));
    return (uint16_t)r;
}

/* the short sequence taps bit 6: its bits stay the original ones for 9 steps */
static inline uint16_t lfsr_short(uint32_t r, unsigned k) {
    for (; k >= 8; k -= 8) r = (r >> 8) | (((r ^ (r >> 6)) & 0xFFu) << 7);
    if (k) r = (r >> k) | (((r ^ (r >> 6)) & ((1u << k) - 1)) << (15 - k));
    return (uint16_t)r;
}
static inline uint16_t noise_run(const nes_apu_t *apu, uint32_t r, unsigned k) {
    return apu->noise_short ? lfsr_short(r, k) : lfsr_run(r, k);
}

/* The render runs a chunk of samples at a time: first the CPU cycles each
 * sample spans and the frame-sequencer marks among them (a mark applies
 * after the steps of its cycle), then each voice over the whole chunk with
 * its state in locals and its output levels redone only at the marks, the
 * levels summed per sample.  Per voice the order of steps, marks and
 * reads is the one of clocking every voice cycle by cycle (1.8 million
 * iterations a second, more than the SAMD21 has). */
#define APU_CHUNK 128u
/* the sequencer's quarter and half frames: 240/120 Hz, PAL 200/100 */
#define APU_ENV_CYCLES (NES_APU_CPU_HZ / 240)
#define APU_PAL_ENV_CYCLES (NES_APU_PAL_CPU_HZ / 200)
/* kind: 1 envelopes, 2 lengths; pre: cycles since the sample's start or
 * the previous mark in it; at: cycles since the chunk's start */
typedef struct { uint8_t sample, kind; uint16_t pre, at; } apu_mark;
typedef struct {
    uint16_t cycles[APU_CHUNK]; /* each sample's */
    apu_mark mark[24];
    unsigned marks, n, total;
    uint16_t mix[APU_CHUNK]; /* MIX_* units */
} apu_chunk;

static void pulse_levels(const nes_apu_t *apu, unsigned i, uint16_t *level) {
    const unsigned on = apu->length[i] && !pulse_muted(apu, i);
    const unsigned volume = !on ? 0 : apu->envelope_const[i] ? apu->envelope_vol[i] : apu->envelope[i];
    for (unsigned k = 0; k < 8; k++) level[k] = (uint16_t)(duty_table[apu->duty[i]][k] * volume * MIX_PULSE);
}

/* A voice that is silent at the chunk's start stays so through it (its
 * length only counts down; a period under 8 is one the sweep leaves): it
 * only steps, from mark to mark (under 7457 cycles: timer_run's exact
 * range).  mark(apu, i, kind) applies a mark to voice i. */
static void pulse_mark(nes_apu_t *apu, unsigned i, unsigned kind) {
    if (kind & 1) pulse_envelope(apu, i);
    if (kind & 2) { length_clock(apu, i); sweep_clock(apu, i); }
}

/* A pulse's timer counts APU cycles, two CPU cycles each: its sequencer
 * steps every 2 * (timer + 1) CPU cycles, 1789773 / (16 * (timer + 1)) Hz
 * for the eight steps. */
static void pulse_pass(nes_apu_t *apu, unsigned i, apu_chunk *ch) {
    unsigned c = apu->counter[i], seq = apu->seq[i];
    if (!apu->length[i] || pulse_muted(apu, i)) {
        unsigned at = 0;
        for (const apu_mark *mk = ch->mark; mk != ch->mark + ch->marks; mk++) {
            seq += timer_run(&c, 2u * apu->timer[i] + 1u, mk->at - at);
            at = mk->at;
            pulse_mark(apu, i, mk->kind);
        }
        seq += timer_run(&c, 2u * apu->timer[i] + 1u, ch->total - at);
        apu->counter[i] = (uint16_t)c;
        apu->seq[i] = (uint8_t)(seq & 7);
        return;
    }
    uint16_t level[8];
    pulse_levels(apu, i, level);
    const apu_mark *mk = ch->mark, *const mk_end = ch->mark + ch->marks;
    for (unsigned s = 0; s < ch->n; s++) {
        unsigned run = ch->cycles[s];
        for (; mk != mk_end && mk->sample == s; mk++) {
            seq += timer_run(&c, 2u * apu->timer[i] + 1u, mk->pre);
            run -= mk->pre;
            pulse_mark(apu, i, mk->kind);
            pulse_levels(apu, i, level);
        }
        seq += timer_run(&c, 2u * apu->timer[i] + 1u, run);
        ch->mix[s] += level[seq & 7];
    }
    apu->counter[i] = (uint16_t)c;
    apu->seq[i] = (uint8_t)(seq & 7);
}

/* the triangle steps while its length and linear counters are not zero:
 * both only change at the marks */
static inline unsigned triangle_run(nes_apu_t *apu, unsigned *c, unsigned seq, unsigned run) {
    const unsigned k = timer_run(c, apu->timer[2], run);
    if (k) {
        if (apu->length[2] && apu->triangle_linear) seq += k;
    }
    return seq;
}

static void triangle_pass(nes_apu_t *apu, apu_chunk *ch) {
    unsigned c = apu->counter[2], seq = apu->seq[2];
    const apu_mark *mk = ch->mark, *const mk_end = ch->mark + ch->marks;
    if (!apu->length[2]) {
        unsigned at = 0;
        for (; mk != mk_end; mk++) {
            seq = triangle_run(apu, &c, seq, mk->at - at);
            at = mk->at;
            if (mk->kind & 1) linear_clock(apu);
            if (mk->kind & 2) length_clock(apu, 2);
        }
        seq = triangle_run(apu, &c, seq, ch->total - at);
        apu->counter[2] = (uint16_t)c;
        apu->seq[2] = (uint8_t)(seq & 31);
        return;
    }
    for (unsigned s = 0; s < ch->n; s++) {
        unsigned run = ch->cycles[s];
        for (; mk != mk_end && mk->sample == s; mk++) {
            seq = triangle_run(apu, &c, seq, mk->pre);
            run -= mk->pre;
            if (mk->kind & 1) linear_clock(apu);
            if (mk->kind & 2) length_clock(apu, 2);
        }
        seq = triangle_run(apu, &c, seq, run) & 31;
        if (apu->length[2]) ch->mix[s] += (uint16_t)(triangle_steps[seq] * MIX_TRIANGLE);
    }
    apu->counter[2] = (uint16_t)c;
    apu->seq[2] = (uint8_t)seq;
}

static void noise_pass(nes_apu_t *apu, apu_chunk *ch) {
    unsigned c = apu->counter[3], lfsr = apu->lfsr, steps;
    const apu_mark *mk = ch->mark, *const mk_end = ch->mark + ch->marks;
    if (!apu->length[3]) {
        unsigned at = 0;
        for (; mk != mk_end; mk++) {
            if ((steps = timer_run(&c, apu->timer[3], mk->at - at))) lfsr = noise_run(apu, lfsr, steps);
            at = mk->at;
            if (mk->kind & 1) noise_envelope(apu);
            if (mk->kind & 2) length_clock(apu, 3);
        }
        if ((steps = timer_run(&c, apu->timer[3], ch->total - at))) lfsr = noise_run(apu, lfsr, steps);
        apu->counter[3] = (uint16_t)c;
        apu->lfsr = (uint16_t)lfsr;
        return;
    }
    unsigned volume = !apu->length[3] ? 0 : apu->envelope3_const ? apu->envelope3_vol : apu->envelope3;
    for (unsigned s = 0; s < ch->n; s++) {
        unsigned run = ch->cycles[s];
        for (; mk != mk_end && mk->sample == s; mk++) {
            if ((steps = timer_run(&c, apu->timer[3], mk->pre))) lfsr = noise_run(apu, lfsr, steps);
            run -= mk->pre;
            if (mk->kind & 1) noise_envelope(apu);
            if (mk->kind & 2) length_clock(apu, 3);
            volume = !apu->length[3] ? 0 : apu->envelope3_const ? apu->envelope3_vol : apu->envelope3;
        }
        if ((steps = timer_run(&c, apu->timer[3], run))) lfsr = noise_run(apu, lfsr, steps);
        if (!(lfsr & 1)) ch->mix[s] += (uint16_t)(volume * MIX_NOISE);
    }
    apu->counter[3] = (uint16_t)c;
    apu->lfsr = (uint16_t)lfsr;
}

void nes_apu_render(nes_apu_t *apu, uint8_t *dst, unsigned n, unsigned rate) {
    /* whole CPU cycles per sample, the remainder carried: the quotient and
     * the remainder once per rate (the frontends keep one rate), an add and
     * a compare per sample (sample_frac stays below rate); chunks short
     * enough for the marks array (eight envelope periods) */
    static M0_TL unsigned cached_rate, cached_hz, whole, part, chunk;
    const unsigned hz = apu->pal ? NES_APU_PAL_CPU_HZ : NES_APU_CPU_HZ;
    const unsigned env_cycles = apu->pal ? APU_PAL_ENV_CYCLES : APU_ENV_CYCLES;
    const unsigned len_cycles = apu->pal ? NES_APU_PAL_CPU_HZ / 100 : NES_APU_CPU_HZ / 120;
    if (rate != cached_rate || hz != cached_hz) {
        cached_rate = rate;
        cached_hz = hz;
        whole = hz / rate;
        part = hz % rate;
        chunk = 8u * env_cycles / (whole + 1);
        if (chunk > APU_CHUNK) chunk = APU_CHUNK;
        if (!chunk) chunk = 1;
    }
    static M0_TL apu_chunk ch;
    /* the traced lines spread over the n samples, without a division */
    const unsigned total = n, lines = dmc_traced;
    unsigned line = 0, spread = 0;
    while (n) {
        ch.n = n < chunk ? n : chunk;
        ch.marks = 0;
        ch.total = 0;
        for (unsigned s = 0; s < ch.n; s++) {
            apu->sample_frac += part;
            unsigned left = whole, pre = 0;
            if (apu->sample_frac >= rate) { apu->sample_frac -= rate; left++; }
            ch.cycles[s] = (uint16_t)left;
            ch.mix[s] = 0;
            ch.total += left;
            while (left) {
                unsigned run = left, kind = 0;
                const unsigned to_env = env_cycles - apu->env_div;
                const unsigned to_len = len_cycles - apu->len_div;
                if (run > to_env) run = to_env;
                if (run > to_len) run = to_len;
                left -= run;
                pre += run;
                apu->env_div += run;
                if (apu->env_div >= env_cycles) { apu->env_div = 0; kind |= 1; }
                apu->len_div += run;
                if (apu->len_div >= len_cycles) { apu->len_div = 0; kind |= 2; }
                if (kind) {
                    ch.mark[ch.marks++] = (apu_mark){ (uint8_t)s, (uint8_t)kind, (uint16_t)pre,
                                                      (uint16_t)(ch.total - left) };
                    pre = 0;
                }
            }
        }
        pulse_pass(apu, 0, &ch);
        pulse_pass(apu, 1, &ch);
        triangle_pass(apu, &ch);
        noise_pass(apu, &ch);
        for (unsigned s = 0; s < ch.n; s++) {
            const unsigned level = lines ? dmc_trace[line] : apu->dmc_level;
            const unsigned out = 128u + ((ch.mix[s] + level * MIX_DMC) >> 8);
            dst[s] = (uint8_t)(out > 255u ? 255u : out); /* only full DMC peaks clip */
            for (spread += lines; spread >= total; spread -= total)
                if (line + 1u < lines) line++;
        }
        dst += ch.n;
        n -= ch.n;
    }
    dmc_traced = 0;
}
