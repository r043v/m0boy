#ifndef M0BOY_MD_AUDIO_THREAD_H
#define M0BOY_MD_AUDIO_THREAD_H
#include <stdint.h>
#include <string.h>
#include "md_chip.h"
#include "md_audio_core.h"

/* The AKA's second core.  The machine (emulation core) only posts the dated
 * sound events — the true port's accumulation, `md_audio_thread_status_post`
 * on its own chip — and publishes its clock together with its read position;
 * the audio task owns a private chip, PSG and pipe, walks its timer stream
 * to that read position (the reads the single core had done), renders to the
 * published clock (the body of the single-core audio_run, same functions)
 * and ships the pipe's stereo frames to the machine, which decimates them
 * per its own call, exactly as the single-core console path did.
 *
 * The order keeps both sides the single core's own stream: its chip walks
 * reads and renders in execution order, and every render opens with a flush
 * at the synthesis position (an unseen write's register effects land there,
 * reload edges included) before the timer stream pulls to the block.  The
 * consumer replays exactly that pair — the walk to the read watermark, then
 * the render whose first flush sees the same writes — and the machine walks
 * its own status chip through the same flush and pull at each render target
 * (md_full_sound_frame, the reset line).  One producer, one consumer, and
 * the ESP32's internal SRAM is one address space: the ring indices and the
 * published scalars move in acquire/release, the entries and the frames
 * have a single writer each.  test_md_audio_thread replays random journals
 * through both paths — status reads included — and compares every status
 * byte, the timer streams, the pipe and the console's mono bytes.
 *
 * The machine side talks to its own instance through the hooks at the
 * bottom (the frontend implements them, the host test its own); the audio
 * task calls md_audio_thread_run in a loop of its own. */

#ifndef MD_AUDIO_RING
#define MD_AUDIO_RING 2048u   /* events in flight; a frame posts about a thousand */
#endif
#ifndef MD_STEREO_RING
#define MD_STEREO_RING 4096u  /* 44.1 kHz stereo frames in flight, about five frames */
#endif
_Static_assert((MD_AUDIO_RING & (MD_AUDIO_RING - 1u)) == 0u, "event ring is a power of two");
_Static_assert((MD_STEREO_RING & (MD_STEREO_RING - 1u)) == 0u, "stereo ring is a power of two");

enum {
    MD_AUDIO_EV_YM = 0,      /* a data write for the chip's queue */
    MD_AUDIO_EV_PSG = 1,     /* a PSG register write for the pipe's queue */
    MD_AUDIO_EV_RESET = 2,   /* the Z80 reset line: render, then the YM reset */
};

typedef struct {
    uint8_t kind, bank, reg, value;
    uint64_t date;             /* the FM sample the event precedes */
} MdAudioEvent;

typedef struct {
    /* producer (the machine): the events, then the clock they may reach and
     * the reads it had done when it published (its own chip's stream
     * position — the consumer walks there before rendering, so its flush
     * sees the writes the single core's flush saw) */
    uint32_t head;
    uint64_t commit;
    uint64_t read_wm;
    MdAudioEvent ev[MD_AUDIO_RING];
    /* consumer (the audio task): its own chip, PSG and pipe */
    uint32_t tail;
    MdChip chip;
    MdPsg psg;
    MdAudioPipe pipe;
    /* the stereo ring, produced by the task, drained by the machine — the
     * decimation to the console's bytes stays on the machine side, where
     * the call pattern (the partial groups and the held byte) lives */
    uint32_t stereo_wr, stereo_rd;
    int16_t stereo[2 * MD_STEREO_RING];
} MdAudioThread;

/* Before the tasks run: the machine and the task share the zero. */
static inline void md_audio_thread_init(MdAudioThread *t, int pal) {
    memset(t, 0, sizeof *t);
    md_chip_reset(&t->chip);
    md_psg_reset(&t->psg);
    md_audio_pipe_reset(&t->pipe, pal);
}

/* ---- the machine (producer) -------------------------------------------- */

/* The machine's dates: the sample `at` precedes, never behind the rendered
 * position (a clock that stepped back — the diagnostic odometers — dates at
 * the renders, which is where the immediate path applied it).  The floor is
 * the machine's audio.time, which each publish keeps at the value the
 * single-core audio_run leaves. */
static inline uint64_t md_audio_thread_date(uint64_t at, uint64_t floor_sample) {
    const uint64_t date = at / MD_FM_SPAN;
    return date < floor_sample ? floor_sample : date;
}

