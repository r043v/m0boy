#ifndef M0BOY_SNES_CAPTURE_H
#define M0BOY_SNES_CAPTURE_H

/* The SNES side of the common capture (m0_vcapture.h) and of the Vulkan
 * compositor (snes_ppu.comp).  The runtime must be built with
 * SNES_VIDEO_CAPTURE=1: its PPU memory writers mark dirty blocks.  One
 * captured machine per process. */
#ifdef __cplusplus
extern "C" {
#endif
#include "m0_vcapture.h"
#include "snes.h"

enum {
    SNES_CAPTURE_VRAM = 0x00000,     /* 64 KiB of VRAM */
    SNES_CAPTURE_CGRAM = 0x10000,    /* 512 bytes of CGRAM */
    SNES_CAPTURE_OAM = 0x10200,      /* 512 bytes of OAM */
    SNES_CAPTURE_OAMHI = 0x10400,    /* 32 bytes of the high table */
    SNES_CAPTURE_MEMORY = 0x10420,
    SNES_CAPTURE_REG_WORDS = 32      /* PPU registers, scroll, mode 7, fixed colour, mosaic block */
};

int snes_capture_init(M0VCapture *capture);
void snes_capture_line(M0VCapture *capture, const snes_t *m, unsigned y);
void snes_capture_attach(M0VCapture *capture);
void snes_capture_detach(void);

#ifdef __cplusplus
}
#endif

#endif
