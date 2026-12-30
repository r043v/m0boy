#include "gp32_capture.h"

#include <string.h>

void gp32_capture_frame(M0VCapture *capture, const Gp32LcdFrame *frame)
{
    for (uint32_t y = 0; y < GP32_LCD_HEIGHT; ++y) {
        uint32_t *regs = m0_vc_line(capture, y);
        memcpy(regs, frame->lines[y], sizeof(frame->lines[y]));
        /* The rows of a frame are complete when it is: they all go with the first line. */
        if (!y && frame->palette_count)
            m0_vc_compare(capture, 0, 0, (const uint8_t *)frame->palettes,
                          frame->palette_count * (uint32_t)sizeof(frame->palettes[0]));
        m0_vc_line_done(capture);
    }
}
