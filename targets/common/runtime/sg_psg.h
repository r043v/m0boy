/* SN76489 sample generation, shared by the SG-1000's SN76489AN and the PSG
 * integrated in the Sega VDP (Game Gear, Master System).
 *
 * This is an implementation header, included by sg_audio.c and gg_psg.c,
 * which include their console header and set SG_SYSTEM_GG first, as sg_gen.h
 * does for the generated code.  The chip's state, register write and the
 * variants (TI against Sega: the noise LFSR, a tone divider of 0 or 1, the
 * noise divider floor) are the shared PSG library's (psg76489.h).  What
 * remains here is this scheme's block rendering — samples produced up to
 * machine.cyc before every PSG write and at frame end, so short notes and
 * volume changes keep their position inside a frame. */
#ifndef SG_PSG_H
#define SG_PSG_H
#if SG_SYSTEM_GG
#include "gg.h"
typedef gg_t sg_psg_t;
#define SG_PSG(name) gg_##name
#define SG_PSG_VARIANT PSG_SEGA_GG
#else
#include "sg1000.h"
typedef sg1000_t sg_psg_t;
#define SG_PSG(name) sg1000_##name
#define SG_PSG_VARIANT PSG_TI
#endif

#include "m0_divide.h"

/* the Z80's clock: 3.546893 MHz on a 50 Hz machine */
#define SG_CLOCK (machine.pal50 ? 3546893u : 3579545u)
static const uint8_t level[16] = { 30, 24, 19, 15, 12, 10, 8, 6, 5, 4, 3, 2, 2, 1, 1, 0 };

void SG_PSG(audio_rate)(unsigned rate) {
    sg_psg_t *m = &machine;
    /* 1000-48000 Hz (0: off): at most 223 PSG ticks per sample (uint8_t) */
    m->audio_rate = !rate ? 0 : rate > 48000 ? 48000 : rate < 1000 ? 1000 : rate;
    /* PSG clock divider 16: whole ticks per sample plus a remainder */
    m->audio_div = m->audio_rate * 16;
    m->audio_tick_int = m->audio_div ? SG_CLOCK / m->audio_div : 0;
    m->audio_tick_frac = m->audio_div ? SG_CLOCK % m->audio_div : 0;
    m->audio_phase = m->audio_tick_phase = 0;
    m->audio_cyc = m->cyc;
    m->audio_head = m->audio_tail = 0;
}

/* Samples are produced in blocks, one channel at a time over the block (few
 * live values: the M0+ keeps them in registers), then mixed.  The PSG ticks
 * (clock / 16) of each sample come from one Bresenham pass per block, shared
 * by the four channels; a silent channel only advances its counter (one
 * division, in steps of the quotient's bits without a divider).  The result equals producing the channels sample by sample. */
#define SG_AUDIO_BLOCK 128

/* A channel's volume in the mono mix.  The Game Gear routes each channel left
 * and/or right (port 6, bits 4-7 and 0-3); one side only is half the mix.  A
 * Master System leaves the register at FF. */
static inline int channel_amp(const sg_psg_t *s, unsigned ch) {
#if SG_SYSTEM_GG
    const unsigned sides = ((s->io[6] >> ch) & 1) + ((s->io[6] >> (ch + 4)) & 1);
    return sides == 2 ? level[s->psg.volume[ch]] : sides ? level[s->psg.volume[ch]] >> 1 : 0;
#else
    return level[s->psg.volume[ch]];
#endif
}

/* first: store into mix instead of adding (the first channel of a block) */
static void tone_block(sg_psg_t *s, unsigned ch, int16_t *mix, const uint8_t *ticks, unsigned n, uint32_t total, int first) {
    const unsigned period = psg76489_tone_period(&s->psg, ch, SG_PSG_VARIANT);
    const int amp = channel_amp(s, ch);
    int32_t count = s->psg.counter[ch];
    unsigned out = s->psg.high[ch];
    if (!period) { /* the Game Gear holds a divider of 0 or 1 high */
        out = 1;
        for (unsigned i = 0; i < n; i++) mix[i] = (int16_t)(first ? 128 + amp : mix[i] + amp);
    } else if (!amp) {
        out ^= psg76489_skip(&s->psg.counter[ch], period, total) & 1;
        s->psg.high[ch] = (uint8_t)out;
        if (first) for (unsigned i = 0; i < n; i += 2) *(uint32_t *)(mix + i) = 0x00800080u; /* n even or mix padded */
        return;
    } else {
        int v = out ? amp : -amp;
        for (unsigned i = 0; i < n; i++) {
            count -= ticks[i];
            if (count <= 0) {
                do { count += (int32_t)period; out ^= 1; } while (count <= 0);
                v = out ? amp : -amp;
            }
            mix[i] = (int16_t)(first ? 128 + v : mix[i] + v);
        }
    }
    s->psg.counter[ch] = (uint16_t)count;
    s->psg.high[ch] = (uint8_t)out;
}

