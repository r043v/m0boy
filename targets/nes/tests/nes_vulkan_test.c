/* NES 2C02 compositor against the software reference renderer: random CHR,
 * nametables, palette, OAM and registers, scrolling, sprite sizes and
 * flips, priority, left-column masks, mid-frame register and memory writes,
 * and CHR-RAM writes.  Pixels read back from Vulkan must equal the
 * reference renderer at the pixel level.  Returns 77 (skipped) without a
 * Vulkan device. */
#include "m0_vk.h"
#include "nes_capture.h"
#include "nes_ppu_spirv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { fprintf(stderr, "failed at line %d\n", __LINE__); exit(1); } } while (0)

static unsigned seed = 1;
static unsigned rnd(unsigned n)
{
    seed = seed * 1664525u + 1013904223u;
    return (unsigned)(((uint64_t)(seed >> 8) * n) >> 24);
}

static uint32_t expected[256 * 240], got[256 * 240];
static M0VCapture capture;
static unsigned row_fx;

static uint32_t argb565(uint16_t c)
{
    return 0xff000000u | ((uint32_t)(c & 0xf800u) << 8) | ((uint32_t)(c & 0x07e0u) << 5) |
           ((uint32_t)(c & 0x001fu) << 3);
}

static void on_row(void *host, unsigned line, const uint16_t *pixels)
{
    (void)host;
    if (line < 240)
        for (unsigned x = 0; x < 256; x++)
            expected[line * 256 + x] = argb565(pixels[x + row_fx]);
}

static void mark_all(void)
{
    memset(nes_video_nt_dirty, 1, sizeof nes_video_nt_dirty);
    memset(nes_chr_dirty, 1, sizeof nes_chr_dirty);
}

static void frame(M0Vk *vk, unsigned n, int mid_frame)
{
    nes_ppu_t *ppu = &machine.ppu;
    for (unsigned y = 0; y < 240; y++) {
        if (mid_frame) {
            if (!rnd(31)) { /* a mapper switching the pattern bank mid frame */
                static uint8_t bank[8192];
                static const uint8_t *first;
                if (!first) {
                    first = ppu->chr;
                    for (unsigned i = 0; i < sizeof bank; i++) bank[i] = (uint8_t)rnd(256);
                }
                nes_ppu_set_chr(ppu, ppu->chr == bank ? first : bank);
            }
            if (!rnd(19)) {
                nes_ppu_write(ppu, 0, (uint8_t)rnd(256));
                nes_ppu_write(ppu, 1, (uint8_t)rnd(256));
            }
            if (!rnd(17)) {
                nes_ppu_write(ppu, 5, (uint8_t)rnd(256));
                nes_ppu_write(ppu, 5, (uint8_t)rnd(256));
            }
            if (!rnd(23))
                nes_ppu_write(ppu, 4, (uint8_t)rnd(256));
            if (!rnd(29)) {
                const uint16_t at = (uint16_t)rnd(0x4000);
                nes_ppu_write(ppu, 6, (uint8_t)(at >> 8));
                nes_ppu_write(ppu, 6, (uint8_t)at);
                for (unsigned i = 0; i < 4; i++) nes_ppu_write(ppu, 7, (uint8_t)rnd(256));
            }
            if (!rnd(37)) {
                nes_ppu_write(ppu, 6, 0x3f);
                nes_ppu_write(ppu, 6, (uint8_t)rnd(32));
                nes_ppu_write(ppu, 7, (uint8_t)rnd(64));
            }
        }
        row_fx = ppu->x;
        nes_capture_line(&capture, ppu, y);
        CHECK(nes_ppu_line(ppu, y) == 0);
    }
    CHECK(m0_vk_composite(vk, &capture));
    CHECK(m0_vk_read(vk, got));
    for (unsigned i = 0; i < 256 * 240; i++)
        if (got[i] != expected[i]) {
            fprintf(stderr, "frame %u: pixel %u,%u is %08x, the software renderer says %08x\n", n,
                    i % 256, i / 256, got[i], expected[i]);
            exit(1);
        }
}

