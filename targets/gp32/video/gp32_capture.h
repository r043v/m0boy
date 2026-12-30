#ifndef M0BOY_GP32_CAPTURE_H
#define M0BOY_GP32_CAPTURE_H
/* A Gp32LcdFrame as the compositor gp32_lcd.comp takes it: each panel line's words as line registers, the palette
 * rows as video memory.  The picture is the panel as fetched (240 x 320, columns bottom to top) through its
 * response curve, XRGB8888. */
#include "m0_vcapture.h"
#include "s3c2400.h"

#define GP32_VC_MEMORY (GP32_LCD_HEIGHT * 256u * 2u)

static inline int gp32_capture_init(M0VCapture *capture)
{
    return m0_vc_init(capture, GP32_LCD_HEIGHT, GP32_LCD_LINE_WORDS, GP32_VC_MEMORY);
}

void gp32_capture_frame(M0VCapture *capture, const Gp32LcdFrame *frame);
#endif
