/* The second core's audio protocol (md_audio_thread.h): the same random
 * journals through the single-core port path (chip and pipe posted dated,
 * the frame-end renders, status reads on the way, the console's decimation
 * per call) and through the split (the machine posts to the ring and to its
 * status chip, the consumer renders at the commits and ships the stereo
 * frames).  Every status byte is compared as it is read, with the timer
 * counters and the stream's register shadow; the pipe's output and the
 * console's mono bytes are compared at every frame end; the render chips'
 * register files and sample clocks once the journal is done.  The consumer
 * runs at three interleavings — after every event, mid-frame, only at the
 * frame end — and the tight build (small rings) wraps both rings and runs
 * the producer's wait for room. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include "md_audio_thread.h"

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

/* ---- the machine's hooks over the test's instance ----------------------- */

static MdAudioThread thr;
void md_audio_thread_post_ym(uint64_t date, unsigned bank, uint8_t reg, uint8_t value) {
    md_audio_thread_post(&thr, date, bank, reg, value);
}
void md_audio_thread_post_psg_event(uint64_t date, uint8_t value) {
    md_audio_thread_post_psg(&thr, date, value);
}
void md_audio_thread_post_reset_event(uint64_t until) { md_audio_thread_post_reset(&thr, until); }
void md_audio_thread_publish(uint64_t until, uint64_t read_wm) { md_audio_thread_commit(&thr, until, read_wm); }

/* ---- the two machine sides ---------------------------------------------- */

static MdChip ref_chip;        /* single-core: one chip plays both roles */
static MdPsg ref_psg;
static MdAudioPipe ref_pipe;
static uint64_t ref_time;      /* its audio.time */
static MdChip st_chip;         /* the split's status chip */
static uint64_t st_time;
static int held;               /* the console decimation's filler */
static uint32_t master_hz;
static int hz_slow;            /* consumer cadence: 0 every event, 1 mid-frame, 2 frame end */

static void consumer_run(void) { md_audio_thread_run(&thr, master_hz); }

/* The single-core audio_run (the machine's own body). */
static void ref_audio_run(uint64_t until) {
    while (ref_pipe.time + MD_FM_SPAN <= until) {
        unsigned n = (unsigned)((until - ref_pipe.time) / MD_FM_SPAN);
        if (n > 256u) n = 256u;
        int fm[2 * 256];
        md_chip_render(&ref_chip, n, fm);
        md_audio_pipe_block(&ref_pipe, &ref_psg, n, fm, master_hz, NULL);
    }
}

/* The streams the status reads see must be the same: flags, counters and
 * the 0x24-0x27 shadow (only at a read: both walked to the same date; the
 * frame end walks the single-core's stream too, the status chip's stays at
 * its last read). */
static void check_status_stream(int line) {
    check("status flag", ref_chip.ym.status, st_chip.ym.status, line);
    check("timer a", ref_chip.ym.timer_a, st_chip.ym.timer_a, line);
    check("timer b", ref_chip.ym.timer_b, st_chip.ym.timer_b, line);
    check("timer b sub", ref_chip.ym.timer_b_sub, st_chip.ym.timer_b_sub, line);
    check("timer shadow", memcmp(ref_chip.tim_reg, st_chip.tim_reg, 4u) != 0, 0, line);
}

/* The pipes, field-wise: the split's emitted frames sit in its stereo ring
 * (the task moved them out of the pipe), the single-core's still in the
 * pipe — one FIFO across the two; the ring's tail past `frames` holds
 * different stale bytes on each side, so only the live region compares. */
