/* The S-DSP, the sound generator of the SNES audio unit.
 *
 * Written from the hardware description in Martin Korth's "fullsnes" (BRR,
 * pitch, envelope, echo and low level timing chapters).  The chip spreads one
 * 32 kHz stereo sample over 32 clocks, T0 to T31, and this file keeps that
 * chart: each clock does the memory and register accesses the chart gives it,
 * so a program that polls ENVX, OUTX or ENDX, or that shares its RAM with the
 * echo buffer, sees them change at the right clock.
 *
 * A voice passes through six steps, one clock apart:
 *   DIRECTORY  the sample's address, pitch low, ADSR1
 *   HEADER     pitch high, the BRR header and first data byte
 *   LEVEL      interpolation, envelope, key on and key off
 *   LEFT       left volume; the next four BRR samples when they are due
 *   RIGHT      right volume; the end flag
 *   then ENDX, OUTX and ENVX are published one clock apart.
 * HEADER and LEVEL share a clock except for voice 0, whose accesses are spread
 * around those of the echo unit (pitch at T23, header at T26, level at T31). */
#include "snes.h"

#if __has_include("snes_config.h") /* a generated project's: SNES_DSP_BLOCK */
#include "snes_config.h"
#endif

#include <stddef.h>
#include <string.h>

enum { R_VOLL, R_VOLR, R_PITCHL, R_PITCHH, R_SRCN, R_ADSR1, R_ADSR2, R_GAIN, R_ENVX, R_OUTX };
enum {
    R_MVOLL = 0x0C, R_MVOLR = 0x1C, R_EVOLL = 0x2C, R_EVOLR = 0x3C,
    R_KON = 0x4C, R_KOFF = 0x5C, R_FLG = 0x6C, R_ENDX = 0x7C,
    R_EFB = 0x0D, R_PMON = 0x2D, R_NON = 0x3D, R_EON = 0x4D,
    R_DIR = 0x5D, R_ESA = 0x6D, R_EDL = 0x7D, R_FIR = 0x0F
};
enum { ENV_RELEASE, ENV_ATTACK, ENV_DECAY, ENV_SUSTAIN };
enum { KEY_ON_SAMPLES = 5, GROUP = 0x4000 /* four samples of pitch counter */ };

static const int16_t gauss[512] = {
#include "snes_dsp_gauss.inc"
};

/* The 31 envelope and noise periods are 1, 3 or 5 times a power of two.  Three
 * down counters cover the families; these tables give, for each counter value,
 * the set of rates that step (bit n = rate n). */
#define PERIOD1 2048
#define PERIOD3 1536
#define PERIOD5 1280
static uint32_t due1[PERIOD1], due3[PERIOD3], due5[PERIOD5];

static void build_rate_tables(void) {
    if (due1[0]) return;
    /* rates 1, 2, 3 are 2048, 1536, 1280; every third rate halves the period */
    for (unsigned rate = 1; rate <= 30; rate++) {
        const unsigned family = (rate - 1) % 3, halvings = (rate - 1) / 3;
        uint32_t *table = family == 0 ? due1 : family == 1 ? due3 : due5;
        const unsigned size = family == 0 ? PERIOD1 : family == 1 ? PERIOD3 : PERIOD5;
        unsigned step = size >> halvings;
        for (unsigned at = 0; at < size; at += step) table[at] |= 1u << rate;
    }
    for (unsigned at = 0; at < PERIOD1; at++) due1[at] |= 1u << 31; /* every sample */
}

static inline int clamp16(int v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; }
static inline int8_t sreg(const snes_dsp_t *d, unsigned at) { return (int8_t)d->regs[at]; }
static inline uint8_t aram(unsigned at) { return machine.smp.ram[at & 0xFFFF]; }
static inline unsigned aram16(unsigned at) { return aram(at) | (unsigned)aram(at + 1) << 8; }

/* ---- a yielded SMP instruction is run again: undo what the DSP did ---- */

#define CORE_BYTES offsetof(snes_dsp_t, ring)
static struct {
    uint8_t core[CORE_BYTES];
    uint16_t ring_w;
    uint8_t idle;
    uint32_t idle_pending;
    uint32_t block_owed;
    unsigned writes;
    struct { uint16_t at; uint8_t old; } echo[16];
} undo;

void snes_dsp_snapshot(void) {
    memcpy(undo.core, &machine.dsp, CORE_BYTES);
    undo.ring_w = machine.dsp.ring_w;
    undo.idle = machine.dsp_idle;
    undo.idle_pending = machine.dsp_idle_pending;
    undo.block_owed = machine.dsp_block_owed;
    undo.writes = 0;
}

