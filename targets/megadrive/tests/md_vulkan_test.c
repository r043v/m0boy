#include "m0_vk.h"
#include "md_capture.h"
#include "md_vdp_spirv.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "failed at line %d\n", __LINE__); exit(1); } } while (0)
#define W 320u
#define H 224u
static unsigned seed = 1;
static unsigned rnd(unsigned n) { seed = seed * 1664525u + 1013904223u; return (unsigned)(((uint64_t)(seed >> 8) * n) >> 24); }
static uint32_t expected[W * H], got[W * H];
static M0VCapture capture;
static MdFull m;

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

static void frame(M0Vk *vk, unsigned n, int mid)
{
    for (unsigned y = 0; y < H; y++) {
        if (mid) {
            if (!rnd(17)) m.vdp_reg[rnd(24)] = (uint16_t)rnd(256);
            if (!rnd(19)) m.vdp_reg[1] |= 0x40;
            if (!rnd(13)) m.vdp_reg[12] = (uint16_t)((m.vdp_reg[12] & 0xfeu) | rnd(2));
            if (!rnd(23)) for (unsigned i = 0; i < 8; i++) {
                const unsigned a = rnd(65536);
                m.vram[a] = (uint8_t)rnd(256);
                md_vram_dirty[a >> 8] = 1;
            }
            if (!rnd(29)) { m.vsram[rnd(80)] = (uint8_t)rnd(256); }
            if (!rnd(31)) { const unsigned i = rnd(64); m.cram[i] = (uint16_t)(rnd(65536) & 0x0eeeu); cram_sync(); }
        }
        MdLineCtx ctx;
        md_full_line_ctx(&m, &ctx);
        md_capture_line(&capture, &m, y, &ctx);
        md_full_render_line(&m, y, expected + y * W);
    }
    CHECK(m0_vk_composite(vk, &capture));
    CHECK(m0_vk_read(vk, got));
    for (unsigned i = 0; i < W * H; i++) if (got[i] != expected[i]) {
        fprintf(stderr, "frame %u: pixel %u,%u is %08x, software %08x\n", n, i % W, i / W, got[i], expected[i]);
        exit(1);
    }
}

int main(void)
{
    M0Vk *vk = m0_vk_open(NULL);
    if (!vk) { fprintf(stderr, "no Vulkan device: skipped\n"); return 77; }
    CHECK(m0_vk_compositor(vk, md_vdp_spirv, sizeof md_vdp_spirv, W, H, MD_CAPTURE_MEMORY, MD_CAPTURE_REG_WORDS));
    CHECK(md_capture_init(&capture, H));
    memset(&m, 0, sizeof m);
    unsigned n = 0;
    for (unsigned round = 0; round < 20; round++) {
        m.vdp_reg[15] = 2;
        for (unsigned i = 0; i < 24; i++) if (i != 15) m.vdp_reg[i] = (uint16_t)rnd(256);
        m.vdp_reg[1] = (uint16_t)(0x40u | rnd(0x80));
        m.vdp_reg[12] = (uint16_t)rnd(256);
        m.vdp_reg[16] = (uint16_t)rnd(256);
        m.vdp_reg[11] = (uint16_t)rnd(256);
        for (unsigned i = 0; i < 65536; i++) m.vram[i] = (uint8_t)rnd(256);
        for (unsigned i = 0; i < 80; i++) m.vsram[i] = (uint8_t)rnd(256);
        for (unsigned i = 0; i < 64; i++) m.cram[i] = (uint16_t)(rnd(65536) & 0x0eeeu);
        cram_sync();
        memset(md_vram_dirty, 1, sizeof md_vram_dirty);
        m.frames = round; /* both fields; rounds with shadow/highlight and interlace mode 2 forced */
        if (round & 2) m.vdp_reg[12] |= 8u;
        if (round % 5 > 2) m.vdp_reg[12] |= 6u;
        frame(vk, n++, round > 0);
    }
    printf("%s: %u Mega Drive frames identical\n", m0_vk_device_name(vk), n);
    m0_vk_close(vk); m0_vc_close(&capture);
    return 0;
}
