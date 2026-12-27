#include "gba_aot_code.h"
#undef CHECK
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
static void pass(void);
/* Rebuild the PPU inputs from the capture alone. Keep memory between frames. */
static GbaBus replay;
static uint8_t memory[GBA_CAPTURE_MEMORY];

static int compare_frame(const M0VCapture *c)
{
    CHECK(c && !c->failed && !c->first && c->end == 160);
    unsigned p = 0, large = 0;
    for (unsigned y = 0; y < 160; ++y) {
        unsigned next = 0;
        while (p < c->patches && c->patch[p].line == y) {
            M0VcPatch a = c->patch[p++];
            CHECK(a.dst + a.size <= sizeof memory && a.src + a.size <= c->used);
            memcpy(memory + a.dst, c->data + a.src, a.size);
            /* Count distinct 1 KiB blocks touched by the sorted spans. */
            unsigned start = a.dst >> 10, end = (a.dst + a.size + 1023) >> 10;
            if (start < next) start = next;
            large += end - start;
            next = end;
        }
        memcpy(replay.vram, memory + GBA_CAPTURE_VRAM, sizeof replay.vram);
        memcpy(replay.palette, memory + GBA_CAPTURE_PALETTE, sizeof replay.palette);
        memcpy(replay.oam, memory + GBA_CAPTURE_OAM, sizeof replay.oam);
        const uint32_t *r = c->regs + y * c->reg_words;
        replay.vcount = y;
        replay.dispcnt = r[GBA_REG_DISPCNT];
        replay.green_swap = r[GBA_REG_GREEN_SWAP];
        for (unsigned i = 0; i < 4; ++i) {
            replay.io[4 + i] = r[GBA_REG_BGCNT + i];
            replay.affine[i / 2][i % 2] = (int32_t)r[GBA_REG_ORIGIN + i];
        }
        for (unsigned i = 0; i < 8; ++i) {
            replay.io[8 + i] = r[GBA_REG_HOFS + i];
            replay.io[16 + i % 4 + 8 * (i / 4)] = r[GBA_REG_AFFINE + i];
        }
        for (unsigned i = 0; i < 2; ++i) {
            replay.mosaic_line[i] = r[GBA_REG_MOSAIC_LINE_BG + i];
            replay.window_on[i] = r[GBA_REG_WINDOW_ON0 + i];
            replay.io[32 + i] = r[GBA_REG_WIN0H + i];
            replay.io[36 + i] = r[GBA_REG_WININ + i];
        }
        replay.io[38] = r[GBA_REG_MOSAIC];
        for (unsigned i = 0; i < 3; ++i) replay.io[40 + i] = r[GBA_REG_BLDCNT + i];
        gba_draw_line(&replay);
        for (unsigned x = 0; x < 240; ++x)
            if (replay.pixels[y][x] != g.pixels[y][x]) {
                fprintf(stderr, "line %u pixel %u: %x != %x\n", y, x,
                        replay.pixels[y][x], g.pixels[y][x]);
                return 1;
            }
    }
    CHECK(p == c->patches);
    printf("256B: %u blocks, %u bytes, %u spans; 1KiB: %u blocks, %u bytes\n",
           c->used / 256, c->used, p, large, large * 1024);
    return 0;
}

static int frames(void)
{
    pass();
    m0_vc_invalidate(&capture);
    for (unsigned i = 0; i < sizeof g.vram; ++i) g.vram[i] = (uint8_t)(i % 7);
    for (unsigned i = 0; i < sizeof g.palette; ++i) g.palette[i] = (uint8_t)i;
    gba_capture_attach(&capture);
    g.dma[0].read = 0x03000000;
    g.dma[0].write = 0x03000004;
    g.dma[0].left = 1;
    g.dma[0].control = 0x9000;
    for (unsigned frame = 0; frame < 2; ++frame) {
        for (unsigned y = 0; y < 160; ++y) {
            unsigned at = frame * GBA_FRAME + y * GBA_LINE + GBA_HBLANK;
            gba_lcd_advance(&g, at - 1 - g.now);
            g.dispcnt = y == 80 ? 128 : 0x404 | ((y & 1) << 4);
            g.green_swap = y & 1;
            if (y % 3 == 1) g.dispcnt |= 0x1000;
            if (y % 3 == 2) g.dispcnt = 0x403;
            g.io[0x50 / 2] = (y & 4) ? 0x84 : 0;
            g.io[0x54 / 2] = y % 16;
            g.io[0x20 / 2] = 256;
            g.affine[0][0] = (y % 5) * 256;
            gba_draw_line(&g);
            gba_lcd_advance(&g, 1);
            value = 1 + frame * 160 + y;
            CHECK(gba_memory(&g, 0x05000000, 2, A4_WRITE, &value));
            if (!frame) {
                CHECK(gba_memory(&g, 0x06000000 + 4 * y, 2, A4_WRITE, &value));
                CHECK(gba_memory(&g, 0x07000000 + 4 * y, 2, A4_WRITE, &value));
            }
        }
        CHECK(!gba_capture_take());
        gba_lcd_advance(&g, frame * GBA_FRAME + 160 * GBA_LINE - g.now);
        CHECK(!g.dma_waiting && !compare_frame(gba_capture_take()));
        if (!frame) {
            gba_lcd_advance(&g, 1);
            CHECK(g.dma_waiting == 1);
            gba_lcd_advance(&g, 2);
            gba_events(&g);
            CHECK(!(g.dma[0].control & 0x8000));
        }
    }
    gba_capture_detach();

    /* One 65536-word DMA between fixed EWRAM addresses spans three VBlanks. */
    pass();
    m0_vc_invalidate(&capture);
    gba_capture_attach(&capture);
    g.dma[3].read = 0x02000000;
    g.dma[3].write = 0x02000004;
    g.dma[3].control = 0x8540;
    g.dma_pending = 8;
    gba_events(&g);
    CHECK(g.frames == 3);
    for (unsigned i = 0; i < 3; ++i) {
        M0VCapture *c = gba_capture_take();
        CHECK(c && c->end == 160 && !c->first && !c->failed);
        CHECK(c->used == (i ? 0 : GBA_CAPTURE_MEMORY));
    }
    CHECK(!gba_capture_take());
    gba_capture_detach();
    return 0;
}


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