void snes_dsp_restore(void) {
    while (undo.writes) {
        undo.writes--;
        machine.smp.ram[undo.echo[undo.writes].at] = undo.echo[undo.writes].old;
    }
    memcpy(&machine.dsp, undo.core, CORE_BYTES);
    machine.dsp.ring_w = undo.ring_w;
    machine.dsp_idle = undo.idle;
    machine.dsp_idle_pending = undo.idle_pending;
    machine.dsp_block_owed = undo.block_owed;
}

static void echo_store(unsigned at, uint8_t v) {
    at &= 0xFFFF;
    if (undo.writes < sizeof undo.echo / sizeof *undo.echo) {
        undo.echo[undo.writes].at = (uint16_t)at;
        undo.echo[undo.writes++].old = machine.smp.ram[at];
    }
    if (!(machine.smp.test_xor & 0x02)) machine.smp.ram[at] = v;   /* TEST bit 1 */
}

/* ---- voices ---- */

/* Four BRR nibbles become four samples.  Samples are held doubled (bit 0
 * clear): the chip has 15 bits and lets the sixteenth fall off. */
static void brr_decode_group(snes_dsp_voice_t *v, unsigned header, unsigned data) {
    const unsigned shift = header >> 4, filter = header >> 2 & 3;
    int old = v->sample[(v->oldest + 11) % 12] >> 1;
    int older = v->sample[(v->oldest + 10) % 12] >> 1;
    for (unsigned i = 0; i < 4; i++, data <<= 4) {
        const int nibble = (int16_t)(data & 0xFFFF) >> 12;
        int s = shift <= 12 ? nibble * (1 << shift) >> 1 : nibble < 0 ? -0x800 : 0;
        if (filter == 1) s += old + (-old >> 4);
        else if (filter == 2) s += old * 2 + (old * -3 >> 5) - older + (older >> 4);
        else if (filter == 3) s += old * 2 + (old * -13 >> 6) - older + (older * 3 >> 4);
        older = old;
        v->sample[v->oldest + i] = (int16_t)(clamp16(s) * 2);
        old = v->sample[v->oldest + i] >> 1;
    }
    v->oldest = v->oldest == 8 ? 0 : (uint8_t)(v->oldest + 4);
}

static int interpolate(const snes_dsp_voice_t *v) {
    const unsigned index = v->position >> 4 & 0xFF;
    unsigned at = v->oldest + (v->position >> 12);
    const int t0 = v->sample[at >= 12 ? at - 12 : at];
    at++;
    const int t1 = v->sample[at >= 12 ? at - 12 : at];
    at++;
    const int t2 = v->sample[at >= 12 ? at - 12 : at];
    at++;
    const int t3 = v->sample[at >= 12 ? at - 12 : at];
    /* only the last addition saturates; the ones before wrap at 16 bits */
    int sum = gauss[0xFF - index] * t0 >> 11;
    sum += gauss[0x1FF - index] * t1 >> 11;
    sum += gauss[0x100 + index] * t2 >> 11;
    sum = (int16_t)sum + (gauss[index] * t3 >> 11);
    return clamp16(sum) & ~1;
}

static void envelope_step(snes_dsp_t *d, snes_dsp_voice_t *v, const uint8_t *r) {
    if (v->phase == ENV_RELEASE) {
        v->level = (int16_t)(v->level > 8 ? v->level - 8 : 0);
        return;
    }
    if (!(d->adsr1 & 0x80)) {
        const uint8_t control = r[R_GAIN];
        if (control < 0x80) { /* direct gain: level = control << 4, rate 31 */
            const int level = (int)control << 4;
            if (v->phase == ENV_DECAY && (level >> 8) == (int)(control >> 5))
                v->phase = ENV_SUSTAIN;
            v->unclipped = (int16_t)level;
            if (d->due & 0x80000000u) v->level = (int16_t)level;
            return;
        }
    }
    const int decrease = -((v->level - 1) >> 8) - 1;
    int level = v->level;
    unsigned rate, control;
    if (d->adsr1 & 0x80) {
        control = r[R_ADSR2];
        if (v->phase == ENV_ATTACK) {
            rate = (d->adsr1 & 15u) * 2 + 1;
            level += rate == 31 ? 0x400 : 0x20;
        } else {
            rate = v->phase == ENV_DECAY ? (d->adsr1 >> 4 & 7u) * 2 + 16 : control & 31u;
            level += decrease;
        }
    } else {
        control = r[R_GAIN];
        rate = control & 31u;
        switch (control >> 5) {
        case 4: level -= 0x20; break;
        case 5: level += decrease; break;
        case 6: level += 0x20; break;
        case 7: level += (unsigned)v->unclipped < 0x600 ? 0x20 : 8; break;
        default: level = (int)control << 4; rate = 31; break;
        }
    }
    /* the phase follows the computed level even when the rate holds it back */
    if (v->phase == ENV_DECAY && level >> 8 == (int)(control >> 5)) v->phase = ENV_SUSTAIN;
    v->unclipped = (int16_t)level;
    if (level < 0 || level > 0x7FF) {
        level = level < 0 ? 0 : 0x7FF;
        if (v->phase == ENV_ATTACK) v->phase = ENV_DECAY;
    }
    if (d->due >> rate & 1u) v->level = (int16_t)level;
}

