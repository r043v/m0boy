/* CPU cost per frame of the two ways to hand a Game Gear / Master System VDP
 * frame over, on a generated mode-4 scene that really draws: tiles, maps,
 * sprites, CRAM, eight animated tiles, sprite moves and a mid-frame scroll
 * change.  Run under `perf stat -e instructions:u` in each mode and subtract
 * `none` (the same scene, lines thrown away):
 *   gg_video_bench none|soft|capture|vulkan [frames] */
#include "gg_capture.h"
#include "m0_bench.h"
#ifdef M0BOY_BENCH_VULKAN
#include "m0_vk.h"
#include "sega_vdp_spirv.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef GG_SMS
#define GG_SMS 0
#endif

static M0VCapture capture;
static uint16_t rowbuf[GG_ROW_STRIDE], tmpbuf[GG_ROW_STRIDE];
static uint8_t staging[1 << 20];
static uint64_t patched, checksum;
static uint64_t pixels_checksum;

static void soft_row(void *ctx, unsigned y, uint16_t *pixels)
{
    (void)ctx; (void)y;
    memcpy(rowbuf + GG_ROW_PAD, pixels, GG_WIDTH * sizeof *rowbuf);
    pixels_checksum += rowbuf[GG_ROW_PAD] + rowbuf[GG_ROW_PAD + GG_WIDTH / 2] + rowbuf[GG_ROW_PAD + GG_WIDTH - 1];
}

static void wr(uint16_t a, uint8_t v)
{
    machine.vram[a & 0x3fff] = v;
    gg_video_dirty[(a & 0x3fff) >> 8] = 1;
}

static void cram_wr(unsigned i, uint8_t v) { machine.cram[i & 63] = v; }

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: gg_video_bench none|soft|capture|vulkan [frames]\n"); return 2; }
    const char *how = argv[1];
    const int gpu = !strcmp(how, "vulkan"), capturing = gpu || !strcmp(how, "capture");
    const unsigned frames = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 600;
    static uint8_t rom[0x4000];
    gg_init_system(rom, sizeof rom, NULL, GG_SMS);
    if (!gg_capture_init(&capture, GG_SMS)) return 2;
    for (uint32_t a = 0; a < 0x4000; ++a) wr((uint16_t)a, (uint8_t)(a * 37u >> 3));
    for (unsigned i = 0; i < 768; i++) {
        wr((uint16_t)(0x3800 + 2 * i), (uint8_t)(i * 7u));
        wr((uint16_t)(0x3800 + 2 * i + 1), (uint8_t)((i & 15u) << 4 | (i & 1 ? 0x200 : 0)));
    }
    for (unsigned i = 0; i < 64; i++) wr((uint16_t)(0x3f00 + i), (uint8_t)(i < 16 ? i * 11 % 192 : i * 29));
    wr(0x3f00, 0xd0);
    for (unsigned i = 0; i < 64; i++) cram_wr(i, (uint8_t)(i * 3 + 1));
    machine.vdp[0] = 0x26;
    machine.vdp[1] = 0x40;
    machine.vdp[2] = 0x0e;
    machine.vdp[3] = 0xff;
    machine.vdp[4] = 0xff;
    machine.vdp[5] = 0xfb;
    machine.vdp[6] = 0xfb;
    machine.vdp[7] = 0x00;
    machine.vdp[8] = 0x00;
    machine.vdp[9] = 0x00;
    machine.vdp[10] = 0x30;
    machine.sat_base = 0x3f00;
    machine.sprites_dirty = 1;
    gg_vdp_restore();
    if (!strcmp(how, "soft")) {
        machine.row = soft_row;
        machine.row_out = rowbuf + GG_ROW_PAD;
        machine.row_tmp = tmpbuf + GG_ROW_PAD;
        machine.draw_line = NULL;
    } else if (capturing) {
        gg_capture_attach(&capture);
    } else if (strcmp(how, "none") != 0) {
        fprintf(stderr, "unknown mode %s\n", how); return 2;
    }

#ifdef M0BOY_BENCH_VULKAN
    M0Vk *vk = NULL;
    if (gpu && (!(vk = m0_vk_open(NULL)) || !m0_vk_compositor(vk, sega_vdp_spirv, sizeof sega_vdp_spirv, GG_SMS ? 256 : 160, GG_SMS ? GG_ACTIVE : GG_HEIGHT,
                                                            GG_CAPTURE_MEMORY, GG_CAPTURE_REG_WORDS))) return 77;
#else
    if (gpu) { fprintf(stderr, "built without Vulkan\n"); return 77; }
#endif
    const uint64_t start = m0_bench_thread_ns();
    for (unsigned f = 0; f < frames; ++f) {
        machine.frame_start = f * GG_FRAME_CYCLES;
        machine.render_line = 0;
        machine.render_at = machine.frame_start;
        machine.vscroll = (uint8_t)(f * 3);
        machine.vdp[9] = machine.vscroll;
        /* animated tiles, names, sprites and palette */
        for (unsigned i = 0; i < 8; ++i)
            for (unsigned b = 0; b < 32; ++b)
                wr((uint16_t)(i * 32 + b), (uint8_t)(f + i * 3 + b * 5));
        for (unsigned i = 0; i < 32; ++i) {
            wr((uint16_t)(0x3800 + 2 * (i * 24 + (f & 31))), (uint8_t)(f + i * 7));
            wr((uint16_t)(0x3f04 + 4 * i + 1), (uint8_t)(i * 11 + f * 3));
        }
        for (unsigned i = 0; i < 4; ++i) cram_wr(i * 17, (uint8_t)(f + i * 31));
        for (unsigned y = 0; y < GG_ACTIVE; ++y) {
            if ((y & 15) == 0) {
                machine.vdp[8] = (uint8_t)(f + y);
                wr((uint16_t)(0x3800 + ((y / 8) * 64) + (f & 63)), (uint8_t)(f + y));
            }
            machine.cyc = machine.frame_start + y * GG_LINE_CYCLES;
            gg_vdp_catchup();
            if (!strcmp(how, "soft")) checksum += rowbuf[GG_ROW_PAD];
            else if (capturing) checksum += capture.used & 255u;
        }
        if (capturing) {
            for (uint32_t i = 0; i < capture.patches; ++i) patched += capture.patch[i].size;
            if (capture.used && capture.used <= sizeof staging) memcpy(staging, capture.data, capture.used);
            checksum += staging[0];
            #ifdef M0BOY_BENCH_VULKAN
            if (vk) { if (!m0_vk_composite(vk, &capture)) return 1; }
            else
#endif
            m0_vc_reset(&capture);
        }
        checksum += pixels_checksum & 7u;
    }
    const uint64_t spent = m0_bench_thread_ns() - start;
#ifdef M0BOY_BENCH_VULKAN
    if (vk) m0_vk_close(vk);
#endif
    printf("emulation thread: %.4f ms/frame\n", frames ? (double)spent / 1e6 / frames : 0.0);
    if (capturing) gg_capture_detach();
    printf("%s %s: %u frames, %llu bytes of video memory per frame, check %llu\n", how,
           GG_SMS ? "sms" : "gg", frames, (unsigned long long)(patched / (frames ? frames : 1)),
           (unsigned long long)checksum);
    return 0;
}
