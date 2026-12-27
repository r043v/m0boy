#include "ngp_capture.h"

#include <string.h>

#if !defined(NGP_VIDEO_CAPTURE)
#error "ngp_capture needs the runtime built with NGP_VIDEO_CAPTURE=1"
#endif

static M0VCapture *active;

int ngp_capture_init(M0VCapture *capture)
{
    return m0_vc_init(capture, NGP_SCREEN_H, NGP_CAPTURE_REG_WORDS, NGP_CAPTURE_MEMORY);
}

static void pack6(uint32_t *out, const uint8_t *lut)
{
    out[0] = (uint32_t)lut[0] | (uint32_t)lut[1] << 8 | (uint32_t)lut[2] << 16 | (uint32_t)lut[3] << 24;
    out[1] = (uint32_t)lut[4] | (uint32_t)lut[5] << 8;
}

void ngp_capture_line(M0VCapture *capture, const ngp_t *m, unsigned line, const uint32_t *view)
{
    uint32_t *regs = m0_vc_line(capture, line);
    for (unsigned i = 0; i < 14; i++) regs[i] = view[i];
    regs[14] = (m->gfx.k2ge_mode & 0x80) ? 1u : 0u;
    pack6(regs + 15, m->gfx.spplt);
    pack6(regs + 17, m->gfx.scrp1plt);
    pack6(regs + 19, m->gfx.scrp2plt);
    m0_vc_dirty(capture, line, NGP_CAPTURE_CHAR, m->gfx.character_ram, sizeof m->gfx.character_ram,
                ngp_vram_dirty);
    m0_vc_dirty(capture, line, NGP_CAPTURE_SCROLL, m->gfx.scroll_vram, sizeof m->gfx.scroll_vram,
                ngp_scroll_dirty);
    m0_vc_dirty(capture, line, NGP_CAPTURE_PALETTE, m->gfx.palette_ram, sizeof m->gfx.palette_ram,
                ngp_pal_dirty);
    m0_vc_dirty(capture, line, NGP_CAPTURE_SPRITE, m->gfx.sprite_vram, sizeof m->gfx.sprite_vram,
                ngp_sprite_dirty);
    m0_vc_compare(capture, line, NGP_CAPTURE_SPRPAL, m->gfx.sprite_pal, sizeof m->gfx.sprite_pal);
    m0_vc_line_done(capture);
}

static void runtime_line(const ngp_t *m, unsigned line, const uint32_t *view)
{
    if (active) ngp_capture_line(active, m, line, view);
}

void ngp_capture_attach(M0VCapture *capture)
{
    active = capture;
    ngp_video_capture_hook = runtime_line;
}

void ngp_capture_detach(void)
{
    active = NULL;
    ngp_video_capture_hook = NULL;
}
