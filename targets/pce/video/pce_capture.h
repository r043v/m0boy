#ifndef M0BOY_PCE_CAPTURE_H
#define M0BOY_PCE_CAPTURE_H

/* The PC Engine side of the common capture (m0_vcapture.h) and of the
 * Vulkan compositor (pce_vdc.comp).  The runtime must be built with
 * PCE_VIDEO_CAPTURE=1: its VRAM, SAT and palette writers then mark dirty
 * blocks.  One captured machine per process. */
#ifdef __cplusplus
extern "C" {
#endif
#include "m0_vcapture.h"
#include "pce.h"

enum {
    PCE_CAPTURE_VRAM = 0x00000,     /* 64 KiB of VRAM bytes */
    PCE_CAPTURE_SAT = 0x10000,      /* 512 bytes of SAT */
    PCE_CAPTURE_PALETTE = 0x10200,  /* 512 9-bit VCE words */
    PCE_CAPTURE_MEMORY = 0x10600,
    PCE_CAPTURE_REG_WORDS = 6       /* CR, MWR, BXR, bg_y, sprite_line, row_width */
};

int pce_capture_init(M0VCapture *capture, unsigned lines);
/* One active line, captured after its VDC line work. */
void pce_capture_line(M0VCapture *capture, const pce_t *p, unsigned row);
void pce_capture_attach(M0VCapture *capture);
void pce_capture_detach(void);

#ifdef __cplusplus
}
#endif

#endif