static void noise_block(sg_psg_t *s, int16_t *mix, const uint8_t *ticks, unsigned n, uint32_t total) {
    const unsigned period = psg76489_noise_period(&s->psg, SG_PSG_VARIANT);
    const int amp = channel_amp(s, 3);
    const unsigned white = s->psg.noise & 4;
    int32_t count = s->psg.counter[3];
    uint32_t lfsr = s->psg.lfsr;
    if (!amp) {
        for (uint32_t k = psg76489_skip(&s->psg.counter[3], period, total); k; k--)
            lfsr = psg76489_lfsr_step(lfsr, white, SG_PSG_VARIANT);
        s->psg.lfsr = lfsr;
        s->psg.high[3] = (uint8_t)(lfsr & 1);
        return;   /* the skip stored the counter; the tick path's store would
                     bring the block's entry value back */
    } else {
        int v = (lfsr & 1) ? amp : -amp;
        for (unsigned i = 0; i < n; i++) {
            count -= ticks[i];
            if (count <= 0) {
                do { count += (int32_t)period; lfsr = psg76489_lfsr_step(lfsr, white, SG_PSG_VARIANT); } while (count <= 0);
                v = (lfsr & 1) ? amp : -amp;
            }
            mix[i] = (int16_t)(mix[i] + v);
        }
    }
    s->psg.counter[3] = (uint16_t)count;
    s->psg.lfsr = lfsr;
    s->psg.high[3] = (uint8_t)(lfsr & 1);
}

static void produce(sg_psg_t *s, unsigned n) {
    int16_t mix[SG_AUDIO_BLOCK] __attribute__((aligned(4)));
    uint8_t ticks[SG_AUDIO_BLOCK];
    const uint32_t tint = s->audio_tick_int, tfrac = s->audio_tick_frac, div = s->audio_div;
    while (n) {
        unsigned k = n > SG_AUDIO_BLOCK ? SG_AUDIO_BLOCK : n;
        n -= k;
        uint32_t phase = s->audio_tick_phase, total = 0;
        for (unsigned i = 0; i < k; i++) {
            uint32_t t = tint;
            phase += tfrac;
            if (phase >= div) { phase -= div; t++; }
            ticks[i] = (uint8_t)t;
            total += t;
        }
        s->audio_tick_phase = phase;
        for (unsigned ch = 0; ch < 3; ch++) tone_block(s, ch, mix, ticks, k, total, ch == 0);
        noise_block(s, mix, ticks, k, total);
        unsigned head = s->audio_head, tail = s->audio_tail;
        for (unsigned i = 0; i < k; i++) {
            unsigned next = (head + 1) & 511;
            if (next == tail) break;
            s->audio_buffer[head] = (uint8_t)mix[i];
            head = next;
        }
        s->audio_head = (uint16_t)head;
    }
}

void SG_PSG(audio_catchup)(void) {
    sg_psg_t *s = &machine;
    if (!s->audio_rate) return;
    uint32_t elapsed = s->cyc - s->audio_cyc;
    s->audio_cyc = s->cyc;
    unsigned n = 0;
    while (elapsed) { /* chunks keep phase + elapsed * rate below 2^32 */
        uint32_t chunk = elapsed > 65536 ? 65536 : elapsed;
        elapsed -= chunk;
        const uint32_t phase = s->audio_phase + chunk * s->audio_rate;
#if M0_DIVIDE32
        n += phase / SG_CLOCK;
        s->audio_phase = phase % SG_CLOCK;
#else
        uint32_t rest = phase; /* one turn per sample the block then produces */
        while (rest >= SG_CLOCK) { rest -= SG_CLOCK; n++; }
        s->audio_phase = rest;
#endif
    }
    if (n) produce(s, n);
}

void SG_PSG(audio_render)(uint8_t *buffer, unsigned n) {
    sg_psg_t *s = &machine;
    while (n--) {
        if (s->audio_tail == s->audio_head) *buffer++ = 128;
        else { *buffer++ = s->audio_buffer[s->audio_tail]; s->audio_tail = (uint16_t)((s->audio_tail + 1) & 511); }
    }
}

#if SG_SYSTEM_GG
/* PSG port: latch/data bytes */
void gg_psg_write(uint8_t value) {
    gg_t *m = &machine;
    gg_audio_catchup();
    psg76489_write(&m->psg, value, PSG_SEGA_GG);
}
#endif

#undef SG_PSG
#undef SG_CLOCK
#endif
