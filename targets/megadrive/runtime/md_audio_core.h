#ifndef M0BOY_MD_AUDIO_CORE_H
#define M0BOY_MD_AUDIO_CORE_H
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "md_ym2612.h"
#include "psg76489.h"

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
 * clock may be borrowed from tone 2.  The state and the register write are
 * the shared PSG library's (psg76489.h); this machine ticks it at fM/16 and
 * reads a span's edges at once (psg76489_span). */
typedef Psg76489 MdPsg;

/* lround(1800 * 10^(-i/10)), attenuation 15 off; fixed constants. */
static const uint16_t md_psg_amp[16] = {
    1800, 1430, 1136, 902, 717, 569, 452, 359, 285, 227, 180, 143, 114, 90, 72, 0,
};

static inline void md_psg_reset(MdPsg *p) { psg76489_reset(p, PSG_SEGA_MD); }
static inline void md_psg_write(MdPsg *p, uint8_t value) { psg76489_write(p, value, PSG_SEGA_MD); }

/* The pipe: FM sample clock, resampler positions, DC filters, the output
 * ring and its hash.  These are the machine's own audio state (MdFull
 * embeds the struct where the fields used to be).  The true port posts its
 * PSG writes dated at their FM sample (the YM's go through the chip's
 * queue); the block applies them at their span. */
enum { MD_PIPE_PEND = 1024 };   /* the true port's PSG writes of one frame */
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
    uint16_t psg_n;
    uint64_t psg_date[MD_PIPE_PEND];
    uint8_t psg_value[MD_PIPE_PEND];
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
 * 64 * 9261.  The reference of md_audio_pipe_span, whose Bresenham gives
 * the same steps without a division in the frame loop. */
static inline int md_audio_between(int last, int now, uint32_t f) {
    const uint32_t part = f * 0x962fc963u; /* f / 75 */
    const int delta = now - last;
    const uint32_t size = delta < 0 ? 0u - (uint32_t)delta : (uint32_t)delta;
    const int step = (int)((uint32_t)((uint64_t)size * part >> 6) / 9261u);
    return last + (delta < 0 ? -step : step);
}

/* floor(t / 9261) for t below 2^30, by the round-up magic: 9261 times it is
 * 8377 over 2^43, and 8377 * (2^30 - 1) stays below 2^43, so the quotient is
 * exact there (the library test checks the bound). */
