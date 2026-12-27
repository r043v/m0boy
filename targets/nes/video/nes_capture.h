#ifndef M0BOY_NES_CAPTURE_H
#define M0BOY_NES_CAPTURE_H

/* The NES side of the common capture (m0_vcapture.h) and of the Vulkan
 * compositor (nes_ppu.comp).  The runtime must be built with
 * NES_VIDEO_CAPTURE=1: its nametable and CHR-RAM writers then mark dirty
 * blocks.  One captured machine per process. */
#ifdef __cplusplus
extern "C" {
#endif
#include "m0_vcapture.h"
#include "nes.h"

enum {
    NES_CAPTURE_CHR = 0x0000,       /* 8 KiB of pattern tables */
    NES_CAPTURE_NT = 0x2000,        /* 2 KiB of nametable RAM */
    NES_CAPTURE_PALETTE = 0x2800,   /* 32 palette bytes */
    NES_CAPTURE_OAM = 0x2820,       /* 256 OAM bytes */
    NES_CAPTURE_MEMORY = 0x2920,
    NES_CAPTURE_REG_WORDS = 5       /* ctrl, mask, fine x, v, vertical mirror */
};

int nes_capture_init(M0VCapture *capture);
/* One visible line, from the state the renderer reads. */
void nes_capture_line(M0VCapture *capture, const nes_ppu_t *ppu, unsigned line);
/* The runtime hook of the PC front end: captures and skips the CPU pixels. */
void nes_capture_attach(M0VCapture *capture);
void nes_capture_detach(void);

#ifdef __cplusplus
}
#endif

#endif