static void voice_directory(snes_dsp_t *d, unsigned n) {
    const unsigned entry = d->entry;
    /* the start address while the voice is being keyed on, else the loop */
    d->next_block = (uint16_t)aram16(d->voice[n].key_on ? entry : entry + 2);
    d->adsr1 = d->regs[n << 4 | R_ADSR1];
    d->pitch = d->regs[n << 4 | R_PITCHL];
}

static void voice_pitch(snes_dsp_t *d, unsigned n) {
    d->pitch |= (uint16_t)((d->regs[n << 4 | R_PITCHH] & 0x3F) << 8);
}

static void voice_header(snes_dsp_t *d, unsigned n) {
    const snes_dsp_voice_t *v = &d->voice[n];
    d->header = aram(v->block);
    d->data = aram(v->block + v->offset);
}

static void voice_level(snes_dsp_t *d, unsigned n) {
    snes_dsp_voice_t *v = &d->voice[n];
    const unsigned bit = 1u << n;
    int step = d->pitch;
    if (d->pmon & bit) step += (d->output >> 5) * step >> 10; /* the voice before */

    if (v->key_on) {
        if (v->key_on == KEY_ON_SAMPLES) {
            v->block = d->next_block;
            v->offset = 1;
            v->oldest = 0;
            d->header = 0;
        }
        v->level = v->unclipped = 0;
        /* silent samples 2 to 4 fetch the first twelve samples */
        v->key_on--;
        v->position = v->key_on & 3 ? GROUP : 0;
        step = 0;
    }
    d->step = (uint16_t)step;

    /* a silent envelope gives 0 whatever the wave: no interpolation */
    const int wave = !v->level ? 0 : d->non & bit ? (int16_t)(d->noise * 2) : interpolate(v);
    d->output = (int16_t)((wave * v->level >> 11) & ~1);
    v->envx = (uint8_t)(v->level >> 4);

    /* soft reset, or a block marked end without loop: silence at once */
    if (d->regs[R_FLG] & 0x80 || (d->header & 3) == 1) {
        v->phase = ENV_RELEASE;
        v->level = 0;
    }
    if (d->key_poll) {
        if (d->koff & bit) v->phase = ENV_RELEASE;
        if (d->kon & bit) {
            v->key_on = KEY_ON_SAMPLES;
            v->phase = ENV_ATTACK;
        }
    }
    if (!v->key_on) envelope_step(d, v, d->regs + (n << 4));
}

static void voice_mix(snes_dsp_t *d, unsigned n, unsigned side) {
    if (!d->output) return; /* adds nothing to either mix */
    const int amp = d->output * sreg(d, n << 4 | side) >> 7;
    d->mix[side] = (int16_t)clamp16(d->mix[side] + amp);
    if (d->eon >> n & 1) d->echo_mix[side] = (int16_t)clamp16(d->echo_mix[side] + amp);
}

static void voice_left(snes_dsp_t *d, unsigned n) {
    snes_dsp_voice_t *v = &d->voice[n];
    voice_mix(d, n, 0);
    d->ended = 0;
    if (v->position >= GROUP) {
        brr_decode_group(v, d->header, (unsigned)d->data << 8 | aram(v->block + v->offset + 1));
        v->offset += 2;
        if (v->offset == 9) {
            v->offset = 1;
            v->block += 9;
            if (d->header & 1) {
                v->block = d->next_block;
                d->ended = 1;
            }
        }
    }
    const unsigned position = (v->position & (GROUP - 1)) + d->step;
    v->position = (uint16_t)(position > 0x7FFF ? 0x7FFF : position);
}

static void voice_right(snes_dsp_t *d, unsigned n) {
    voice_mix(d, n, 1);
    d->endx = (uint8_t)(d->regs[R_ENDX] | d->ended << n);
    if (d->voice[n].key_on == KEY_ON_SAMPLES) d->endx &= (uint8_t)~(1u << n);
}

/* ---- echo and output ---- */

static void echo_read(snes_dsp_t *d, unsigned side) {
    const int s = (int16_t)aram16(d->echo_address + side * 2u);
    d->history[side][d->history_at] = (int16_t)(s >> 1);
}

/* tap 0 weighs the oldest of the eight samples, tap 7 the newest */
static void fir_tap(snes_dsp_t *d, unsigned tap) {
    for (unsigned side = 0; side < 2; side++) {
        const int part = d->history[side][(d->history_at + 1 + tap) & 7] *
                         sreg(d, R_FIR + tap * 0x10) >> 6;
        d->fir[side] = tap < 7 ? (int16_t)(d->fir[side] + part)
                               : (int16_t)(clamp16(d->fir[side] + part) & ~1);
    }
}