static void check_pipe(int line) {
    check("pipe clocks", memcmp(&ref_pipe, &thr.pipe, offsetof(MdAudioPipe, out)) != 0, 0, line);
    check("pipe hash", (long)ref_pipe.hash, (long)thr.pipe.hash, line);
    check("pipe psg n", (long)ref_pipe.psg_n, (long)thr.pipe.psg_n, line);
    check("pipe psg queue", memcmp(ref_pipe.psg_date, thr.pipe.psg_date,
                                   ref_pipe.psg_n * sizeof ref_pipe.psg_date[0]) != 0 ||
          memcmp(ref_pipe.psg_value, thr.pipe.psg_value, ref_pipe.psg_n) != 0, 0, line);
    const uint32_t inflight = thr.stereo_wr - thr.stereo_rd;
    check("pipe frames", (long)(inflight + thr.pipe.frames), (long)ref_pipe.frames, line);
    int diff = 0;
    for (unsigned i = 0; i < ref_pipe.frames && !diff; ++i) {
        int16_t l, r;
        if (i < thr.pipe.frames) { l = thr.pipe.out[2 * i]; r = thr.pipe.out[2 * i + 1]; }
        else {
            const uint32_t at = (thr.stereo_rd + (i - thr.pipe.frames)) & (MD_STEREO_RING - 1u);
            l = thr.stereo[2 * at]; r = thr.stereo[2 * at + 1];
        }
        if (l != ref_pipe.out[2 * i] || r != ref_pipe.out[2 * i + 1]) diff = 1;
    }
    check("pipe output", diff, 0, line);
}

/* The console decimation, both sides, one call pattern. */
static void check_console_bytes(int line) {
    int16_t ref_pcm[2 * 800], thr_pcm[2 * 800];
    uint8_t ref_out[187], thr_out[187];
    const unsigned n = 180u + rnd() % 8u;
    const unsigned ref_got = md_audio_pipe_read(&ref_pipe, ref_pcm, n * 4u);
    const unsigned thr_got = md_audio_thread_pull(&thr, thr_pcm, n * 4u);
    check("frames read", (long)thr_got, (long)ref_got, line);
    check("frames equal", memcmp(ref_pcm, thr_pcm, 2u * ref_got * sizeof *ref_pcm) != 0, 0, line);
    unsigned rf = 0, tf = 0;
    for (unsigned i = 0; i < n; ++i) {
        int rs = 0, rframes = 0, ts = 0, tframes = 0;
        for (; rframes < 4 && rf < ref_got; ++rframes, ++rf) rs += ref_pcm[2 * rf] + ref_pcm[2 * rf + 1];
        for (; tframes < 4 && tf < thr_got; ++tframes, ++tf) ts += thr_pcm[2 * tf] + thr_pcm[2 * tf + 1];
        int rv = rframes ? (rs / (2 * rframes)) >> 7 : held;
        int tv = tframes ? (ts / (2 * tframes)) >> 7 : held;
        if (rv > 127) rv = 127;
        if (rv < -128) rv = -128;
        held = rv;
        if (tv > 127) tv = 127;
        if (tv < -128) tv = -128;
        ref_out[i] = (uint8_t)(rv + 128);
        thr_out[i] = (uint8_t)(tv + 128);
    }
    check("console bytes", memcmp(ref_out, thr_out, n) != 0, 0, line);
}

/* The machine's own YM write (the sound_store port path, both modes). */
static void machine_write(uint64_t at, unsigned bank, uint8_t reg, uint8_t value) {
    const uint64_t date = md_audio_thread_date(at, ref_time / MD_FM_SPAN);
    md_chip_post(&ref_chip, date, bank, reg, value);
    const uint64_t sdate = md_audio_thread_date(at, st_time / MD_FM_SPAN);
    check("post floor", (long)sdate, (long)date, (int)__LINE__);
    md_audio_thread_post_ym(sdate, bank, reg, value);
    md_audio_thread_status_post(&st_chip, sdate, bank, reg, value);
    if (hz_slow == 0) consumer_run();
    else if (thr.head - thr.tail >= MD_AUDIO_RING - 1u) consumer_run();   /* the task keeps up */
}

static void machine_psg(uint64_t at, uint8_t value) {
    const uint64_t date = md_audio_thread_date(at, ref_time / MD_FM_SPAN);
    md_audio_psg_post(&ref_pipe, &ref_psg, date, value);
    const uint64_t sdate = md_audio_thread_date(at, st_time / MD_FM_SPAN);
    md_audio_thread_post_psg_event(sdate, value);
    if (hz_slow == 0) consumer_run();
    else if (thr.head - thr.tail >= MD_AUDIO_RING - 1u) consumer_run();
}

static void machine_status(uint64_t at) {
    const uint8_t want = md_chip_status(&ref_chip, at / MD_FM_SPAN);
    const uint8_t got = md_chip_status(&st_chip, at / MD_FM_SPAN);
    check("status byte", got, want, (int)__LINE__);
    check_status_stream(__LINE__);
}