int main(void)
{
    M0Vk *vk = m0_vk_open(NULL);
    if (!vk) {
        fprintf(stderr, "no Vulkan device: skipped\n");
        return 77;
    }
    CHECK(m0_vk_compositor(vk, nes_ppu_spirv, sizeof nes_ppu_spirv, 256, 240, NES_CAPTURE_MEMORY,
                           NES_CAPTURE_REG_WORDS));
    CHECK(nes_capture_init(&capture));

    static uint8_t prg[16384], chr[8192];
    for (unsigned i = 0; i < sizeof prg; i++) prg[i] = (uint8_t)rnd(256);
    prg[0x3ffc] = 0x00; prg[0x3ffd] = 0x80;
    for (unsigned i = 0; i < sizeof chr; i++) chr[i] = (uint8_t)(rnd(4) ? rnd(256) : 0);
    nes_init(prg, sizeof prg, chr, sizeof chr, 1);
    machine.row = on_row;
    machine.ppu.skip = 0;

    unsigned n = 0;
    for (unsigned round = 0; round < 24; round++) {
        machine.ppu.vertical_mirror = round & 3u; /* horizontal, vertical, either single screen */
        nes_ppu_write(&machine.ppu, 0, 0);
        nes_ppu_write(&machine.ppu, 6, 0x20);
        nes_ppu_write(&machine.ppu, 6, 0x00);
        for (unsigned i = 0; i < 2048; i++) nes_ppu_write(&machine.ppu, 7, (uint8_t)rnd(256));
        nes_ppu_write(&machine.ppu, 6, 0x3f);
        nes_ppu_write(&machine.ppu, 6, 0x00);
        for (unsigned i = 0; i < 32; i++) nes_ppu_write(&machine.ppu, 7, (uint8_t)rnd(64));
        nes_ppu_write(&machine.ppu, 3, 0);
        for (unsigned i = 0; i < 256; i++) nes_ppu_write(&machine.ppu, 4, (uint8_t)rnd(256));
        nes_ppu_write(&machine.ppu, 0, (uint8_t)(rnd(256) & ~0x04u));
        nes_ppu_write(&machine.ppu, 1, (uint8_t)(rnd(256) | (rnd(2) ? 0x18 : 0)));
        nes_ppu_write(&machine.ppu, 5, (uint8_t)rnd(256));
        nes_ppu_write(&machine.ppu, 5, (uint8_t)rnd(256));
        nes_ppu_write(&machine.ppu, 6, (uint8_t)rnd(64));
        nes_ppu_write(&machine.ppu, 6, (uint8_t)rnd(256));
        machine.ppu.status &= (uint8_t)~0x40u;
        frame(vk, n++, round > 0);
    }

    memset(machine.chr_ram, 0, sizeof machine.chr_ram);
    machine.ppu.chr = machine.chr_ram;
    machine.ppu.chr_writable = 1;
    nes_ppu_reset(&machine.ppu);
    mark_all();
    m0_vc_invalidate(&capture);
    for (unsigned round = 0; round < 8; round++) {
        nes_ppu_write(&machine.ppu, 1, 0x1eu);
        for (unsigned y = 0; y < 240; y++) {
            if (!rnd(7)) {
                const uint16_t at = (uint16_t)rnd(0x2000);
                nes_ppu_write(&machine.ppu, 6, (uint8_t)(at >> 8));
                nes_ppu_write(&machine.ppu, 6, (uint8_t)at);
                for (unsigned i = 0; i < 8; i++) nes_ppu_write(&machine.ppu, 7, (uint8_t)rnd(256));
            }
            row_fx = machine.ppu.x;
            nes_capture_line(&capture, &machine.ppu, y);
            CHECK(nes_ppu_line(&machine.ppu, y) == 0);
        }
        CHECK(m0_vk_composite(vk, &capture));
        CHECK(m0_vk_read(vk, got));
        for (unsigned i = 0; i < 256 * 240; i++)
            if (got[i] != expected[i]) {
                fprintf(stderr, "CHR-RAM frame %u: pixel %u,%u is %08x, the software renderer says %08x\n",
                        round, i % 256, i / 256, got[i], expected[i]);
                exit(1);
            }
        n++;
    }
    printf("%s: %u NES frames identical\n", m0_vk_device_name(vk), n);
    m0_vk_close(vk);
    m0_vc_close(&capture);
    return 0;
}
