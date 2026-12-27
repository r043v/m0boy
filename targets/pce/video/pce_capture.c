#include "pce_capture.h"

#include <string.h>

#if !defined(PCE_VIDEO_CAPTURE)
#error "pce_capture needs the runtime built with PCE_VIDEO_CAPTURE=1"
#endif

static M0VCapture *active;

int pce_capture_init(M0VCapture *capture, unsigned lines)
{
    return m0_vc_init(capture, lines, PCE_CAPTURE_REG_WORDS, PCE_CAPTURE_MEMORY);
}

void pce_capture_line(M0VCapture *capture, const pce_t *p, unsigned row)
{
    const vdc_t *v = &p->vdc;
    uint32_t *regs = m0_vc_line(capture, row);
    regs[0] = v->cr;
    regs[1] = v->mwr;
    regs[2] = v->bxr;
    regs[3] = (uint32_t)(int32_t)v->bg_y;
    regs[4] = (uint32_t)(int32_t)(v->rcr_count - 1);
    regs[5] = v->row_width;
    m0_vc_dirty(capture, row, PCE_CAPTURE_VRAM, (const uint8_t *)v->vram, sizeof v->vram, pce_vram_dirty);
    m0_vc_dirty(capture, row, PCE_CAPTURE_SAT, (const uint8_t *)v->sat, sizeof v->sat, pce_sat_dirty);
    m0_vc_dirty(capture, row, PCE_CAPTURE_PALETTE, (const uint8_t *)p->vce_colors, sizeof p->vce_colors,
                pce_pal_dirty);
    m0_vc_line_done(capture);
}

static void runtime_line(const pce_t *p, unsigned row)
{
    if (active) pce_capture_line(active, p, row);
}

void pce_capture_attach(M0VCapture *capture)
{
    active = capture;
    pce_video_capture_hook = runtime_line;
    pce_video_capture_active = 1;
}

void pce_capture_detach(void)
{
    active = NULL;
    pce_video_capture_hook = NULL;
    pce_video_capture_active = 0;
}