static int check_offsets(void)
{
    M0VCapture c;
    static uint8_t bytes[96 * 1024];
    uint8_t marks[sizeof bytes / M0_VC_BLOCK];
    CHECK(m0_vc_init(&c, 8, 1, sizeof bytes));
    for (unsigned round = 0; round < 2; ++round) {
        m0_vc_invalidate(&c);
        CHECK(!c.filter_first_region);
        c.filter_first_region = M0_VC_OFFSETS;
        memset(bytes, round + 1, sizeof bytes);
        for (unsigned y = 0; y < 5; ++y) {
            if (y == 1) memset(bytes, 7, sizeof bytes);
            if (y == 3) bytes[sizeof bytes - 1] = round + 1;
            memset(marks, 1, sizeof marks);
            m0_vc_line(&c, y);
            m0_vc_dirty(&c, y, 0, bytes, sizeof bytes, marks);
            m0_vc_line_done(&c);
            CHECK(!c.failed && c.patches == 1u + (y >= 1) + (y >= 3));
            if (y == 1) {
                CHECK(c.used == 2 * sizeof bytes);
                /* Force relocation even when realloc grew in place. */
                uint8_t *moved = malloc(c.capacity);
                CHECK(moved);
                memcpy(moved, c.data, c.used);
                free(c.data);
                c.data = moved;
            }
        }
        CHECK(c.patch[2].dst == sizeof bytes - M0_VC_BLOCK &&
              c.patch[2].size == M0_VC_BLOCK && c.data[c.used - 1] == round + 1);
    }
    m0_vc_close(&c);
    return 0;
}

int main(void)
{
    CHECK(!check_offsets());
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

    /* The inline AOT Thumb store and HLE CpuSet both reach video memory. */
    pass();
    clear_dirty();
    g.cpu.cpsr |= A4_T;
    g.cpu.r[0] = 0x4321;
    g.cpu.r[1] = 0x07000200;
    CHECK(gba_thumb_word(&g.cpu, 0x03000000, T4_STRH, 0, 1, 0) == A4_NEXT);
    CHECK(gba_oam_dirty[2] && g.oam[512] == 0x21);
    g.iwram[0] = 0xaa;
    g.cpu.r[0] = 0x03000000;
    g.cpu.r[1] = 0x06000300;
    g.cpu.r[2] = 1;
    CHECK(gba_bios_swi(&g, &g.cpu, 0x0b, 0x03000000));
    CHECK(gba_vram_dirty[3] && g.vram[768] == 0xaa);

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
    /* The capture sees both origins before the LCD advances them. */
    pass();
    m0_vc_reset(&capture);
    gba_capture_attach(&capture);
    g.io[0x22 / 2] = 2;
    g.io[0x36 / 2] = 3;
    gba_lcd_advance(&g, GBA_LINE + GBA_HBLANK);
    gba_capture_detach();
    CHECK(capture.end == 2);
    CHECK(capture.regs[capture.reg_words + GBA_REG_ORIGIN] == 2);
    CHECK(capture.regs[capture.reg_words + GBA_REG_ORIGIN + 3] == 3);
    CHECK(g.affine[0][0] == 4 && g.affine[1][1] == 6);
    CHECK(!frames());

    /* Force repeated growth, retaining every version of every block. */
    m0_vc_invalidate(&capture);
    for (unsigned y = 0; y < 160; ++y) {
        memset(gba_vram_dirty, 1, sizeof gba_vram_dirty);
        memset(gba_palette_dirty, 1, sizeof gba_palette_dirty);
        memset(gba_oam_dirty, 1, sizeof gba_oam_dirty);
        g.vram[0] = (uint8_t)y;
        gba_capture_line(&capture, &g, y);
    }
    CHECK(!capture.failed && capture.used == 160 * GBA_CAPTURE_MEMORY);
    for (unsigned y = 0; y < 160; ++y)
        CHECK(capture.data[y * GBA_CAPTURE_MEMORY] == y);
    m0_vc_close(&capture);
    printf("gba capture: dirty marks, one patch per changed block\n");
    return 0;
}
