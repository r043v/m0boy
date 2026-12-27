#ifndef M0BOY_GB_CAPTURE_H
#define M0BOY_GB_CAPTURE_H

/* The Game Boy side of the common capture (m0_vcapture.h) and of the Vulkan
 * compositor (gb_ppu.comp).  The runtime must be built with
 * GB_VIDEO_CAPTURE=1: its VRAM writers then mark gb_video_dirty.  One
 * captured machine per process. */
#include "m0_vcapture.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    GB_CAPTURE_VRAM = 0,                           /* 8 KiB DMG, 16 KiB CGB */
    GB_CAPTURE_OAM = 0x4000,                       /* 160 bytes */
    GB_CAPTURE_PALETTE = 0x40A0,                   /* 4 RGB565 words (DMG) or 128 palette bytes (CGB) */
    GB_CAPTURE_MEMORY = 0x4120,
    GB_CAPTURE_REG_WORDS = 11                      /* LCDC, SCY, SCX, BGP, OBP0/1, WY, WX, LY, win_line, CGB */
};

int gb_capture_init(M0VCapture *capture);
void gb_capture_line(M0VCapture *capture, unsigned ly, unsigned lcdc, unsigned win_line, unsigned cgb);
void gb_capture_attach(M0VCapture *capture);
void gb_capture_detach(void);

#ifdef __cplusplus
}
#endif

#endif
