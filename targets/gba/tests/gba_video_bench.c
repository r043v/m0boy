/* CPU cost per frame of the software GBA renderer against the GPU
 * compositor's line capture, on a generated mode-0 scene that really draws:
 * four tile backgrounds, 128 sprites, windows, blending, mosaic, animated
 * tiles and palette, scrolling and mid-frame register writes.  Run under
 * `perf stat -e instructions:u` in each mode and subtract `none` (the same
 * line-start state with pixels thrown away):
 *   gba_video_bench none|soft|capture [frames] */
#include "gba_capture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static GbaBus machine;
static M0VCapture capture;
static uint64_t patched, checksum;
#ifdef GBA_PPU_ACTIVE_LIST
void gba_ppu_oam_changed(void);
#endif
#ifdef GBA_PPU_TILE_CACHE
void gba_ppu_vram_changed(uint32_t offset, unsigned size);
void gba_ppu_palette_changed(uint32_t offset, unsigned size);
#endif

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: gba_video_bench none|soft|capture [frames]\n");
        return 2;
    }
    const char *how = argv[1];
    const unsigned frames = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 600;
    if (strcmp(how, "none") && strcmp(how, "soft") && strcmp(how, "capture")) {
        fprintf(stderr, "unknown mode %s\n", how);
        return 2;
    }
    memset(&machine, 0, sizeof machine);
    machine.dispcnt = 0x1f40; /* mode 0, BG0..BG3 and OBJ, windows on */
    machine.green_swap = 0;
    machine.io[0x08 / 2] = 0x0000;
    machine.io[0x0a / 2] = 0x0401;
    machine.io[0x0c / 2] = 0x0802;
    machine.io[0x0e / 2] = 0x0c03;
    machine.io[0x10 / 2] = 0;
    machine.io[0x12 / 2] = 0;
    machine.io[0x14 / 2] = 0;
    machine.io[0x16 / 2] = 0;
    machine.io[0x18 / 2] = 0;
    machine.io[0x1a / 2] = 0;
    machine.io[0x1c / 2] = 0;
    machine.io[0x1e / 2] = 0;
    machine.io[0x4c / 2] = 0x0011; /* BG mosaic 1, OBJ mosaic 1 */
    machine.io[0x48 / 2] = 0x3f1f;
    machine.io[0x4a / 2] = 0x2a3f;
    machine.io[0x40 / 2] = 0x2030;
    machine.io[0x42 / 2] = 0x7080;
    machine.io[0x50 / 2] = 0x3f40; /* alpha blend, all targets */
    machine.io[0x52 / 2] = 0x0810;
    machine.io[0x54 / 2] = 0x0006;
    for (unsigned i = 0; i < sizeof machine.vram; i++)
        machine.vram[i] = (uint8_t)(i * 37u + (i >> 8) * 13u);
    for (unsigned i = 0; i < sizeof machine.palette; i += 2) {
        const unsigned c = (i * 29u) & 0x7fff;
        machine.palette[i] = (uint8_t)c;
        machine.palette[i + 1] = (uint8_t)(c >> 8);
    }
    /* 128 sprites spread over the screen: affine, normal, semi and window. */
    for (unsigned n = 0; n < 128; n++) {
        const unsigned o = 8 * n;
        const unsigned kind = n % 4 == 3 ? 2 : n % 3 == 0 ? 1 : 0;
        const unsigned shape = n % 3 == 0 ? 1 : 0;
        const unsigned size = n % 4;
        const unsigned a0 = (n * 5) & 255 | (0x100 | 0x200) * ((n & 1) == 0 ? 0 : 1) |
                            (kind << 10) | ((n & 8) ? 0x1000 : 0) |
                            ((n & 16) ? 0x2000 : 0) | (shape << 14);
        const unsigned a1 = ((n * 7) & 511) | (size << 14) | ((n & 3) ? 0x1000 : 0) |
                            ((n & 4) ? 0x2000 : 0);
        const unsigned a2 = (n * 11) & 1023 | ((n % 4) << 10) | ((n % 8) << 12);
        machine.oam[o + 0] = (uint8_t)a0;
        machine.oam[o + 1] = (uint8_t)(a0 >> 8);
        machine.oam[o + 2] = (uint8_t)a1;
        machine.oam[o + 3] = (uint8_t)(a1 >> 8);
        machine.oam[o + 4] = (uint8_t)a2;
        machine.oam[o + 5] = (uint8_t)(a2 >> 8);
        machine.oam[o + 6] = (uint8_t)(n * 13);
        machine.oam[o + 7] = (uint8_t)(n * 7);
    }
    for (unsigned i = 0; i < 32; i++) {
        const unsigned m = 32 * i;
        const unsigned pa = 256 + (i % 3) * 32;
        const unsigned pb = (i & 1) ? (unsigned)(-16) & 0xffff : 16;
        const unsigned pc = (i & 2) ? (unsigned)(-8) & 0xffff : 8;
        const unsigned pd = 256 - (i % 3) * 16;
        machine.oam[m + 6] = (uint8_t)pa;
        machine.oam[m + 7] = (uint8_t)(pa >> 8);
        machine.oam[m + 14] = (uint8_t)pb;
        machine.oam[m + 15] = (uint8_t)(pb >> 8);
        machine.oam[m + 22] = (uint8_t)pc;
        machine.oam[m + 23] = (uint8_t)(pc >> 8);
        machine.oam[m + 30] = (uint8_t)pd;
        machine.oam[m + 31] = (uint8_t)(pd >> 8);
    }
    memset(gba_vram_dirty, 1, sizeof gba_vram_dirty);
    memset(gba_palette_dirty, 1, sizeof gba_palette_dirty);
    memset(gba_oam_dirty, 1, sizeof gba_oam_dirty);
    if (!gba_capture_init(&capture)) return 2;
    if (!strcmp(how, "capture")) gba_capture_attach(&capture);

    for (unsigned f = 0; f < frames; f++) {
        /* animate a tile row, the palette, scrolling and the mosaic line */
        const unsigned tile = (0x200u + (f & 15u)) * 32u;
        for (unsigned b = 0; b < 32; b++) {
            machine.vram[(tile + b) & 0xffffu] = (uint8_t)(f + b * 5);
            gba_vram_dirty[((tile + b) & 0xffffu) >> 8] = 1;
#ifdef GBA_PPU_TILE_CACHE
            gba_ppu_vram_changed((tile + b) & 0xffffu, 1);
#endif
        }
        for (unsigned i = 0; i < 16; i++) {
            const unsigned p = (0x200u + (f & 7u) * 16u + i) * 2u;
            machine.palette[p] = (uint8_t)(f + i * 31);
            gba_palette_dirty[p >> 8] = 1;
#ifdef GBA_PPU_TILE_CACHE
            gba_ppu_palette_changed(p, 1);
#endif
        }
        machine.oam[0] = (uint8_t)(f * 3);
        gba_oam_dirty[0] = 1;
#ifdef GBA_PPU_ACTIVE_LIST
        gba_ppu_oam_changed();
#endif
        machine.io[0x10 / 2] = (uint16_t)(f & 511);
        machine.io[0x12 / 2] = (uint16_t)((f * 3) & 511);
        machine.io[0x18 / 2] = (uint16_t)((f * 2) & 511);
        machine.io[0x4c / 2] = (uint16_t)(0x0011 + ((f & 3) << 4));
        machine.affine[0][0] = (int32_t)(f * 256);
        machine.affine[0][1] = 0;
        machine.affine[1][0] = 0;
        machine.affine[1][1] = 0;
        for (unsigned y = 0; y < GBA_CAPTURE_HEIGHT; y++) {
            machine.vcount = (uint16_t)y;
            gba_line_start(&machine);
            if ((y & 31) == 0) {
                const unsigned p = (1u + (f + y) % 255u) * 2u;
                machine.palette[p] = (uint8_t)(f + y);
                gba_palette_dirty[p >> 8] = 1;
#ifdef GBA_PPU_TILE_CACHE
                gba_ppu_palette_changed(p, 1);
#endif
                machine.io[0x12 / 2] = (uint16_t)((f * 3 + y) & 511);
            }
            if (!strcmp(how, "soft")) {
                gba_visible_hblank(&machine);
                checksum += machine.pixels[y][0] + machine.pixels[y][120] + machine.pixels[y][239];
            } else if (!strcmp(how, "capture")) {
                gba_visible_hblank(&machine);
                checksum += capture.patches;
            }
        }
        if (!strcmp(how, "capture")) {
            for (uint32_t i = 0; i < capture.patches; ++i) patched += capture.patch[i].size;
            m0_vc_reset(&capture);
        }
    }
    if (!strcmp(how, "capture")) gba_capture_detach();
    printf("%s: %u frames, %llu bytes of video memory per frame, check %llu\n", how, frames,
           (unsigned long long)(patched / (frames ? frames : 1)), (unsigned long long)checksum);
    return 0;
}