/* The machine's own chip in threaded mode: status reads only, the renders
 * live on the audio core.  The queue keeps the writes the stream has not
 * passed; drop the consumed ones before the push fills it — the single
 * core's queue empties at the render's flushes, this one at the status
 * reads and the frame-end flush.  (The status bytes do not depend on the
 * prune: timers_to never looks at a seen entry again, and the flush's
 * register applies of seen entries go through md_ym_write_regs, which
 * repeats no 0x27 side effect.) */
static inline void md_audio_thread_status_post(MdChip *c, uint64_t date, unsigned bank,
                                               uint8_t reg, uint8_t value) {
    if (c->pend_n >= MD_CHIP_PEND - MD_CHIP_PEND / 4u) md_chip_prune(c);
    md_chip_post(c, date, bank, reg, value);
}

static inline void md_audio_thread_post(MdAudioThread *t, uint64_t date, unsigned bank,
                                        uint8_t reg, uint8_t value) {
    const uint32_t next = t->head + 1u;
    while (next - __atomic_load_n(&t->tail, __ATOMIC_ACQUIRE) > MD_AUDIO_RING) {
        /* full: the task is two busy frames behind.  Both cores run in
         * parallel, the spin lets it drain. */
    }
    t->ev[t->head & (MD_AUDIO_RING - 1u)] = (MdAudioEvent){MD_AUDIO_EV_YM, (uint8_t)bank, reg, value, date};
    __atomic_store_n(&t->head, next, __ATOMIC_RELEASE);
}

static inline void md_audio_thread_post_psg(MdAudioThread *t, uint64_t date, uint8_t value) {
    const uint32_t next = t->head + 1u;
    while (next - __atomic_load_n(&t->tail, __ATOMIC_ACQUIRE) > MD_AUDIO_RING) { }
    t->ev[t->head & (MD_AUDIO_RING - 1u)] = (MdAudioEvent){MD_AUDIO_EV_PSG, 0, 0, value, date};
    __atomic_store_n(&t->head, next, __ATOMIC_RELEASE);
}

/* The reset joins the ring with its own catch-up target: a second reset may
 * publish a later clock before the task runs, and this one must render only
 * up to its own (the machine's reset line rendered to its own instant). */
static inline void md_audio_thread_post_reset(MdAudioThread *t, uint64_t until) {
    const uint32_t next = t->head + 1u;
    while (next - __atomic_load_n(&t->tail, __ATOMIC_ACQUIRE) > MD_AUDIO_RING) { }
    t->ev[t->head & (MD_AUDIO_RING - 1u)] = (MdAudioEvent){MD_AUDIO_EV_RESET, 0, 0, 0, until};
    __atomic_store_n(&t->head, next, __ATOMIC_RELEASE);
}

/* The clock the renders may reach (a frame end, or the reset line's catch
 * up) with the reads done when it was published.  The machine keeps its
 * audio.time at the rendered position — the value the single-core audio_run
 * leaves — for its own clamps, and walks its own status chip through the
 * render's flush and pull (md_full_audio.c). */
static inline void md_audio_thread_commit(MdAudioThread *t, uint64_t until, uint64_t read_wm) {
    __atomic_store_n(&t->read_wm, read_wm, __ATOMIC_RELEASE);
    __atomic_store_n(&t->commit, until, __ATOMIC_RELEASE);
}

/* ---- the machine (consumer side of the stereo ring) --------------------- */

/* Up to max stereo frames (44.1 kHz, L then R) in FIFO order; the machine
 * decimates them per its own call, exactly as the single-core path did. */
static inline unsigned md_audio_thread_pull(MdAudioThread *t, int16_t *out, unsigned max) {
    unsigned got = 0;
    while (got < max) {
        const uint32_t wr = __atomic_load_n(&t->stereo_wr, __ATOMIC_ACQUIRE);
        uint32_t n = wr - t->stereo_rd;
        if (!n) break;
        if (n > max - got) n = max - got;
        const uint32_t at = t->stereo_rd & (MD_STEREO_RING - 1u);
        if (at + n <= MD_STEREO_RING) {
            memcpy(out + 2 * got, &t->stereo[2 * at], 2u * n * sizeof *out);
        } else {
            const uint32_t first = MD_STEREO_RING - at;
            memcpy(out + 2 * got, &t->stereo[2 * at], 2u * first * sizeof *out);
            memcpy(out + 2 * (got + first), &t->stereo[0], 2u * (n - first) * sizeof *out);
        }
        __atomic_store_n(&t->stereo_rd, t->stereo_rd + n, __ATOMIC_RELEASE);
        got += n;
    }
    return got;
}