static void output_side(snes_dsp_t *d, unsigned side) {
    const int dry = (int16_t)(d->mix[side] * sreg(d, R_MVOLL + side * 0x10) >> 7);
    const int wet = (int16_t)(d->fir[side] * sreg(d, R_EVOLL + side * 0x10) >> 7);
    d->out[side] = (int16_t)clamp16(dry + wet);
}

static void echo_feedback(snes_dsp_t *d, unsigned side) {
    const int back = (int16_t)(d->fir[side] * sreg(d, R_EFB) >> 7);
    d->echo_mix[side] = (int16_t)(clamp16(d->echo_mix[side] + back) & ~1);
}

static void echo_write(snes_dsp_t *d, unsigned side) {
    if (!(d->echo_off & 0x20)) {
        const uint16_t s = (uint16_t)d->echo_mix[side];
        echo_store(d->echo_address + side * 2u, (uint8_t)s);
        echo_store(d->echo_address + side * 2u + 1, (uint8_t)(s >> 8));
    }
    d->echo_mix[side] = 0;
}

static void echo_advance(snes_dsp_t *d) {
    /* a new EDL only counts when the ring starts over */
    if (!d->echo_at) d->echo_size = (uint16_t)((d->regs[R_EDL] & 15) * 0x800);
    d->echo_at = (uint16_t)(d->echo_at + 4);
    if (d->echo_at >= d->echo_size) d->echo_at = 0;
}

static void push_output(snes_dsp_t *d) {
    const int muted = d->regs[R_FLG] & 0x40;
    for (unsigned side = 0; side < 2; side++) {
        d->ring[d->ring_w] = muted ? 0 : d->out[side];
        d->ring_w = (d->ring_w + 1) & 8191;
        d->mix[side] = 0;
    }
}

static void rates_advance(snes_dsp_t *d) {
    d->count1 = d->count1 ? d->count1 - 1 : PERIOD1 - 1;
    d->count3 = d->count3 ? d->count3 - 1 : PERIOD3 - 1;
    d->count5 = d->count5 ? d->count5 - 1 : PERIOD5 - 1;
    d->due = due1[d->count1] | due3[d->count3] | due5[d->count5];
    if (d->due >> (d->regs[R_FLG] & 31) & 1u)
        d->noise = (uint16_t)(d->noise >> 1 | ((d->noise ^ d->noise >> 1) & 1) << 14);
}

/* ---- the clock ---- */

/* what voices 0 to 7 do at each clock: the voice for each step, or -1.
 * Voice n > 0 starts at clock 3n - 2 (voice 0 at 22); its level clock is the
 * next one (31 for voice 0), then left, right, ENDX, OUTX and ENVX follow. */
typedef struct { int8_t directory, pitch, header, level, left, right, endx, outx, envx, srcn; } slot_t;
static const slot_t chart[32] = {
    {-1,-1,-1,-1, 0,-1,-1,-1,-1, 2},
    { 1,-1,-1,-1,-1, 0,-1,-1,-1,-1},
    {-1, 1, 1, 1,-1,-1,-1,-1,-1,-1},
    {-1,-1,-1,-1, 1,-1, 0,-1,-1, 3},
    { 2,-1,-1,-1,-1, 1,-1, 0,-1,-1},
    {-1, 2, 2, 2,-1,-1,-1,-1, 0,-1},
    {-1,-1,-1,-1, 2,-1, 1,-1,-1, 4},
    { 3,-1,-1,-1,-1, 2,-1, 1,-1,-1},
    {-1, 3, 3, 3,-1,-1,-1,-1, 1,-1},
    {-1,-1,-1,-1, 3,-1, 2,-1,-1, 5},
    { 4,-1,-1,-1,-1, 3,-1, 2,-1,-1},
    {-1, 4, 4, 4,-1,-1,-1,-1, 2,-1},
    {-1,-1,-1,-1, 4,-1, 3,-1,-1, 6},
    { 5,-1,-1,-1,-1, 4,-1, 3,-1,-1},
    {-1, 5, 5, 5,-1,-1,-1,-1, 3,-1},
    {-1,-1,-1,-1, 5,-1, 4,-1,-1, 7},
    { 6,-1,-1,-1,-1, 5,-1, 4,-1,-1},
    {-1, 6, 6, 6,-1,-1,-1,-1, 4,-1},
    {-1,-1,-1,-1, 6,-1, 5,-1,-1, 0},
    { 7,-1,-1,-1,-1, 6,-1, 5,-1,-1},
    {-1, 7, 7, 7,-1,-1,-1,-1, 5,-1},
    {-1,-1,-1,-1, 7,-1, 6,-1,-1, 1},
    { 0,-1,-1,-1,-1, 7,-1, 6,-1,-1},
    {-1, 0,-1,-1,-1,-1,-1,-1, 6,-1},
    {-1,-1,-1,-1,-1,-1, 7,-1,-1,-1},
    {-1,-1,-1,-1,-1,-1,-1, 7,-1,-1},
    {-1,-1, 0,-1,-1,-1,-1,-1, 7,-1},
    {-1,-1,-1,-1,-1,-1,-1,-1,-1,-1},
    {-1,-1,-1,-1,-1,-1,-1,-1,-1,-1},
    {-1,-1,-1,-1,-1,-1,-1,-1,-1,-1},
    {-1,-1,-1,-1,-1,-1,-1,-1,-1,-1},
    {-1,-1,-1, 0,-1,-1,-1,-1,-1,-1},
};

