#include "md_capture.h"

#include <string.h>

#if !defined(MD_VIDEO_CAPTURE)
#error "md_capture needs the runtime built with MD_VIDEO_CAPTURE=1"
#endif

static M0VCapture *active;

int md_capture_init(M0VCapture *capture, unsigned lines)
{
    return m0_vc_init(capture, lines, MD_CAPTURE_REG_WORDS, MD_CAPTURE_MEMORY);
}

void md_capture_line(M0VCapture *capture, const MdFull *m, unsigned line, const MdLineCtx *ctx)
{
    uint32_t *regs = m0_vc_line(capture, line);
    for (unsigned r = 0; r < 24; r++) regs[r] = ctx->reg[r] & (r == 12u ? 0x1ffu : 255u); /* bit 8 of 12: the field */
    m0_vc_dirty(capture, line, MD_CAPTURE_VRAM, m->vram, sizeof m->vram, md_vram_dirty);
    m0_vc_compare(capture, line, MD_CAPTURE_VSRAM, ctx->vsram, sizeof ctx->vsram);
    m0_vc_compare(capture, line, MD_CAPTURE_CRAM, (const uint8_t *)ctx->cram_raw, sizeof ctx->cram_raw);
    m0_vc_line_done(capture);
}

static void runtime_line(const MdFull *m, unsigned line, const MdLineCtx *ctx)
{
    if (active) md_capture_line(active, m, line, ctx);
}

void md_capture_attach(M0VCapture *capture)
{
    active = capture;
    md_video_capture_hook = runtime_line;
}

void md_capture_detach(void)
{
    active = NULL;
    md_video_capture_hook = NULL;
}
