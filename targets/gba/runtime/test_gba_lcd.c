#include "gba_core.h"
#include <stdio.h>
#include <stddef.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)

static GbaBus g;
static int put(unsigned offset, unsigned size, uint32_t v)
{
    return gba_access(&g, 0x04000000 + offset, size, A4_WRITE, &v);
}

int main(void)
{
    static const uint8_t bios[16384] = {
        [0x18] = 4, 0xf0, 0x5e, 0xe2 /* subs pc, lr, #4 */
    };
    static const uint8_t cart[16] = {0};
    uint32_t v;
    CHECK(gba_init(&g, bios, sizeof bios, cart, sizeof cart));
    CHECK(g.dispstat == 4 && !g.vcount && !g.pending);
    CHECK(put(4, 4, 0xffffa0ff));
    CHECK(g.dispstat == 0xa038 && !g.vcount);
    /* The flag rises first, the interrupt request two cycles later. */
    gba_lcd_advance(&g, 1006 - g.now);
    CHECK(gba_line_cycle(&g) == 1006 && !g.pending);
    CHECK(gba_access(&g, 0x04000004, 2, 0, &v) && v == 0xa038);
    CHECK(gba_line_cycle(&g) == 1007 && !g.pending && g.dispstat == 0xa03a);
    gba_lcd_advance(&g, 2);
    CHECK(g.pending == 2);
    gba_lcd_advance(&g, 223);
    CHECK(gba_line_cycle(&g) == 0 && g.vcount == 1 && g.dispstat == 0xa038);
    gba_lcd_advance(&g, 159 * 1232 - 1);
    CHECK(g.vcount == 159 && g.pending == 2);
    gba_lcd_advance(&g, 1);
    CHECK(g.vcount == 160 && g.dispstat == 0xa039 && g.pending == 2);
    gba_lcd_advance(&g, 1);
    CHECK(g.dispstat == 0xa03d && g.pending == 2);
    gba_lcd_advance(&g, 1);
    CHECK(g.pending == 3);
    gba_lcd_advance(&g, 1);
    CHECK(g.pending == 7);
    CHECK(gba_access(&g, 0x04000004, 4, 0, &v) && v == 0x00a0a03d);
    CHECK(put(0x203, 1, 255) && g.pending == 7);
    CHECK(put(0x202, 1, 2) && g.pending == 5);
    CHECK(put(0x200, 4, 0x0004ffff) && g.ie == 0x3fff && g.pending == 1);
    CHECK(gba_access(&g, 0x04000200, 4, 0, &v) && v == 0x13fff);
    gba_lcd_advance(&g, 227 * 1232 - 1 - g.now);
    CHECK(g.vcount == 226 && (g.dispstat & 1));
    gba_lcd_advance(&g, 1);
    CHECK(g.vcount == 227 && !(g.dispstat & 1));
    gba_lcd_advance(&g, 1232);
    CHECK(!g.vcount && !gba_line_cycle(&g));
    CHECK(put(0x202, 2, 7) && !g.pending);
    CHECK(put(5, 1, 0) && g.pending == 4);
    CHECK(put(0x202, 2, 4) && put(5, 1, 0) && !g.pending);

    /* A pending request survives masking by IE, IME and CPSR.I. */
    gba_lcd_advance(&g, 1009 - gba_line_cycle(&g));
    CHECK(g.pending == 2);
    CHECK(put(0x200, 2, 0));
    g.cpu.cpsr &= ~A4_I;
    CHECK(gba_step(&g) == A4_NEXT);
    CHECK(put(0x208, 2, 1));
    CHECK(gba_step(&g) == A4_NEXT);
    CHECK(put(0x200, 2, 2));
    g.cpu.cpsr |= A4_I;
    CHECK(gba_step(&g) == A4_NEXT && g.pending == 2);
    gba_lcd_advance(&g, 4); /* the processor hears of a request late */
    g.cpu.cpsr = (g.cpu.cpsr & ~A4_I) | A4_T;
    g.cpu.r[15] = 0x08000000;
    uint32_t old = g.cpu.cpsr;
    CHECK(gba_step(&g) == A4_TRAP && g.cpu.r[15] == 0x18);
    CHECK(g.cpu.r[14] == 0x08000004 && (g.cpu.cpsr & 63) == A4_IRQ);
    CHECK(g.pending == 2 && put(0x202, 2, 2) && !g.pending);
    CHECK(gba_step(&g) == A4_REDIRECT);
    CHECK(g.cpu.cpsr == old && g.cpu.r[15] == 0x08000000);
    CHECK(gba_init(&g, bios, sizeof bios, cart, sizeof cart));
    /* HBlank arrives on the internal cycle of LDR, after both bus accesses. */
    g.cpu.r[15] = g.cpu.r[1] = 0x03000000;
    g.cpu.cpsr = (g.cpu.cpsr & ~A4_I) | A4_T;
    g.iwram[0] = 0x08;
    g.iwram[1] = 0x68; /* ldr r0, [r1] */
    g.dispstat |= 0x10;
    g.ie = 2;
    g.ime = 1;
    gba_lcd_advance(&g, 1006);
    CHECK(gba_step(&g) == A4_NEXT && g.pending == 2 && gba_line_cycle(&g) == 1009);
    CHECK(g.now == 1009 && g.cpu.r[0] == 0x6808);
    /* Accepted four cycles after the edge, dated 1008. */
    for (unsigned at = 1010; at <= 1012; ++at)
        CHECK(gba_step(&g) == A4_NEXT && gba_line_cycle(&g) == at);
    CHECK(gba_step(&g) == A4_TRAP && gba_line_cycle(&g) == 1015);
    CHECK(g.cpu.r[14] == 0x0300000c && g.cpu.r[15] == 0x18);
    CHECK(gba_step(&g) == A4_REDIRECT && gba_line_cycle(&g) == 1018);
    CHECK(g.cpu.r[15] == 0x03000008 && (g.cpu.cpsr & A4_T));

    CHECK(gba_init(&g, bios, sizeof bios, cart, sizeof cart));
    /* Acknowledge before acceptance, then cross the next edge in one span. */
    g.dispstat |= 0x10;
    g.ie = 2;
    g.ime = 1;
    g.cpu.cpsr &= ~A4_I;
    gba_lcd_advance(&g, 1009);
    CHECK(g.irq_high && put(0x202, 2, 2) && !g.irq_high);
    /* Withdrawn at once, the request is still heard for the time it lasted. */
    unsigned heard = 0;
    for (unsigned i = 0; i < 8; ++i) {
        heard += (unsigned)gba_irq_line(&g) << i;
        gba_lcd_advance(&g, 1);
    }
    CHECK(heard == 4 && !(g.attention & GBA_IRQ));
    CHECK(gba_step(&g) == A4_NEXT);
    gba_lcd_advance(&g, 1232 + 1012 - g.now);
    CHECK(gba_line_cycle(&g) == 1012 && gba_step(&g) == A4_TRAP);

    CHECK(gba_init(&g, bios, sizeof bios, cart, sizeof cart));
    /* The DMA request follows the affine step and precedes the IRQ. */
    g.dma[0].control = 0xa000;
    g.dispstat |= 0x10;
    g.io[0x22 / 2] = 5;
    gba_lcd_advance(&g, 1006);
    CHECK(!g.affine[0][0]);
    gba_lcd_advance(&g, 1);
    CHECK(g.affine[0][0] == 5 && !g.dma_waiting && !g.pending);
    gba_lcd_advance(&g, 1);
    CHECK(g.dma_waiting == 1 && g.dma[0].at == 1010 && !g.pending);
    gba_lcd_advance(&g, 1);
    CHECK(g.pending == 2 && g.affine[0][0] == 5);

    static GbaBus skipped;
    for (unsigned blank = 0; blank <= 1; ++blank) {
        CHECK(gba_init(&g, bios, sizeof bios, cart, sizeof cart));
        CHECK(put(0, 2, 0x0403 | (blank << 7)));
        CHECK(put(4, 2, 0x10));
        CHECK(put(0x22, 2, 256) && put(0x26, 2, 0xffff));
        CHECK(put(0x32, 2, 0xfffd) && put(0x36, 2, 7));
        CHECK(put(0x2c, 4, 200));
        g.vram[0] = 42;
        g.pixels[0][0] = 0x1234;
        memcpy(&skipped, &g, sizeof g);
        skipped.skip_pixels = 1;
        for (unsigned y = 0; y < GBA_LINES; ++y) {
            unsigned cycles = y * GBA_LINE + GBA_HBLANK - g.now;
            gba_lcd_advance(&g, cycles);
            gba_lcd_advance(&skipped, cycles);
            int n = y < 160 ? (int)y + 1 : 0; /* Reload at VBlank. */
            CHECK(g.affine[0][0] == 256 * n && g.affine[0][1] == 200 - n);
            CHECK(g.affine[1][0] == -3 * n && g.affine[1][1] == 7 * n);
            CHECK(gba_step(&g) == gba_step(&skipped));
            gba_audio_sync(&g);
            gba_audio_sync(&skipped);
            /* All machine state precedes the framebuffer and skip flag. */
            CHECK(!memcmp(&g, &skipped, offsetof(GbaBus, pixels)));
        }
        CHECK(g.pixels[0][0] == (blank ? 0x7fff : 42));
        CHECK(skipped.pixels[0][0] == 0x1234);
    }
    CHECK(gba_init(&g, bios, sizeof bios, cart, sizeof cart));
    for (unsigned i = 0; i < 280897; ++i) gba_lcd_advance(&g, 1);
    CHECK(!g.vcount && gba_line_cycle(&g) == 1 && !g.pending && g.dispstat == 4);
    return 0;
}