/* one clock; inlined once per clock number, so the chart folds away */
static inline __attribute__((always_inline)) void dsp_tick(snes_dsp_t *d, const unsigned t) {
    const slot_t *s = &chart[t];
    d->clock = (uint8_t)((t + 1) & 31);

    /* published values first: they were computed clocks ago */
    if (s->envx >= 0) d->regs[s->envx << 4 | R_ENVX] = d->envx;
    if (s->outx >= 0) d->regs[s->outx << 4 | R_OUTX] = d->outx;
    if (s->endx >= 0) {
        d->regs[R_ENDX] = d->endx;
        d->envx = d->voice[s->endx].envx;
    }
    /* OUTX leaves the voice one clock after its right volume, just before the
     * next voice's level replaces the shared output */
    if (chart[(t + 31) & 31].right >= 0) d->outx = (uint8_t)(d->output >> 8);
    if (s->right >= 0) voice_right(d, (unsigned)s->right);
    if (s->left >= 0) voice_left(d, (unsigned)s->left);

    switch (t) {
    case 23:
        d->history_at = (d->history_at + 1) & 7;
        d->echo_address = (uint16_t)(d->esa * 0x100u + d->echo_at);
        echo_read(d, 0);
        d->fir[0] = d->fir[1] = 0;
        fir_tap(d, 0);
        break;
    case 24:
        echo_read(d, 1);
        fir_tap(d, 1);
        fir_tap(d, 2);
        break;
    case 25: for (unsigned tap = 3; tap < 6; tap++) fir_tap(d, tap); break;
    case 26: fir_tap(d, 6); fir_tap(d, 7); break;
    case 27: /* EFB is read once, for both sides */
        output_side(d, 0);
        echo_feedback(d, 0);
        echo_feedback(d, 1);
        break;
    case 28:
        output_side(d, 1);
        push_output(d);
        d->pmon = d->regs[R_PMON] & 0xFE;
        break;
    case 29:
        d->non = d->regs[R_NON];
        d->eon = d->regs[R_EON];
        d->dir = d->regs[R_DIR];
        d->echo_off = d->regs[R_FLG];
        break;
    case 30:
        /* keys are polled every other sample; a KON is forgotten once served */
        d->key_poll ^= 1;
        if (d->key_poll) d->kon_written &= (uint8_t)~d->kon;
        d->esa = d->regs[R_ESA];
        echo_advance(d);
        echo_write(d, 0);
        d->echo_off = d->regs[R_FLG];
        break;
    case 31:
        if (d->key_poll) {
            d->kon = d->kon_written;
            d->koff = d->regs[R_KOFF];
        }
        rates_advance(d);
        echo_write(d, 1);
        break;
    default: break;
    }

    if (s->pitch >= 0) voice_pitch(d, (unsigned)s->pitch);
    if (s->header >= 0) voice_header(d, (unsigned)s->header);
    if (s->level >= 0) voice_level(d, (unsigned)s->level);
    if (s->directory >= 0) voice_directory(d, (unsigned)s->directory);
    if (s->srcn >= 0) {
        /* reading the next voice's SRCN turns the one held into an address */
        d->entry = (uint16_t)(d->dir * 0x100u + d->srcn * 4u);
        d->srcn = d->regs[s->srcn << 4 | R_SRCN];
    }
}

/* Before any DSP register write, voices are silent, the envelope is at
 * zero and every coefficient is zero.  The only state a clock updates is
 * the echo read latch (the four bytes at the echo page, $0000-$0003),
 * the published/ring writes at clocks 28-31 and the three rate counters.
 * Reproduce exactly those transitions without running the eight voices and
 * the echo FIR; once the first register write arrives, snes_dsp_write
 * clears dsp_idle and the full chart takes over. */
