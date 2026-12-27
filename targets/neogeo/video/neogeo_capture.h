#ifndef M0BOY_NEOGEO_CAPTURE_H
#define M0BOY_NEOGEO_CAPTURE_H

/* The Neo Geo side of the common capture (m0_vcapture.h) and of the Vulkan
 * compositor (neogeo_lspc.comp).  The runtime must be built with
 * NG_VIDEO_CAPTURE=1: its VRAM and palette writers then mark dirty blocks.
 * One captured machine per process. */
#ifdef __cplusplus
extern "C" {
#endif
#include "m0_vcapture.h"
#include "neogeo.h"

enum {
    NG_CAPTURE_VRAM = 0x00000,      /* 0x8800 16-bit words */
    NG_CAPTURE_PALETTE = 0x11000,   /* two banks of 0x1000 16-bit words */
    NG_CAPTURE_DAC = 0x15000,       /* 4 x 32 bytes */
    NG_CAPTURE_LIST = 0x15100,      /* per-line active sprite lists, 196 bytes each */
    NG_CAPTURE_REG_WORDS = 12       /* sys, vmode, anim, ROM offsets and sizes, list length */
};

int neogeo_capture_init(M0VCapture *capture, const NgMachine *m);
void neogeo_capture_line(M0VCapture *capture, NgMachine *m, unsigned line);
void neogeo_capture_attach(M0VCapture *capture);
void neogeo_capture_detach(void);

#ifdef __cplusplus
}
#endif

#endif
