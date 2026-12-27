#include "ws_capture.h"

#include <string.h>

#if !WS_ENABLE_COLOR || !defined(WS_VIDEO_CAPTURE)
#error "ws_capture needs the colour runtime built with WS_VIDEO_CAPTURE=1"
#endif

int ws_capture_init(M0VCapture *capture)
{
    return m0_vc_init(capture, WS_HEIGHT, WS_CAPTURE_REG_WORDS, WS_CAPTURE_MEMORY);
}

void ws_capture_line(void *context, const Ws *ws, unsigned line)
{
    M0VCapture *c = context;
    uint32_t *regs = m0_vc_line(c, line);
    memcpy(regs, ws->display, sizeof ws->display);
    regs[16] = ws->video_mode & 0x80 ? ws->video_mode >> 5 : 0;
    m0_vc_dirty(c, line, 0, ws->ram, WS_RAM_SIZE, ws_video_dirty);
    m0_vc_compare(c, line, WS_CAPTURE_SPRITES, ws->sprites, sizeof ws->sprites);
    m0_vc_line_done(c);
}