static inline void dsp_idle_tick(snes_dsp_t *d) {
    const unsigned t = d->clock & 31u;
    d->clock = (uint8_t)((t + 1) & 31u);
    switch (t) {
    case 1: case 4: case 7: case 10: case 13: case 16: case 19: case 22:
        d->next_block = (uint16_t)(aram16(0x0002u));
        d->adsr1 = d->regs[R_ADSR1];
        d->pitch = d->regs[R_PITCHL];
        break;
    case 2: case 5: case 8: case 11: case 14: case 17: case 20: case 26:
        d->header = aram(0x0000u);
        d->data = aram(0x0001u);
        break;
    case 23:
        d->history_at = (uint8_t)((d->history_at + 1) & 7);
        d->echo_address = (uint16_t)(d->esa * 0x100u + d->echo_at);
        {
            const int s = (int16_t)aram16(d->echo_address);
            d->history[0][d->history_at] = (int16_t)(s >> 1);
        }
        d->fir[0] = d->fir[1] = 0;
        break;
    case 24: {
        const int s = (int16_t)aram16((uint16_t)(d->echo_address + 2u));
        d->history[1][d->history_at] = (int16_t)(s >> 1);
        break;
    }
    case 27:
        d->out[0] = d->out[1] = 0;
        d->echo_mix[0] = d->echo_mix[1] = 0;
        break;
    case 28:
        d->ring[d->ring_w] = 0;
        d->ring_w = (uint16_t)((d->ring_w + 1) & 8191);
        d->ring[d->ring_w] = 0;
        d->ring_w = (uint16_t)((d->ring_w + 1) & 8191);
        d->mix[0] = d->mix[1] = 0;
        d->pmon = (uint8_t)(d->regs[R_PMON] & 0xFEu);
        break;
    case 29:
        d->non = d->regs[R_NON];
        d->eon = d->regs[R_EON];
        d->dir = d->regs[R_DIR];
        d->echo_off = d->regs[R_FLG];
        break;
    case 30:
        d->key_poll ^= 1;
        if (d->key_poll) d->kon_written &= (uint8_t)~d->kon;
        d->esa = d->regs[R_ESA];
        if (!d->echo_at) d->echo_size = (uint16_t)((d->regs[R_EDL] & 15) * 0x800);
        d->echo_at = (uint16_t)(d->echo_at + 4);
        if (d->echo_at >= d->echo_size) d->echo_at = 0;
        if (!(d->echo_off & 0x20)) {
            const uint16_t s = (uint16_t)d->echo_mix[0];
            echo_store(d->echo_address, (uint8_t)s);
            echo_store((uint16_t)(d->echo_address + 1u), (uint8_t)(s >> 8));
        }
        d->echo_mix[0] = 0;
        d->echo_off = d->regs[R_FLG];
        break;
    case 31:
        if (d->key_poll) {
            d->kon = d->kon_written;
            d->koff = d->regs[R_KOFF];
        }
        d->count1 = d->count1 ? d->count1 - 1 : PERIOD1 - 1;
        d->count3 = d->count3 ? d->count3 - 1 : PERIOD3 - 1;
        d->count5 = d->count5 ? d->count5 - 1 : PERIOD5 - 1;
        d->due = due1[d->count1] | due3[d->count3] | due5[d->count5];
        if (d->due >> (d->regs[R_FLG] & 31) & 1u)
            d->noise = (uint16_t)(d->noise >> 1 | ((d->noise ^ d->noise >> 1) & 1) << 14);
        if (!(d->echo_off & 0x20)) {
            const uint16_t s = (uint16_t)d->echo_mix[1];
            echo_store((uint16_t)(d->echo_address + 2u), (uint8_t)s);
            echo_store((uint16_t)(d->echo_address + 3u), (uint8_t)(s >> 8));
        }
        d->echo_mix[1] = 0;
        break;
    default: break;
    }
}

