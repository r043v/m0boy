/* The pipe's block pass (md_audio_pipe_block) against the per-sample pass
 * it replaces: the same FM samples and PSG writes, one side span by span
 * through the old emitter (md_audio_pipe_emit, md_audio_between), the other
 * in blocks of up to 256 — the drained frames, the running state and the
 * FNV hash must agree to the byte, NTSC and PAL. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "md_audio_core.h"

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

/* the old per-sample pass: one span, its PSG ticks averaged, the emitter
 * that interpolates frame by frame (md_audio_between) */
static void ref_span(MdAudioPipe *p, MdPsg *psg, int fm0, int fm1, uint32_t master_hz) {
    const unsigned ticks = md_audio_psg_ticks(p);
    const int tone = ticks ? psg76489_span(psg, ticks, PSG_SEGA_MD, md_psg_amp) / (int)ticks : 0;
    md_audio_pipe_emit(p, fm0 * 3 / 4 + tone, fm1 * 3 / 4 + tone, master_hz);
}

static void one_run(int pal, uint32_t seed) {
    rng_state = seed;
    const uint32_t master = md_audio_hz(pal);
    MdAudioPipe ref, blk;
    MdPsg ref_psg, blk_psg;
    md_audio_pipe_reset(&ref, pal);
    md_audio_pipe_reset(&blk, pal);
    md_psg_reset(&ref_psg);
    md_psg_reset(&blk_psg);

    long frames = 0;
    for (unsigned block = 0; block < 600; ++block) {
        if (rnd() % 4u == 0u) {   /* a PSG write before the block */
            const uint8_t value = (uint8_t)rnd();
            md_psg_write(&ref_psg, value);
            md_psg_write(&blk_psg, value);
        }
        const unsigned n = 1u + rnd() % 256u;
        int fm[2 * 256];
        for (unsigned i = 0; i < n; ++i) {
            /* the chip's channel units, the 9-bit DAC ladder around zero */
            fm[2 * i] = (int)(rnd() % 17000u) - 8500;
            fm[2 * i + 1] = (int)(rnd() % 17000u) - 8500;
        }
        for (unsigned i = 0; i < n; ++i)
            ref_span(&ref, &ref_psg, fm[2 * i], fm[2 * i + 1], master);
        md_audio_pipe_block(&blk, &blk_psg, n, fm, master, NULL);
        check("frames", (long)ref.frames, (long)blk.frames, (int)__LINE__);
        if (ref.frames == blk.frames && ref.frames &&
            memcmp(ref.out, blk.out, ref.frames * 2u * sizeof *ref.out))
            { printf("FAIL pal=%d seed=%u block %u: frames differ\n", pal, seed, block); ++failures; }
        frames += ref.frames;
        int16_t r[4096], b[4096];
        const unsigned got_r = md_audio_pipe_read(&ref, r, 4096);
        const unsigned got_b = md_audio_pipe_read(&blk, b, 4096);
        check("drained", (long)got_r, (long)got_b, (int)__LINE__);
        if (got_r && memcmp(r, b, got_r * 2u * sizeof *r))
            { printf("FAIL pal=%d seed=%u block %u: drained differ\n", pal, seed, block); ++failures; }
        check("hash", (long)ref.hash, (long)blk.hash, (int)__LINE__);
        check("time", (long)ref.time, (long)blk.time, (int)__LINE__);
        check("next", (long)ref.next, (long)blk.next, (int)__LINE__);
        check("psg_rest", (long)ref.psg_rest, (long)blk.psg_rest, (int)__LINE__);
        if (memcmp(ref.last, blk.last, sizeof ref.last) || memcmp(ref.dc, blk.dc, sizeof ref.dc))
            { printf("FAIL pal=%d seed=%u block %u: dc/last differ\n", pal, seed, block); ++failures; }
        if (memcmp(&ref_psg, &blk_psg, sizeof(MdPsg)))
            { printf("FAIL pal=%d seed=%u block %u: psg state differs\n", pal, seed, block); ++failures; }
        if (failures > 4) return;
    }
    printf("pal=%d seed=%u: %ld frames, %s\n", pal, seed, frames, failures ? "MISMATCH" : "ok");
}

int main(void) {
    one_run(0, 31);
    one_run(1, 32);
    if (failures) printf("%d failure(s)\n", failures);
    else printf("md pipe block: the frames are the per-sample emitter's to the byte\n");
    return failures != 0;
}
