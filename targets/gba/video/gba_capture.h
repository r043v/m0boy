#ifndef M0BOY_GBA_CAPTURE_H
#define M0BOY_GBA_CAPTURE_H

/* The GBA side of the common capture (m0_vcapture.h) and of the Vulkan
 * compositor (gba_ppu.comp).  The runtime must be built with
 * GBA_VIDEO_CAPTURE=1: its video memory writers mark dirty blocks.  One
 * captured machine per process. */
#ifdef __cplusplus
extern "C" {
#endif
#include "m0_vcapture.h"
#include "gba_bus.h"

enum {
    GBA_CAPTURE_VRAM = 0x00000,      /* 96 KiB of VRAM (BG and OBJ) */
    GBA_CAPTURE_PALETTE = 0x18000,   /* 1 KiB of palette RAM */
    GBA_CAPTURE_OAM = 0x18400,       /* 1 KiB of OAM */
    GBA_CAPTURE_MEMORY = 0x18800,
    GBA_CAPTURE_WIDTH = 240,
    GBA_CAPTURE_HEIGHT = 160,
    GBA_CAPTURE_REG_WORDS = 40
};

/* Register words of one captured line. */
enum {
    GBA_REG_DISPCNT = 0,
    GBA_REG_GREEN_SWAP = 1,
    GBA_REG_BGCNT = 2,        /* 2..5: BG0..BG3 control */
    GBA_REG_HOFS = 6,         /* 6..13: BG0 h, v, BG1 h, v, BG2 h, v, BG3 h, v */
    GBA_REG_ORIGIN = 14,      /* 14..17: BG2 x, BG2 y, BG3 x, BG3 y (int32) */
    GBA_REG_AFFINE = 18,      /* 18..25: BG2 pa, pb, pc, pd; BG3 pa, pb, pc, pd */
    GBA_REG_MOSAIC_LINE_BG = 26,
    GBA_REG_MOSAIC_LINE_OBJ = 27,
    GBA_REG_MOSAIC = 28,
    GBA_REG_WININ = 29,
    GBA_REG_WINOUT = 30,
    GBA_REG_WIN0H = 31,
    GBA_REG_WIN1H = 32,
    GBA_REG_WINDOW_ON0 = 33,
    GBA_REG_WINDOW_ON1 = 34,
    GBA_REG_BLDCNT = 35,
    GBA_REG_BLDALPHA = 36,
    GBA_REG_BLDY = 37
};

int gba_capture_init(M0VCapture *capture);
void gba_capture_line(M0VCapture *capture, const GbaBus *g, unsigned y);
void gba_capture_attach(M0VCapture *capture);
void gba_capture_attach_bus(GbaBus *bus, M0VCapture *capture);
/* Consume in order before the next LCD advance. */
M0VCapture *gba_capture_take(void);
void gba_capture_detach(void);

#ifdef __cplusplus
}
#endif

#endif