/* ---- the audio task (consumer) ------------------------------------------ */

/* The body of the single-core audio_run on the private chip and pipe: the
 * FM samples ending at or before master clock `until`, the whole pipe pass
 * per block.  The render opens with the timer stream walked to the machine's
 * read position — the reads the single core had done — so the render's first
 * flush applies the same writes the single core's flush did.  Returns
 * non-zero when something rendered. */
static inline int md_audio_thread_samples(MdAudioThread *t, uint64_t until, uint32_t master_hz) {
    int did = 0;
    md_chip_timers_to(&t->chip, __atomic_load_n(&t->read_wm, __ATOMIC_ACQUIRE));
    while (t->pipe.time + MD_FM_SPAN <= until) {
        unsigned n = (unsigned)((until - t->pipe.time) / MD_FM_SPAN);
        if (n > 256u) n = 256u;
        int fm[2 * 256];
        md_chip_render(&t->chip, n, fm);
        md_audio_pipe_block(&t->pipe, &t->psg, n, fm, master_hz, NULL);
        did = 1;
    }
    return did;
}

/* The pipe's frames into the stereo ring, FIFO order; a full ring waits for
 * the machine, the rest stays in the pipe (its own cap drops past a
 * thousand frames, like the single-core pipe when the console stops
 * reading). */
static inline int md_audio_thread_stereo(MdAudioThread *t) {
    int did = 0;
    int16_t tmp[2 * 512];
    uint32_t wr = t->stereo_wr;
    for (;;) {
        const uint32_t rd = __atomic_load_n(&t->stereo_rd, __ATOMIC_ACQUIRE);
        uint32_t n = MD_STEREO_RING - (wr - rd);
        if (n > t->pipe.frames) n = t->pipe.frames;
        if (n > 512u) n = 512u;
        if (!n) break;
        n = md_audio_pipe_read(&t->pipe, tmp, n);
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t at = (wr + i) & (MD_STEREO_RING - 1u);
            t->stereo[2 * at] = tmp[2 * i];
            t->stereo[2 * at + 1] = tmp[2 * i + 1];
        }
        __atomic_store_n(&t->stereo_wr, wr += n, __ATOMIC_RELEASE);
        did = 1;
    }
    return did;
}

/* One run: the events the machine posted, the renders to the published
 * clock, the stereo ring.  The task calls it in a loop (each publish wakes
 * it); it returns having drained everything visible. */
static inline void md_audio_thread_run(MdAudioThread *t, uint32_t master_hz) {
    for (;;) {
        int did = 0;
        const uint64_t until = __atomic_load_n(&t->commit, __ATOMIC_ACQUIRE);
        for (;;) {
            const uint32_t head = __atomic_load_n(&t->head, __ATOMIC_ACQUIRE);
            if (t->tail == head) break;
            const MdAudioEvent e = t->ev[t->tail & (MD_AUDIO_RING - 1u)];
            if (e.kind == MD_AUDIO_EV_RESET) {
                /* the machine's path: the queued writes apply at their
                 * dates first (the catch-up the reset line ran, to its own
                 * instant), then the chip resets at the rendered position */
                md_audio_thread_samples(t, e.date, master_hz);
                md_chip_ym_reset(&t->chip, t->pipe.time / MD_FM_SPAN);
            } else if (e.kind == MD_AUDIO_EV_PSG) {
                uint64_t d = e.date;
                if (d < t->pipe.time / MD_FM_SPAN) d = t->pipe.time / MD_FM_SPAN;
                md_audio_psg_post(&t->pipe, &t->psg, d, e.value);
            } else {
                uint64_t d = e.date;
                if (d < t->chip.count) d = t->chip.count;
                md_chip_post(&t->chip, d, e.bank, e.reg, e.value);
            }
            __atomic_store_n(&t->tail, t->tail + 1u, __ATOMIC_RELEASE);
            did = 1;
        }
        did |= md_audio_thread_samples(t, until, master_hz);
        did |= md_audio_thread_stereo(t);
        if (!did) return;
    }
}

/* ---- the machine's hooks (the frontend implements, the test its own) ---- */

/* The machine under MD_AUDIO_THREAD calls these instead of the single-core
 * queue and clock: the frontend backs them with its MdAudioThread. */
void md_audio_thread_post_ym(uint64_t date, unsigned bank, uint8_t reg, uint8_t value);
void md_audio_thread_post_psg_event(uint64_t date, uint8_t value);
void md_audio_thread_post_reset_event(uint64_t until);
void md_audio_thread_publish(uint64_t until, uint64_t read_wm);

#endif
