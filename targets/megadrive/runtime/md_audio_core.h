#ifndef M0BOY_MD_AUDIO_CORE_H
#define M0BOY_MD_AUDIO_CORE_H
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "md_ym2612.h"

/* The sound parts no processor owns: the SN76489 (Sega variant) and the
 * pipe that turns the YM2612 samples (one per MD_FM_SPAN master clocks)
 * into 44.1 kHz stereo frames, DC removed.  md_full_audio.c (the machine)
 * and the journal replayer (md_audio_replay.h) drive the same functions,
 * so replaying a --ym-log journal gives the machine's samples byte for
 * byte. */
enum {
    MD_FM_SPAN = 144 * 7,    /* master clocks per YM2612 sample (fM/144) */
    MD_PSG_SPAN = 16 * 15,   /* master clocks per PSG tick (fM/16, both at /7 or /15) */
    MD_AUDIO_RATE = 44100,
    MASTER_NTSC = 53693175, MASTER_PAL = 53203425, /* 53.203424 MHz; a multiple of 75, see md_audio_between */
};

_Static_assert(MASTER_NTSC % 75 == 0 && MASTER_PAL % 75 == 0 &&
    MD_FM_SPAN * MD_AUDIO_RATE == 75 * 64 * 9261, "audio span");

/* SN76489 (Sega variant): three tone channels, a noise channel whose shift
 * clock may be borrowed from tone 2. */
typedef struct {
    uint16_t tone[3], counter[4], lfsr;
    uint8_t volume[4], noise, latch, high[4];
} MdPsg;

static inline void md_psg_reset(MdPsg *p) {
    *p = (MdPsg){0};
    p->lfsr = 0x8000u;
    for (unsigned i = 0; i < 4; ++i) p->volume[i] = 15;
}

static inline void md_psg_write(MdPsg *p, uint8_t value) {
    if (value & 0x80u) p->latch = (value >> 4) & 7u;
    const unsigned r = p->latch, ch = r >> 1;
    if (r & 1u) p->volume[ch] = value & 15u;
    else if (ch == 3u) { p->noise = value & 7u; p->lfsr = 0x8000u; }
    else if (value & 0x80u) p->tone[ch] = (uint16_t)((p->tone[ch] & 0x3f0u) | (value & 15u));
    else p->tone[ch] = (uint16_t)((p->tone[ch] & 15u) | ((value & 63u) << 4));
}

static inline void md_psg_tick(MdPsg *p) {
    for (unsigned ch = 0; ch < 3; ++ch) {
        if (p->tone[ch] <= 1u) { p->high[ch] = 1; continue; }   /* sample playback level */
        if (p->counter[ch] <= 1u) { p->counter[ch] = p->tone[ch]; p->high[ch] ^= 1u; }
        else --p->counter[ch];
    }
    if (p->counter[3] <= 1u) {
        const unsigned rate = p->noise & 3u;
        p->counter[3] = rate == 3u ? (p->tone[2] ? p->tone[2] : 1u) : 0x10u << rate;
        p->high[3] ^= 1u;
        if (p->high[3]) {
            const unsigned bit = (p->noise & 4u) ? ((p->lfsr ^ (p->lfsr >> 3)) & 1u) : (p->lfsr & 1u);
            p->lfsr = (uint16_t)((p->lfsr >> 1) | (bit << 15));
        }
    } else --p->counter[3];
}

static inline int md_psg_output(const MdPsg *p) {
    /* lround(1800 * 10^(-i/10)), attenuation 15 off; fixed constants. */
    static const int amp[16] = {
        1800, 1430, 1136, 902, 717, 569, 452, 359, 285, 227, 180, 143, 114, 90, 72, 0,
    };
    int mix = 0;
    for (unsigned ch = 0; ch < 3; ++ch) mix += p->high[ch] ? amp[p->volume[ch]] : -amp[p->volume[ch]];
    return mix + ((p->lfsr & 1u) ? amp[p->volume[3]] : -amp[p->volume[3]]);
}

/* The pipe: FM sample clock, resampler positions, DC filters, the output
 * ring and its hash.  These are the machine's own audio state (MdFull
 * embeds the struct where the fields used to be). */
typedef struct {
    /* master clocks consumed: one YM2612 sample ends every MD_FM_SPAN */
    uint64_t time;
    /* master-clock position (x MD_AUDIO_RATE) of the next 44.1 kHz output
     * frame; runs between FM samples so no emitter keeps a division */
    uint64_t next;
    uint32_t psg_rest;
    int32_t last[2], dc[2];
    /* one video frame of 44.1 kHz stereo: 735-736 frames at 60 Hz, 887 at 50 Hz */
    int16_t out[2 * 1024];
    uint32_t frames, hash;
} MdAudioPipe;

static inline uint32_t md_audio_hz(int pal) { return pal ? MASTER_PAL : MASTER_NTSC; }

static inline void md_audio_pipe_reset(MdAudioPipe *p, int pal) {
    *p = (MdAudioPipe){0};
    p->next = md_audio_hz(pal);   /* the first output frame k=1 */
    p->hash = 2166136261u;
}

/* last + (now - last) * f / (MD_FM_SPAN * MD_AUDIO_RATE), truncated toward
 * zero, in 32-bit divisions.  f and the span are multiples of 75: f / 75 is
 * an exact product by the inverse of 75, and the rest of the span is
 * 64 * 9261. */
