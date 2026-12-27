/* Bus writers mark the 256-byte video memory blocks the GPU capture sends:
 * palette/VRAM/OAM sizes, mirrors, holes, DMA, a palette changed on every
 * line and two writes into one block between two captures. */
#include "gba_capture.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)

static GbaBus g;
static M0VCapture capture;
static uint32_t value;

static void pass(void)
{
    static uint8_t rom[16];
    if (!gba_init(&g, NULL, 0, rom, sizeof rom)) exit(1);
}

static void clear_dirty(void)
{
    memset(gba_vram_dirty, 0, sizeof gba_vram_dirty);
    memset(gba_palette_dirty, 0, sizeof gba_palette_dirty);
    memset(gba_oam_dirty, 0, sizeof gba_oam_dirty);
}

static int any_dirty(void)
{
    for (unsigned i = 0; i < sizeof gba_vram_dirty; i++) if (gba_vram_dirty[i]) return 1;
    for (unsigned i = 0; i < sizeof gba_palette_dirty; i++) if (gba_palette_dirty[i]) return 1;
    for (unsigned i = 0; i < sizeof gba_oam_dirty; i++) if (gba_oam_dirty[i]) return 1;
    return 0;
}

int main(void)
{
    pass();
    for (unsigned i = 0; i < sizeof gba_vram_dirty; i++) CHECK(gba_vram_dirty[i] == 1);
    for (unsigned i = 0; i < sizeof gba_palette_dirty; i++) CHECK(gba_palette_dirty[i] == 1);
    for (unsigned i = 0; i < sizeof gba_oam_dirty; i++) CHECK(gba_oam_dirty[i] == 1);

    /* A byte to the palette doubles into the pair and marks one block. */
    clear_dirty();
    value = 0x5a;
    CHECK(gba_access(&g, 0x05000123, 1, A4_WRITE, &value));
    CHECK(g.palette[0x122] == 0x5a && g.palette[0x123] == 0x5a);
    CHECK(gba_palette_dirty[1] == 1 && gba_palette_dirty[0] == 0 && gba_palette_dirty[2] == 0 &&
          gba_palette_dirty[3] == 0);
    for (unsigned i = 0; i < sizeof gba_vram_dirty; i++) CHECK(!gba_vram_dirty[i]);
    for (unsigned i = 0; i < sizeof gba_oam_dirty; i++) CHECK(!gba_oam_dirty[i]);

    /* A byte to the background VRAM doubles into the pair and marks a block. */
    clear_dirty();
    value = 0xa5;
    CHECK(gba_access(&g, 0x06000123, 1, A4_WRITE, &value));
    CHECK(g.vram[0x122] == 0xa5 && g.vram[0x123] == 0xa5);
    CHECK(gba_vram_dirty[1] == 1);
    clear_dirty();
    for (unsigned i = 0; i < sizeof gba_vram_dirty; i++) CHECK(!gba_vram_dirty[i]);

    /* Sprite bytes are dropped by the hardware model, so nothing is marked. */
    clear_dirty();
    g.oam[5] = 0x11;
    value = 0x22;
    CHECK(gba_access(&g, 0x07000005, 1, A4_WRITE, &value));
    CHECK(g.oam[5] == 0x11 && !any_dirty());

    /* The bitmap-mode hole has no storage; a write there marks nothing. */
    g.dispcnt = 3;
    clear_dirty();
    value = 0x33;
    CHECK(gba_access(&g, 0x06018000, 1, A4_WRITE, &value));
    CHECK(gba_access(&g, 0x06018000, 2, A4_WRITE, &value));
    CHECK(!any_dirty());

    /* A VRAM mirror still marks the physical block. */
    clear_dirty();
    value = 0x11223344u;
    CHECK(gba_access(&g, 0x06030000, 4, A4_WRITE, &value));
    CHECK(g.vram[0x10000] == 0x44 && g.vram[0x10003] == 0x11);
    CHECK(gba_vram_dirty[0x100] == 1);

    /* DMA channel 3 copies through the bus and marks the destination. */
    pass();
    for (unsigned i = 0; i < 16; i++) g.iwram[i] = (uint8_t)(0x40 + i);
    clear_dirty();
    g.dma[3].read = 0x03000000;
    g.dma[3].write = 0x06000400;
    g.dma[3].left = g.dma[3].count = 4;
    g.dma[3].control = 0x8400; /* enable, 32-bit, immediate */
    g.dma_pending = 8;
    gba_events(&g);
    CHECK(g.vram[0x400] == 0x40 && g.vram[0x40f] == 0x4f);
    CHECK(gba_vram_dirty[4] == 1);

    /* Two writes into one block between two captures give one patch. */
    pass();
    CHECK(gba_capture_init(&capture));
    gba_capture_line(&capture, &g, 0); /* the initial full memory */
    m0_vc_reset(&capture);
    clear_dirty();
    value = 0x12;
    CHECK(gba_access(&g, 0x05000000, 1, A4_WRITE, &value));
    value = 0x34;
    CHECK(gba_access(&g, 0x050000fe, 1, A4_WRITE, &value));
    CHECK(gba_palette_dirty[0] == 1);
    gba_capture_line(&capture, &g, 0);
    CHECK(capture.patches == 1);
    CHECK(capture.patch[0].line == 0 && capture.patch[0].dst == GBA_CAPTURE_PALETTE &&
          capture.patch[0].size == 256);
    CHECK(capture.data[capture.patch[0].src + 0] == 0x12);
    CHECK(capture.data[capture.patch[0].src + 1] == 0x12);
    CHECK(capture.data[capture.patch[0].src + 254] == 0x34);
    CHECK(capture.data[capture.patch[0].src + 255] == 0x34);
    CHECK(gba_palette_dirty[0] == 0);
    m0_vc_reset(&capture);

    /* A palette changed on every line gives one patch per line, in order. */
    for (unsigned y = 0; y < GBA_CAPTURE_HEIGHT; y++) {
        clear_dirty();
        value = (uint16_t)(y * 257u);
        CHECK(gba_access(&g, 0x05000000 + 2u * (y % 512u), 2, A4_WRITE, &value));
        gba_capture_line(&capture, &g, y);
    }
    CHECK(capture.patches == GBA_CAPTURE_HEIGHT);
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < capture.patches; i++) {
        CHECK(capture.patch[i].line == i);
        CHECK(capture.patch[i].dst >= GBA_CAPTURE_PALETTE &&
              capture.patch[i].dst < GBA_CAPTURE_PALETTE + 1024u);
        CHECK(capture.patch[i].size == 256);
        bytes += capture.patch[i].size;
    }
    CHECK(bytes == 256u * GBA_CAPTURE_HEIGHT);
    m0_vc_close(&capture);
    printf("gba capture: dirty marks, one patch per changed block\n");
    return 0;
}
