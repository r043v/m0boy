#include "sg_capture.h"

#include <string.h>

#if !defined(SG_VIDEO_CAPTURE)
#error "sg_capture needs the runtime built with SG_VIDEO_CAPTURE=1"
#endif

static M0VCapture *active;

int sg_capture_init(M0VCapture *capture)
{
    return m0_vc_init(capture, SG_HEIGHT, SG_CAPTURE_REG_WORDS, SG_CAPTURE_MEMORY);
}

void sg_capture_line(M0VCapture *capture, const sg1000_t *m, unsigned line)
{
    uint32_t *regs = m0_vc_line(capture, line);
    for (unsigned r = 0; r < 8; r++) regs[r] = m->vdp[r];
    m0_vc_dirty(capture, line, SG_CAPTURE_VRAM, m->vram, sizeof m->vram, sg_video_dirty);
    uint32_t palette[16];
    for (unsigned i = 0; i < 16; i++) palette[i] = m->palette[i];
    m0_vc_compare(capture, line, SG_CAPTURE_PALETTE, (const uint8_t *)palette, sizeof palette);
    m0_vc_line_done(capture);
}

static void runtime_line(const sg1000_t *m, unsigned line)
{
    if (active) sg_capture_line(active, m, line);
}

void sg_capture_attach(M0VCapture *capture)
{
    active = capture;
    sg_video_capture_hook = runtime_line;
}

void sg_capture_detach(void)
{
    active = NULL;
    sg_video_capture_hook = NULL;
}