static inline int md_audio_between(int last, int now, uint32_t f) {
    const uint32_t part = f * 0x962fc963u; /* f / 75 */
    const int delta = now - last;
    const uint32_t size = delta < 0 ? 0u - (uint32_t)delta : (uint32_t)delta;
    const int step = (int)((uint32_t)((uint64_t)size * part >> 6) / 9261u);
    return last + (delta < 0 ? -step : step);
}

static inline void md_audio_emit(MdAudioPipe *p, int left, int right) {
    const int in[2] = {left, right};
    int16_t s[2];
    for (unsigned c = 0; c < 2; ++c) {
        /* Remove DC (about 3 Hz), like the console's output capacitors. */
        p->dc[c] += ((in[c] * 256) - p->dc[c]) / 2048;
        const int32_t y = in[c] - p->dc[c] / 256;
        s[c] = (int16_t)(y > 32767 ? 32767 : y < -32768 ? -32768 : y);
        p->hash = (p->hash ^ (uint8_t)s[c]) * 16777619u;
        p->hash = (p->hash ^ (uint8_t)((uint16_t)s[c] >> 8)) * 16777619u;
    }
    if (p->frames < sizeof p->out / sizeof p->out[0] / 2u) {
        p->out[p->frames * 2u] = s[0];
        p->out[p->frames * 2u + 1u] = s[1];
        ++p->frames;
    }
}

/* One FM sample's PSG part: the ticks of that span, their output averaged. */
static inline int md_audio_psg_span(MdAudioPipe *p, MdPsg *psg) {
    int mix = 0;
    unsigned ticks = 0;
    for (p->psg_rest += MD_FM_SPAN; p->psg_rest >= MD_PSG_SPAN; p->psg_rest -= MD_PSG_SPAN, ++ticks) {
        md_psg_tick(psg);
        mix += md_psg_output(psg);
    }
    return ticks ? mix / (int)ticks : 0;
}

/* The FM sample's 44.1 kHz frames, interpolated between the last sample's
 * output and `now`; then `now` becomes the next sample's left end.  Returns
 * the number of frames emitted. */
static inline unsigned md_audio_pipe_emit(MdAudioPipe *p, int now0, int now1, uint32_t master_hz) {
    const uint64_t start = p->time * MD_AUDIO_RATE;
    unsigned emitted = 0;
    for (; p->next <= start + (uint64_t)MD_FM_SPAN * MD_AUDIO_RATE; p->next += master_hz) {
        const uint32_t f = (uint32_t)(p->next - start);
        md_audio_emit(p, md_audio_between(p->last[0], now0, f), md_audio_between(p->last[1], now1, f));
        ++emitted;
    }
    p->last[0] = now0;
    p->last[1] = now1;
    p->time += MD_FM_SPAN;
    return emitted;
}

/* One YM2612 sample (fM/144) with its PSG ticks, mixed 3/4 FM + PSG and
 * resampled: the whole sound of MD_FM_SPAN master clocks.  The chip variant
 * takes the FM sample already rendered (md_chip_render). */
static inline void md_audio_pipe_sample_fm(MdAudioPipe *p, int fm0, int fm1, MdPsg *psg, uint32_t master_hz) {
    const int tone = md_audio_psg_span(p, psg);
    md_audio_pipe_emit(p, fm0 * 3 / 4 + tone, fm1 * 3 / 4 + tone, master_hz);
}

static inline void md_audio_pipe_sample(MdAudioPipe *p, MdYm2612 *ym, MdPsg *psg, uint32_t master_hz) {
    int fm[2];
    md_ym_sample(ym, &fm[0], &fm[1]);
    md_audio_pipe_sample_fm(p, fm[0], fm[1], psg, master_hz);
}

/* Moves up to max stereo frames (44.1 kHz, L then R) out of the ring. */
static inline unsigned md_audio_pipe_read(MdAudioPipe *p, int16_t *samples, unsigned max) {
    const unsigned n = p->frames < max ? p->frames : max;
    memcpy(samples, p->out, n * 2u * sizeof *samples);
    memmove(p->out, p->out + n * 2u, (p->frames - n) * 2u * sizeof *samples);
    p->frames -= n;
    return n;
}

/* The audio journal's line writers (--ym-log): the harness emits through
 * these, the replayer (md_audio_replay.h) reads them — one text form, one
 * reader.  The dates are FM samples: a write dated k precedes sample k. */
static inline void md_audio_journal_header(FILE *f, int pal) {
    fprintf(f, "# md audio log pal=%d\n", pal);
}
static inline void md_audio_journal_ym(FILE *f, uint64_t sample, unsigned bank, uint8_t reg, uint8_t value) {
    fprintf(f, "%llu %u %02x %02x\n", (unsigned long long)sample, bank, reg, value);
}
static inline void md_audio_journal_psg(FILE *f, uint64_t sample, uint8_t value) {
    fprintf(f, "%llu p %02x\n", (unsigned long long)sample, value);
}
static inline void md_audio_journal_reset(FILE *f, uint64_t sample) {
    fprintf(f, "%llu r\n", (unsigned long long)sample);
}
static inline void md_audio_journal_trailer(FILE *f, uint64_t samples) {
    fprintf(f, "samples %llu\n", (unsigned long long)samples);
}

#endif
