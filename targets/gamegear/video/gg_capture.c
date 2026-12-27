#include "gg_capture.h"

#include <string.h>

#if !defined(GG_VIDEO_CAPTURE)
#error "gg_capture needs the runtime built with GG_VIDEO_CAPTURE=1"
#endif

static M0VCapture *active;

int gg_capture_init(M0VCapture *capture, int sms)
{
    return m0_vc_init(capture, sms ? GG_ACTIVE : GG_HEIGHT, GG_CAPTURE_REG_WORDS, GG_CAPTURE_MEMORY);
}

void gg_capture_line(M0VCapture *capture, const gg_t *m, unsigned y)
{
    unsigned line;
    if (m->sms) {
        if (y >= GG_ACTIVE) return;
        line = y;
    } else {
        if (y < GG_TOP || y >= GG_TOP + GG_HEIGHT) return;
        line = y - GG_TOP;
    }
    uint32_t *regs = m0_vc_line(capture, line);
    for (unsigned r = 0; r < 16; r++) regs[r] = m->vdp[r];
    regs[16] = m->vscroll;
    regs[17] = m->sat_base;
    regs[18] = m->sms ? 1u : 0u;
    m0_vc_dirty(capture, line, GG_CAPTURE_VRAM, m->vram, sizeof m->vram, gg_video_dirty);
    m0_vc_compare(capture, line, GG_CAPTURE_CRAM, m->cram, sizeof m->cram);
    m0_vc_line_done(capture);
}

static void runtime_line(const gg_t *m, unsigned y)
{
    if (active) gg_capture_line(active, m, y);
}

void gg_capture_attach(M0VCapture *capture)
{
    active = capture;
    gg_video_capture_hook = runtime_line;
}

void gg_capture_detach(void)
{
    active = NULL;
    gg_video_capture_hook = NULL;
}