static void dsp_idle_advance(snes_dsp_t *d, uint32_t n) {
    while (n) {
        if (d->clock == 0 && n >= 32) {
            const uint16_t next = aram16(0x0002u);
            const int16_t h0 = (int16_t)((int16_t)aram16(0x0000u) >> 1);
            const int16_t h1 = (int16_t)((int16_t)aram16(0x0002u) >> 1);
            d->next_block = next;
            d->adsr1 = d->regs[R_ADSR1];
            d->pitch = d->regs[R_PITCHL];
            d->header = aram(0x0000u);
            d->data = aram(0x0001u);
            d->history_at = (uint8_t)((d->history_at + 1) & 7);
            d->echo_address = (uint16_t)(d->esa * 0x100u + d->echo_at);
            d->history[0][d->history_at] = h0;
            d->history[1][d->history_at] = h1;
            d->fir[0] = d->fir[1] = 0;
            d->out[0] = d->out[1] = 0;
            d->echo_mix[0] = d->echo_mix[1] = 0;
            d->ring_w = (uint16_t)((d->ring_w + 2) & 8191);
            d->mix[0] = d->mix[1] = 0;
            d->pmon = (uint8_t)(d->regs[R_PMON] & 0xFEu);
            d->non = d->regs[R_NON];
            d->eon = d->regs[R_EON];
            d->dir = d->regs[R_DIR];
            d->echo_off = d->regs[R_FLG];
            d->key_poll ^= 1;
            if (d->key_poll) d->kon_written &= (uint8_t)~d->kon;
            d->esa = d->regs[R_ESA];
            if (!d->echo_at) d->echo_size = (uint16_t)((d->regs[R_EDL] & 15) * 0x800);
            d->echo_at = (uint16_t)(d->echo_at + 4);
            if (d->echo_at >= d->echo_size) d->echo_at = 0;
            if (!(d->echo_off & 0x20)) {
                const uint16_t s = (uint16_t)d->echo_mix[0];
                echo_store(d->echo_address, (uint8_t)s);
                echo_store((uint16_t)(d->echo_address + 1u), (uint8_t)(s >> 8));
            }
            d->echo_mix[0] = 0;
            d->echo_off = d->regs[R_FLG];
            if (d->key_poll) {
                d->kon = d->kon_written;
                d->koff = d->regs[R_KOFF];
            }
            d->count1 = d->count1 ? d->count1 - 1 : PERIOD1 - 1;
            d->count3 = d->count3 ? d->count3 - 1 : PERIOD3 - 1;
            d->count5 = d->count5 ? d->count5 - 1 : PERIOD5 - 1;
            d->due = due1[d->count1] | due3[d->count3] | due5[d->count5];
            if (d->due >> (d->regs[R_FLG] & 31) & 1u)
                d->noise = (uint16_t)(d->noise >> 1 | ((d->noise ^ d->noise >> 1) & 1) << 14);
            if (!(d->echo_off & 0x20)) {
                const uint16_t s = (uint16_t)d->echo_mix[1];
                echo_store((uint16_t)(d->echo_address + 2u), (uint8_t)s);
                echo_store((uint16_t)(d->echo_address + 3u), (uint8_t)(s >> 8));
            }
            d->echo_mix[1] = 0;
            d->clock = 0;
            n -= 32;
        } else {
            dsp_idle_tick(d);
            n--;
        }
    }
}

/* ---- the block model (étape 4, SNES_DSP_BLOCK: the portage builds) ----
 * The owed samples render in one pass at the next boundary instead of
 * grinding clock by clock inside the S-SMP's loops: the 32 chart phases of
 * a sample run straight-line in one frame — the same operations in the
 * same order, the phase number is a literal so the chart lookups and the
 * slot tests fold away.  A $F2/$F3 access or the frame edge flushes the
 * debt first: a register write is dated to the sample, and ENVX, OUTX and
 * ENDX answer what the driver expects.  The fidèle machine never defines
 * SNES_DSP_BLOCK.  The echo writes land at the flush, so an S-SMP access
 * inside the echo window flushes first too (snes_dsp_echo_hit, wired in
 * the S-SMP's A-RAM paths). */

int snes_dsp_echo_hit(uint16_t at) {
    const snes_dsp_t *d = &machine.dsp;
    const uint16_t base = (uint16_t)(d->esa * 0x100u);
    return (uint16_t)(at - base) < d->echo_size;
}

#ifdef SNES_DSP_BLOCK

/* one sample on the block grid: 32 phases from the reset's alignment
 * (d->clock == 1; an idle episode that moved it runs the generic path) */
static void dsp_sample_fold(snes_dsp_t *d) {
    dsp_tick(d, 1);  dsp_tick(d, 2);  dsp_tick(d, 3);  dsp_tick(d, 4);
    dsp_tick(d, 5);  dsp_tick(d, 6);  dsp_tick(d, 7);  dsp_tick(d, 8);
    dsp_tick(d, 9);  dsp_tick(d, 10); dsp_tick(d, 11); dsp_tick(d, 12);
    dsp_tick(d, 13); dsp_tick(d, 14); dsp_tick(d, 15); dsp_tick(d, 16);
    dsp_tick(d, 17); dsp_tick(d, 18); dsp_tick(d, 19); dsp_tick(d, 20);
    dsp_tick(d, 21); dsp_tick(d, 22); dsp_tick(d, 23); dsp_tick(d, 24);
    dsp_tick(d, 25); dsp_tick(d, 26); dsp_tick(d, 27); dsp_tick(d, 28);
    dsp_tick(d, 29); dsp_tick(d, 30); dsp_tick(d, 31); dsp_tick(d, 0);
}

