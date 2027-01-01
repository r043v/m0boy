#include "snes_capture.h"

#include <string.h>

#if !defined(SNES_VIDEO_CAPTURE)
#error "snes_capture needs the runtime built with SNES_VIDEO_CAPTURE=1"
#endif

static M0VCapture *active;

int snes_capture_init(M0VCapture *capture)
{
    return m0_vc_init(capture, 224, SNES_CAPTURE_REG_WORDS, SNES_CAPTURE_MEMORY);
}

static void pack4(uint32_t *out, const uint8_t *src, unsigned n)
{
    for (unsigned i = 0; i < (n + 3u) / 4u; i++) {
        uint32_t w = 0;
        for (unsigned k = 0; k < 4u && i * 4u + k < n; k++) w |= (uint32_t)src[i * 4u + k] << (8u * k);
        out[i] = w;
    }
}

void snes_capture_line(M0VCapture *capture, const snes_t *m, unsigned y)
{
    uint32_t *regs = m0_vc_line(capture, y);
    pack4(regs, m->ppu_regs, 0x40u);
    for (unsigned i = 0; i < 8; i++) regs[16 + i] = m->scroll[i];
    pack4(regs + 24, m->m7, 12);
    regs[27] = m->m7_hofs;
    regs[28] = m->m7_vofs;
    regs[29] = m->fixed_color;
    regs[30] = m->s9x_idle_skip ? 1u : 0u;
    regs[31] = m->mosaic_top;
    m0_vc_dirty(capture, y, SNES_CAPTURE_VRAM, m->vram, sizeof m->vram, snes_vram_dirty);
    m0_vc_dirty(capture, y, SNES_CAPTURE_CGRAM, m->cgram, sizeof m->cgram, snes_cgram_dirty);
    m0_vc_dirty(capture, y, SNES_CAPTURE_OAM, m->oam, 512u, snes_oam_dirty);
    m0_vc_compare(capture, y, SNES_CAPTURE_OAMHI, m->oam + 512u, 32u);
    m0_vc_line_done(capture);
}

static void runtime_line(const snes_t *m, unsigned y)
{
    if (active) snes_capture_line(active, m, y);
}

void snes_capture_attach(M0VCapture *capture)
{
    active = capture;
    snes_video_capture_hook = runtime_line;
}

void snes_capture_detach(void)
{
    active = NULL;
    snes_video_capture_hook = NULL;
}