/* The machine's own YM reset (the sound_control path, both modes). */
static void machine_reset(uint64_t at) {
    ref_audio_run(at / MD_FM_SPAN * MD_FM_SPAN);
    ref_time = at / MD_FM_SPAN * MD_FM_SPAN;
    md_chip_ym_reset(&ref_chip, ref_time / MD_FM_SPAN);
    const uint64_t began = st_time;   /* where the render starts */
    st_time = at / MD_FM_SPAN * MD_FM_SPAN;
    md_audio_thread_publish(st_time, st_chip.timed);
    md_audio_thread_post_reset_event(st_time);
    md_chip_flush(&st_chip, began / MD_FM_SPAN);
    md_chip_timers_to(&st_chip, st_time / MD_FM_SPAN);
    md_chip_ym_reset_at(&st_chip, st_time / MD_FM_SPAN);
    if (hz_slow == 0 || thr.head - thr.tail >= MD_AUDIO_RING - 1u) consumer_run();
}

static void one_run(uint32_t seed, int pal, int slow) {
    rng_state = seed;
    master_hz = pal ? MASTER_PAL : MASTER_NTSC;
    hz_slow = slow;
    held = 0;
    const uint32_t frame_master = pal ? 313u * 3420u : 262u * 3420u;
    md_chip_reset(&ref_chip);
    md_chip_reset(&st_chip);
    md_psg_reset(&ref_psg);
    md_audio_pipe_reset(&ref_pipe, pal);
    md_audio_thread_init(&thr, pal);
    ref_time = st_time = 0;

    for (unsigned frame = 0; frame < 40; ++frame) {
        const uint64_t start = (uint64_t)frame * frame_master;
        const uint64_t end = start + frame_master;
        uint64_t at = start + 200u + rnd() % 400u;
        int mid = 0;
        while (at < end) {
            const uint32_t pick = rnd() % 100u;
            if (pick < 46) {   /* a YM write */
                const uint8_t reg = regs[rnd() % sizeof regs];
                unsigned value = rnd() % 256u;
                if (reg == 0x24 || reg == 0x26) value = (unsigned)0xe0 + rnd() % 32u;
                if (reg == 0x27) value = reg27[rnd() % sizeof reg27];
                machine_write(at, (unsigned)(rnd() & 1u), reg, (uint8_t)value);
            } else if (pick < 64) {
                machine_psg(at, (uint8_t)(rnd() % 256u));
            } else if (pick < 96) {
                machine_status(at);
            } else {
                machine_reset(at);
            }
            if (hz_slow == 1 && !mid && at >= start + frame_master / 2u) { consumer_run(); mid = 1; }
            at += 1u + rnd() % (pick < 96 ? 2000u : 30000u);
        }
        /* the frame end: the clock published with the reads done, this
         * chip's flush and pull through the render target, the consumer's
         * run, then the same comparisons the single-core machine produces */
        ref_audio_run(end);
        ref_time = end / MD_FM_SPAN * MD_FM_SPAN;
        const uint64_t began = st_time;
        st_time = ref_time;
        md_audio_thread_publish(end, st_chip.timed);
        md_chip_flush(&st_chip, began / MD_FM_SPAN);
        md_chip_timers_to(&st_chip, st_time / MD_FM_SPAN);
        consumer_run();
        check_pipe(__LINE__);
        check("render chips", memcmp(&ref_chip.ym.reg, &thr.chip.ym.reg, sizeof ref_chip.ym.reg) != 0, 0, (int)__LINE__);
        check("sample clock", (long)thr.chip.count, (long)ref_chip.count, (int)__LINE__);
        check_console_bytes(__LINE__);
        consumer_run();   /* the task refills the ring between the calls */
        check_console_bytes(__LINE__);
        consumer_run();
    }
    printf("seed=%u %s slow=%d: chip %llu samples, %s\n", seed, pal ? "pal" : "ntsc", slow,
           (unsigned long long)ref_chip.count, failures ? "MISMATCH" : "ok");
}

int main(void) {
    one_run(21, 0, 0);
    one_run(22, 0, 1);
    one_run(23, 0, 2);
    one_run(24, 1, 2);
    if (failures) printf("%d failure(s)\n", failures);
    else printf("md audio thread: split identical to the single-core port, statuses included\n");
    return failures != 0;
}
