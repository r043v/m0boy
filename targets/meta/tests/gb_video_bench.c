/* CPU cost per frame of the two ways to hand a Game Boy DMG frame over, on
 * a generated scene that really draws: background tiles, window, sprites,
 * palette and animated VRAM/OAM writes every frame.  Run under
 * `perf stat -e instructions:u` in each mode and subtract `none`:
 *   gb_video_bench none|soft|capture [frames] */
#include "gb_capture.h"
#include "gbl.h"
#include "gbl_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const uint8_t gbl_rom[0x8000];
const uint32_t gbl_rom_size = sizeof gbl_rom;
const gbl_bank_table gbl_tables[2] = {{0, 0, 0, 0}, {0, 0, 0, 0}};
const uint16_t gbl_table_count = 2;

static M0VCapture capture;
static uint8_t staging[1 << 20];
static uint16_t linebuf[160] __attribute__((aligned(4)));
static uint64_t patched, checksum;
static int mode_soft, mode_capture;
static unsigned seed = 7;

static unsigned rnd(unsigned n)
{
    seed = seed * 1664525u + 1013904223u;
    return (unsigned)(((uint64_t)(seed >> 8) * n) >> 24);
}

int gbl_platform_line_check(uint8_t ly, uint32_t sig)
{
    (void)ly; (void)sig;
    return mode_soft;
}
uint16_t *gbl_platform_line_begin(uint8_t ly) { (void)ly; return linebuf; }
void gbl_platform_line_end(uint8_t ly)
{
    (void)ly;
    for (unsigned x = 0; x < 160; x += 16) checksum += linebuf[x];
    memcpy(linebuf, linebuf, sizeof linebuf);
}
void gbl_platform_vblank(void) {}

static int capture_hook(uint8_t ly, uint8_t lcdc, uint8_t win_line, uint8_t cgb)
{
    gb_capture_line(&capture, ly, lcdc, win_line, cgb);
    return mode_capture ? 1 : 0;
}

static void wr(uint16_t a, uint8_t v) { gbl_wr(a, v); }

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: gb_video_bench none|soft|capture [frames]\n"); return 2; }
    const char *how = argv[1];
    const unsigned frames = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 600;
    mode_soft = !strcmp(how, "soft");
    mode_capture = !strcmp(how, "capture");
    if (!mode_soft && !mode_capture && strcmp(how, "none") != 0) { fprintf(stderr, "unknown mode %s\n", how); return 2; }
    if (!gb_capture_init(&capture)) return 2;
    gbl_reset();
    gbl_lcd_palette[0] = 0x9b53; gbl_lcd_palette[1] = 0x4a49;
    gbl_lcd_palette[2] = 0x2985; gbl_lcd_palette[3] = 0x1084;
    gbl_io_wr(0x40, 0xFF); /* LCD on, window map 9C00, window on, tiles 8000, BG map 9800, 8x8, BG+OBJ */
    gbl_io_wr(0x42, 0x18); gbl_io_wr(0x43, 0x08);
    gbl_io_wr(0x47, 0xE4); gbl_io_wr(0x48, 0xE4); gbl_io_wr(0x49, 0xD2);
    gbl_io_wr(0x4A, 0x60); gbl_io_wr(0x4B, 0x88);
    for (unsigned a = 0; a < 0x2000; a++) gbl_vram[a] = (uint8_t)(a * 37u >> 3);
    for (unsigned i = 0; i < 768; i++) {
        gbl_vram[0x1800 + 2 * i] = (uint8_t)(i * 7u);
        gbl_vram[0x1800 + 2 * i + 1] = (uint8_t)((i & 15u) << 4);
    }
    for (unsigned i = 0; i < 40; i++) {
        gbl_oam[i * 4] = (uint8_t)(16 + i * 3 % 144);
        gbl_oam[i * 4 + 1] = (uint8_t)(8 + i * 11 % 160);
        gbl_oam[i * 4 + 2] = (uint8_t)(i & 31);
        gbl_oam[i * 4 + 3] = (uint8_t)(rnd(256) & ~0x20);
    }
    gbl_oam_dirty = 1;
    gbl_video_capture_hook = mode_capture ? capture_hook : NULL;
    for (unsigned f = 0; f < frames; f++) {
        /* animated tiles, tiles' map, sprites and palette */
        for (unsigned i = 0; i < 8; i++)
            for (unsigned b = 0; b < 16; b++) wr((uint16_t)(0x8000 + i * 16 + b), (uint8_t)(f + i + b));
        for (unsigned i = 0; i < 32; i++) wr((uint16_t)(0x9800 + 64 * i + 2 * (f & 31)), (uint8_t)(f + i));
        for (unsigned i = 0; i < 40; i++) wr((uint16_t)(0xFE01 + 4 * i), (uint8_t)(i * 11 + f * 3));
        gbl_io_wr(0x43, (uint8_t)f);
        gbr.cyc += 70224;
        gbl_sync();
        if (mode_capture) {
            for (uint32_t i = 0; i < capture.patches; ++i) patched += capture.patch[i].size;
            if (capture.used && capture.used <= sizeof staging) memcpy(staging, capture.data, capture.used);
            checksum += staging[0];
            m0_vc_reset(&capture);
        }
    }
    gbl_video_capture_hook = NULL;
    printf("%s: %u frames, %llu bytes of video memory per frame, check %llu\n", how, frames,
           (unsigned long long)(patched / (frames ? frames : 1)), (unsigned long long)checksum);
    return 0;
}