static void dsp_block_flush(void) {
    snes_dsp_t *d = &machine.dsp;
    const uint32_t owed = machine.dsp_block_owed;
    if (!owed) return;
    const uint32_t n = owed >> 5;
    machine.dsp_block_owed = owed & 31u;   /* the partial sample's clocks stay owed */
    if (!n) return;
    const unsigned t = d->clock & 31u;
    if (t == 1) {                 /* the reset alignment: whole folds */
        for (uint32_t s = 0; s < n; s++) dsp_sample_fold(d);
        return;
    }
    /* an idle episode moved the alignment: the first sample runs
     * generically to the grid edge, the tail returns there */
    for (unsigned k = t; ; k = (k + 1) & 31u) {
        dsp_tick(d, k);
        if (k == 0) break;
    }
    for (uint32_t s = 1; s < n; s++) dsp_sample_fold(d);
    for (unsigned k = 1; k < t; k++) dsp_tick(d, k);
}
#endif

void snes_dsp_flush_idle(void) {
    snes_dsp_t *d = &machine.dsp;
#ifdef SNES_DSP_BLOCK
    dsp_block_flush();
#endif
    if (!machine.dsp_idle_pending) return;
    const uint32_t n = machine.dsp_idle_pending;
    machine.dsp_idle_pending = 0;
    if (machine.dsp_idle && d->regs[R_FLG] == 0xE0)
        dsp_idle_advance(d, n);
    else {
        for (uint32_t i = 0; i < n; i++) snes_dsp_clock();
    }
}

void snes_dsp_clock(void) {
    snes_dsp_t *d = &machine.dsp;
#ifdef SNES_DSP_BLOCK
    if (__builtin_expect(machine.dsp_idle, 0) && d->regs[R_FLG] == 0xE0) {
        machine.dsp_idle_pending++;   /* the idle chart catches up at the flush */
        return;
    }
    machine.dsp_idle = 0;
    machine.dsp_block_owed++;
    return;
#endif
    if (__builtin_expect(machine.dsp_idle, 0)) {
        if (d->regs[R_FLG] == 0xE0) {
            if (machine.dsp_idle_pending) {
                const uint32_t n = machine.dsp_idle_pending;
                machine.dsp_idle_pending = 0;
                dsp_idle_advance(d, n);
            }
            dsp_idle_tick(d);
            return;
        }
        if (machine.dsp_idle_pending) snes_dsp_flush_idle();
        machine.dsp_idle = 0;
    }
#define TICK(t) case (t): dsp_tick(d, (t)); break
#define TICK8(t) TICK(t); TICK(t + 1); TICK(t + 2); TICK(t + 3); TICK(t + 4); TICK(t + 5); TICK(t + 6); TICK(t + 7)
    switch (d->clock & 31u) {
    TICK8(0); TICK8(8); TICK8(16); TICK8(24);
    }
#undef TICK8
#undef TICK
}

void snes_dsp_sample(void) {
#ifdef SNES_DSP_BLOCK
    if (machine.dsp_idle && machine.dsp.regs[R_FLG] == 0xE0) {
        machine.dsp_idle_pending += 32;
        return;
    }
    machine.dsp_idle = 0;
    machine.dsp_block_owed += 32;
    return;
#endif
    for (unsigned i = 0; i < 32; i++) snes_dsp_clock();
}

/* ---- the S-SMP's side ($F2/$F3) ---- */

uint8_t snes_dsp_read(uint8_t at) {
#ifdef SNES_DSP_BLOCK
    dsp_block_flush();   /* ENVX, OUTX and ENDX answer at the boundary */
#endif
    return machine.dsp.regs[at & 0x7F];
}

void snes_dsp_write(uint8_t at, uint8_t v) {
    snes_dsp_t *d = &machine.dsp;
    if (at & 0x80) return; /* the upper half only mirrors reads */
#ifdef SNES_DSP_BLOCK
    dsp_block_flush();   /* the write lands on the sample boundary */
#endif
    if (machine.dsp_idle_pending) snes_dsp_flush_idle();
    machine.dsp_idle = 0;
    d->regs[at] = v;
    SNES_SINK(dsp_write, at, v);
    if (at == R_KON) d->kon_written = v;
    else if (at == R_ENDX) d->regs[R_ENDX] = d->endx = 0; /* any write clears it */
    else if ((at & 15) == R_ENVX) d->envx = v; /* a value on its way out is lost */
    else if ((at & 15) == R_OUTX) d->outx = v;
}

/* the reset line: everything stops, but the register file keeps its bytes */
void snes_dsp_soft_reset(void) {
    snes_dsp_t *d = &machine.dsp;
    d->regs[R_FLG] = 0xE0;
    d->noise = 0x4000;
    d->key_poll = 1;
    d->echo_at = 0;
    d->history_at = 0;
    d->clock = 1;
}

void snes_dsp_reset(void) {
    build_rate_tables();
    memset(&machine.dsp, 0, sizeof machine.dsp);
    machine.dsp.count3 = 1040; /* the families' phases against each other */
    machine.dsp.count5 = 536;
    for (unsigned n = 0; n < 8; n++) machine.dsp.voice[n].offset = 1;
    snes_dsp_soft_reset();
    machine.dsp_idle = 1;
    machine.dsp_idle_pending = 0;
}
