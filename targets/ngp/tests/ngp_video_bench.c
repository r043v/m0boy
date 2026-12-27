#include "ngp_capture.h"
#include "m0_bench.h"
#ifdef M0BOY_BENCH_VULKAN
#include "m0_vk.h"
#include "ngp_k2ge_spirv.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static M0VCapture capture;
static uint64_t patched, checksum;
static uint32_t frames_run;
static uint32_t view[14];
static void hooked_noop(const ngp_t *m, unsigned line, const uint32_t *v) { (void)m; (void)line; (void)v; }
static void snap_view(void) {
    const ngp_gfx_t *g = &machine.gfx;
    view[0] = g->wba_h; view[1] = g->wba_v; view[2] = g->wsi_h; view[3] = g->wsi_v;
    view[4] = g->s1so_h; view[5] = g->s1so_v; view[6] = g->s2so_h; view[7] = g->s2so_v;
    view[8] = g->po_h; view[9] = g->po_v; view[10] = (g->p_f & 0x80) ? 1u : 0u;
    view[11] = g->bg_col; view[12] = g->control_2d & 7u; view[13] = (g->control_2d & 0x80) ? 1u : 0u;
}
int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: ngp_video_bench none|soft|capture|vulkan [frames]\n"); return 2; }
    const char *how = argv[1];
    const int gpu = !strcmp(how, "vulkan"), capturing = gpu || !strcmp(how, "capture");
    const unsigned frames = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 600;
    static uint8_t rom[0x100], bios[NGP_BIOS_BYTES];
    rom[0x23] = 0x10;
    machine.bios = bios;
    ngp_load_rom(rom, sizeof rom);
    ngp_reset();
    ngp_gfx_t *g = &machine.gfx;
    g->k2ge_mode = 0;
    for (unsigned i = 0; i < sizeof g->character_ram; i++) g->character_ram[i] = (uint8_t)(i * 37u + 5u);
    for (unsigned i = 0; i < sizeof g->scroll_vram; i++) g->scroll_vram[i] = (uint8_t)(i * 13u + 7u);
    for (unsigned i = 0; i < sizeof g->palette_ram; i++) g->palette_ram[i] = (uint8_t)(i * 29u + 3u);
    for (unsigned i = 0; i < sizeof g->sprite_vram; i++) g->sprite_vram[i] = (uint8_t)(i * 11u + 1u);
    for (unsigned i = 0; i < sizeof g->sprite_pal; i++) g->sprite_pal[i] = (uint8_t)(i & 15u);
    memset(ngp_vram_dirty, 1, sizeof ngp_vram_dirty); memset(ngp_scroll_dirty, 1, sizeof ngp_scroll_dirty);
    memset(ngp_pal_dirty, 1, sizeof ngp_pal_dirty); memset(ngp_sprite_dirty, 1, sizeof ngp_sprite_dirty);
    if (!ngp_capture_init(&capture)) return 2;
    if (!strcmp(how, "none") || capturing) ngp_video_capture_hook = hooked_noop;
    else if (strcmp(how, "soft") != 0) { fprintf(stderr, "unknown mode %s\n", how); return 2; }
    ngp_gfx_write(0x8002, 0); ngp_gfx_write(0x8003, 0);
    ngp_gfx_write(0x8004, 0xA0); ngp_gfx_write(0x8005, 0xFF);
    ngp_gfx_write(0x8012, 0); ngp_gfx_write(0x8020, 0); ngp_gfx_write(0x8021, 0);
    ngp_gfx_write(0x8030, 0); ngp_gfx_write(0x8032, 0); ngp_gfx_write(0x8033, 0);
    ngp_gfx_write(0x8034, 0); ngp_gfx_write(0x8035, 0); ngp_gfx_write(0x8118, 0x80);
#ifdef M0BOY_BENCH_VULKAN
    M0Vk *vk = NULL;
    if (gpu && (!(vk = m0_vk_open(NULL)) || !m0_vk_compositor(vk, ngp_k2ge_spirv, sizeof ngp_k2ge_spirv, NGP_SCREEN_W, NGP_SCREEN_H,
                                                            NGP_CAPTURE_MEMORY, NGP_CAPTURE_REG_WORDS))) return 77;
#else
    if (gpu) { fprintf(stderr, "built without Vulkan\n"); return 77; }
#endif
    const uint64_t start = m0_bench_thread_ns();
    for (unsigned f = 0; f < frames; f++) {
        g->raster_line = 0;
        for (unsigned i = 0; i < 8; i++)
            for (unsigned b = 0; b < 8; b++)
                ngp_gfx_write(0xA010 + i * 16 + b, (uint8_t)(f + i * 3 + b * 5));
        for (unsigned i = 0; i < 24; i++) {
            ngp_gfx_write(0x9000 + 64 * i + 2 * (f & 31), (uint8_t)(f + i * 7));
            ngp_gfx_write(0x8803 + 4 * i, (uint8_t)((i * 7 + f) & 0xFF));
            ngp_gfx_write(0x8800 + 4 * i, (uint8_t)((i * 13 + 0x40) & 0xFF));
        }
        ngp_gfx_write(0x8032, (uint8_t)(f & 63));
        ngp_gfx_write(0x8020, (uint8_t)(f & 15));
        for (unsigned y = 0; y < NGP_SCREEN_H; y++) {
            if ((y & 31) == 0) ngp_gfx_write(0x8033, (uint8_t)(f + y));
            snap_view();
            if (capturing) ngp_capture_line(&capture, &machine, y, view);
            ngp_gfx_line();
            if (!strcmp(how, "soft")) {
                const uint16_t *row = ngp_frame() + y * NGP_SCREEN_W;
                checksum += row[0] + row[NGP_SCREEN_W / 2] + row[NGP_SCREEN_W - 1];
            } else checksum += capture.used & 255u;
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
    ngp_video_capture_hook = NULL;
    printf("%s: %u frames (%u run), %llu bytes of video memory per frame, check %llu\n", how, frames, frames_run,
           (unsigned long long)(patched / (frames ? frames : 1)), (unsigned long long)checksum);
    return 0;
}