static inline uint32_t md_rs_div9261(uint64_t t) {
    return (uint32_t)((t * 949799485ull) >> 43);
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

/* The PSG ticks of one FM sample's span, the pipe's rest advanced. */
static inline unsigned md_audio_psg_ticks(MdAudioPipe *p) {
    unsigned ticks = 0;
    for (p->psg_rest += MD_FM_SPAN; p->psg_rest >= MD_PSG_SPAN; p->psg_rest -= MD_PSG_SPAN, ++ticks) {}
    return ticks;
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

/* One FM span's frames through the pipe, without a division in the frame
 * loop: the interpolation step is trunc(size*q/592704) with q = f/75 (the
 * span in f units is 592704 = 64 * 9261, q by the inverse of 75).  q
 * advances by `q_step` per output frame, so the quotient and the remainder
 * of the advance come from one magic division per span and the frames
 * carry a Bresenham remainder — the same steps md_audio_between gives,
 * to the byte.  `q_base`/`q_rem` are q_step split against the span. */
static inline unsigned md_audio_pipe_span(MdAudioPipe *p, int now0, int now1, uint32_t master_hz,
                                          uint32_t q_base, uint32_t q_rem) {
    const uint64_t start = p->time * MD_AUDIO_RATE;
    int delta[2] = { now0 - p->last[0], now1 - p->last[1] };
    uint32_t size[2], step[2], rem[2], bquot[2], brem[2];
    int sign[2];
    {   /* the first frame's q: f / 75, then its step and Bresenham state */
        const uint32_t q = (uint32_t)(p->next - start) * 0x962fc963u;
        for (unsigned c = 0; c < 2; ++c) {
            const int d = delta[c];
            sign[c] = d < 0 ? -1 : 1;
            size[c] = d < 0 ? 0u - (uint32_t)d : (uint32_t)d;
            const uint64_t t = (uint64_t)size[c] * q;
            step[c] = md_rs_div9261(t >> 6);
            rem[c] = (uint32_t)(t - (uint64_t)step[c] * 592704u);
            /* the advance: size * (q_base * 592704 + q_rem) */
            const uint64_t adv = (uint64_t)size[c] * q_rem;
            const uint32_t advq = md_rs_div9261(adv >> 6);
            bquot[c] = size[c] * q_base + advq;
            brem[c] = (uint32_t)(adv - (uint64_t)advq * 592704u);
        }
    }
    unsigned emitted = 0;
    for (; p->next <= start + (uint64_t)MD_FM_SPAN * MD_AUDIO_RATE; p->next += master_hz) {
        md_audio_emit(p, p->last[0] + sign[0] * (int)step[0], p->last[1] + sign[1] * (int)step[1]);
        ++emitted;
        for (unsigned c = 0; c < 2; ++c) {
            step[c] += bquot[c];
            rem[c] += brem[c];
            if (rem[c] >= 592704u) { rem[c] -= 592704u; ++step[c]; }
        }
    }
    p->last[0] = now0;
    p->last[1] = now1;
    p->time += MD_FM_SPAN;
    return emitted;
}

/* The true port's PSG write, dated at the FM sample it precedes: queued,
 * applied by the block at its span.  A full queue applies its oldest write
 * at once — a load past 256 PSG writes between two renders shifts them a
 * few samples, and none comes near it. */
static inline void md_audio_psg_post(MdAudioPipe *p, MdPsg *psg, uint64_t date, uint8_t value) {
    if (p->psg_n == MD_PIPE_PEND) {
        md_psg_write(psg, p->psg_value[0]);
        memmove(p->psg_date, p->psg_date + 1, (MD_PIPE_PEND - 1u) * sizeof *p->psg_date);
        memmove(p->psg_value, p->psg_value + 1, MD_PIPE_PEND - 1u);
        --p->psg_n;
    }
    p->psg_date[p->psg_n] = date;
    p->psg_value[p->psg_n] = value;
    ++p->psg_n;
}

/* The block's FM samples, each with its PSG ticks, mixed 3/4 FM + PSG,
 * resampled and DC-removed: the whole sound of n spans in one call.  A
 * null `psg` drops the PSG part entirely (the MD_PERF ablation keeps its
 * rest frozen).  Returns the 44.1 kHz frames emitted. */
static inline unsigned md_audio_pipe_block(MdAudioPipe *p, MdPsg *psg, unsigned n, const int *fm,
                                           uint32_t master_hz, unsigned *psg_ticks) {
    const uint32_t q_step = master_hz * 0x962fc963u;   /* master / 75 */
    const uint32_t q_base = q_step / 592704u, q_rem = q_step % 592704u;
    unsigned emitted = 0;
    for (unsigned i = 0; i < n; ++i) {
        int tone = 0;
        if (psg) {
            while (p->psg_n && p->psg_date[0] <= p->time / MD_FM_SPAN) {
                md_psg_write(psg, p->psg_value[0]);
                memmove(p->psg_date, p->psg_date + 1, --p->psg_n * sizeof *p->psg_date);
                memmove(p->psg_value, p->psg_value + 1, p->psg_n);
            }
            const unsigned ticks = md_audio_psg_ticks(p);
            tone = ticks ? psg76489_span(psg, ticks, PSG_SEGA_MD, md_psg_amp) / (int)ticks : 0;
            if (psg_ticks) *psg_ticks += ticks;
        }
        emitted += md_audio_pipe_span(p, fm[2 * i] * 3 / 4 + tone, fm[2 * i + 1] * 3 / 4 + tone,
                                      master_hz, q_base, q_rem);
    }
    return emitted;
}

/* One FM sample's span: the block of one. */
static inline void md_audio_pipe_sample_fm(MdAudioPipe *p, int fm0, int fm1, MdPsg *psg, uint32_t master_hz) {
    const int fm[2] = { fm0, fm1 };
    md_audio_pipe_block(p, psg, 1, fm, master_hz, NULL);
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
