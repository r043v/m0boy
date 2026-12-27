#include "neogeo_capture.h"
#include "m0_bench.h"
#ifdef M0BOY_BENCH_VULKAN
#include "m0_vk.h"
#include "neogeo_lspc_spirv.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define W NG_WIDTH
#define H NG_HEIGHT
static M0VCapture capture;
static uint64_t patched, checksum;
static uint32_t frames_run;
static uint8_t rom_p[256], rom_bios[256], rom_m[256], rom_s[0x8000], rom_sfix[0x8000], rom_lo[0x10000], rom_c[0x8000];
int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: neogeo_video_bench none|soft|capture|vulkan [frames]\n"); return 2; }
    const char *how = argv[1];
    const int gpu = !strcmp(how, "vulkan"), capturing = gpu || !strcmp(how, "capture");
    const unsigned frames = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 600;
    for (unsigned i = 0; i < sizeof rom_s; i++) { rom_s[i] = (uint8_t)(i * 37u + 5u); rom_sfix[i] = (uint8_t)(i * 29u + 3u); }
    for (unsigned i = 0; i < sizeof rom_lo; i++) rom_lo[i] = (uint8_t)(i * 13u + 7u);
    for (unsigned i = 0; i < sizeof rom_c; i++) rom_c[i] = (uint8_t)(i * 11u + 1u);
    NgRoms roms = {0};
    roms.p = (NgRom){rom_p, sizeof rom_p}; roms.bios = (NgRom){rom_bios, sizeof rom_bios};
    roms.m = (NgRom){rom_m, sizeof rom_m}; roms.s = (NgRom){rom_s, sizeof rom_s};
    roms.sfix = (NgRom){rom_sfix, sizeof rom_sfix}; roms.lo = (NgRom){rom_lo, sizeof rom_lo};
    roms.c = (NgRom){rom_c, sizeof rom_c};
    NgMachine *m = ng_create(&roms);
    if (!m || !neogeo_capture_init(&capture, m)) return 2;
    NgState *s = ng_state(m);
    s->sys = 0x20; s->vmode = 0; s->anim = 0;
    for (unsigned i = 0; i < 0x8800; i++) s->vram[i] = (uint16_t)(i * 29u + 11u);
    for (unsigned b = 0; b < 2; b++)
        for (unsigned i = 0; i < 0x1000; i++) s->palette[b][i] = (uint16_t)(i * 73u + b * 19u);
    for (unsigned i = 0; i < 381; i++) {
        s->vram[0x8200 + i] = (uint16_t)((i * 7u) & 0x1ffu);
        s->vram[0x8000 + i] = (uint16_t)(0x300u | ((i & 15u) << 8));
        s->vram[0x8400 + i] = (uint16_t)((i * 9u + 20u) << 7);
    }
    memset(ng_vram_dirty, 1, sizeof ng_vram_dirty); memset(ng_pal_dirty, 1, sizeof ng_pal_dirty);
    if (strcmp(how, "none") && strcmp(how, "soft") && !capturing) { fprintf(stderr, "unknown mode %s\n", how); return 2; }
    uint32_t row[W];
#ifdef M0BOY_BENCH_VULKAN
    M0Vk *vk = NULL;
    if (gpu && (!(vk = m0_vk_open(NULL)) || !m0_vk_compositor(vk, neogeo_lspc_spirv, sizeof neogeo_lspc_spirv, W, H,
                                                              capture.memory_size, NG_CAPTURE_REG_WORDS))) return 77;
#else
    if (gpu) { fprintf(stderr, "built without Vulkan\n"); return 77; }
#endif
    const uint64_t start = m0_bench_thread_ns();
    for (unsigned f = 0; f < frames; f++) {
        for (unsigned i = 0; i < 8; i++) {
            const unsigned w = 0x10 + i * 32;
            for (unsigned b = 0; b < 16; b++) {
                s->vram[w + b] = (uint16_t)(f + i * 3 + b * 5);
                ng_vram_dirty[((w + b) * 2) >> 8] = 1;
            }
        }
        for (unsigned i = 0; i < 32; i++) {
            s->vram[0x8200 + i] = (uint16_t)((i * 7u + f * 3u) & 0x1ffu);
            ng_vram_dirty[((0x8200 + i) * 2) >> 8] = 1;
        }
        s->palette[0][1] = (uint16_t)(f * 17u);
        ng_pal_dirty[0] = 1;
        for (unsigned y = 0; y < H; y++) {
            const unsigned line = y + 16;
            ng_prepare_line_list(m, line);
            if (!strcmp(how, "soft")) {
                ng_render_line(m, line, row);
                checksum += row[0] + row[W / 2] + row[W - 1];
            } else if (capturing) {
                neogeo_capture_line(&capture, m, line);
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
    ng_destroy(m);
    return 0;
}
