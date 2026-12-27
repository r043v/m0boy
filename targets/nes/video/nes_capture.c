#include "nes_capture.h"

#include <string.h>

#if !defined(NES_VIDEO_CAPTURE)
#error "nes_capture needs the runtime built with NES_VIDEO_CAPTURE=1"
#endif

static M0VCapture *active;
static const uint8_t no_chr[8192];
static uint8_t no_mem[2048];

int nes_capture_init(M0VCapture *capture)
{
    return m0_vc_init(capture, 240, NES_CAPTURE_REG_WORDS, NES_CAPTURE_MEMORY);
}

void nes_capture_line(M0VCapture *capture, const nes_ppu_t *ppu, unsigned line)
{
    uint32_t *regs = m0_vc_line(capture, line);
    regs[0] = ppu->ctrl;
    regs[1] = ppu->mask;
    regs[2] = ppu->x;
    regs[3] = ppu->v;
    regs[4] = ppu->vertical_mirror ? 1u : 0u;
    m0_vc_dirty(capture, line, NES_CAPTURE_CHR, ppu->chr ? ppu->chr : no_chr, 8192, nes_chr_dirty);
    m0_vc_dirty(capture, line, NES_CAPTURE_NT, ppu->nametable ? ppu->nametable : no_mem, 2048,
                nes_video_nt_dirty);
    m0_vc_compare(capture, line, NES_CAPTURE_PALETTE, ppu->palette, 32);
    m0_vc_compare(capture, line, NES_CAPTURE_OAM, ppu->oam, 256);
    m0_vc_line_done(capture);
}

static void runtime_line(const nes_ppu_t *ppu, unsigned line)
{
    if (active) nes_capture_line(active, ppu, line);
}

void nes_capture_attach(M0VCapture *capture)
{
    active = capture;
    nes_video_capture_hook = runtime_line;
}

void nes_capture_detach(void)
{
    active = NULL;
    nes_video_capture_hook = NULL;
}
