#include "md_capture.h"
#include "m0_bench.h"
#ifdef M0BOY_BENCH_VULKAN
#include "m0_vk.h"
#include "md_vdp_spirv.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define W 320u
#define H 224u
static M0VCapture capture;
static uint64_t patched, checksum;
static uint32_t frames_run;
static MdFull m;
static uint32_t row[W];
static void cram_sync(void)
{
    static const uint8_t scale3[8] = {0, 36, 72, 109, 145, 182, 218, 255};
    for (unsigned i = 0; i < 64; i++) {
        const unsigned c = m.cram[i];
        const unsigned r = scale3[(c & 14u) >> 1], g = scale3[(c >> 5) & 7u], b = scale3[(c >> 9) & 7u];
        m.cram_argb[i] = 0xff000000u | r << 16 | g << 8 | b;
        m.cram_565[i] = (uint16_t)(r >> 3 << 11 | g >> 2 << 5 | b >> 3);
    }
}
int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: md_video_bench none|soft|capture|vulkan [frames]\n"); return 2; }
    const char *how = argv[1];
    const int gpu = !strcmp(how, "vulkan"), capturing = gpu || !strcmp(how, "capture");
    const unsigned frames = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 600;
    memset(&m, 0, sizeof m);
    m.vdp_reg[1] = 0x40; m.vdp_reg[2] = 0x30; m.vdp_reg[3] = 0x30;
    m.vdp_reg[4] = 7; m.vdp_reg[5] = 0x70; m.vdp_reg[7] = 0x10;
    m.vdp_reg[12] = 0x81; m.vdp_reg[13] = 0x3d; m.vdp_reg[15] = 2;
    m.vdp_reg[16] = 0x11; m.vdp_reg[17] = 0; m.vdp_reg[18] = 0;
    for (unsigned i = 0; i < 65536; i++) m.vram[i] = (uint8_t)(i * 37u + (i >> 8) * 13u);
    for (unsigned i = 0; i < 80; i++) m.vsram[i] = (uint8_t)(i * 7u);
    for (unsigned i = 0; i < 64; i++) m.cram[i] = (uint16_t)((i * 0x021u) & 0x0eeeu);
    cram_sync();
    for (unsigned i = 0; i < 32; i++) {
        const unsigned a = (m.vdp_reg[5] << 9) + i * 8;
        const uint16_t sy = (uint16_t)((i * 7u) & 0x1ffu), shape = 0x0500, tile = (uint16_t)((i * 3u) & 0x7ffu);
        const uint16_t sx = (uint16_t)((i * 9u + 20u) & 0x1ffu);
        m.vram[a] = (uint8_t)(sy >> 8); m.vram[a + 1] = (uint8_t)sy;
        m.vram[a + 2] = (uint8_t)(shape >> 8); m.vram[a + 3] = (uint8_t)shape;
        m.vram[a + 4] = (uint8_t)(tile >> 8); m.vram[a + 5] = (uint8_t)tile;
        m.vram[a + 6] = (uint8_t)(sx >> 8); m.vram[a + 7] = (uint8_t)sx;
    }
    memset(md_vram_dirty, 1, sizeof md_vram_dirty);
    if (!md_capture_init(&capture, 224)) return 2;
    if (strcmp(how, "none") != 0 && strcmp(how, "soft") != 0 && !capturing) {
        fprintf(stderr, "unknown mode %s\n", how); return 2;
    }
#ifdef M0BOY_BENCH_VULKAN
    M0Vk *vk = NULL;
    if (gpu && (!(vk = m0_vk_open(NULL)) || !m0_vk_compositor(vk, md_vdp_spirv, sizeof md_vdp_spirv, W, H,
                                                              MD_CAPTURE_MEMORY, MD_CAPTURE_REG_WORDS))) return 77;
#else
    if (gpu) { fprintf(stderr, "built without Vulkan\n"); return 77; }
#endif
    const uint64_t start = m0_bench_thread_ns();
    for (unsigned f = 0; f < frames; f++) {
        for (unsigned i = 0; i < 8; i++) {
            const unsigned a = (0x40u + i) * 32u;
            for (unsigned b = 0; b < 16; b++) {
                m.vram[a + b] = (uint8_t)(f + i * 3 + b * 5);
                md_vram_dirty[(a + b) >> 8] = 1;
            }
        }
        m.vdp_reg[13] = (uint16_t)(f & 0x3f);
        for (unsigned y = 0; y < H; y++) {
            if ((y & 31) == 0) { m.vsram[0] = (uint8_t)(y + f); m.cram[1] = (uint16_t)((f + y) & 0xeee); cram_sync(); }
            if (!strcmp(how, "soft")) {
                md_full_render_line(&m, y, row);
                checksum += row[0] + row[W / 2] + row[W - 1];
            } else if (capturing) {
                MdLineCtx ctx;
                md_full_line_ctx(&m, &ctx);
                md_capture_line(&capture, &m, y, &ctx);
                checksum += capture.used & 255u;
            }
        }
        if (capturing) {
            for (uint32_t i = 0; i < capture.patches; ++i) patched += capture.patch[i].size;
#ifdef M0BOY_BENCH_VULKAN
            if (vk) { if (!m0_vk_composite(vk, &capture)) return 1; }
            else
#endif
            m0_vc_reset(&capture);
        }
        frames_run++;
    }
    const uint64_t spent = m0_bench_thread_ns() - start;
#ifdef M0BOY_BENCH_VULKAN
    if (vk) m0_vk_close(vk);
#endif
    printf("emulation thread: %.4f ms/frame\n", frames ? (double)spent / 1e6 / frames : 0.0);
    printf("%s: %u frames (%u run), %llu bytes of video memory per frame, check %llu\n", how, frames, frames_run,
           (unsigned long long)(patched / (frames ? frames : 1)), (unsigned long long)checksum);
    return 0;
}
