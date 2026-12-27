#ifndef M0BOY_NGP_CAPTURE_H
#define M0BOY_NGP_CAPTURE_H

/* The Neo Geo Pocket side of the common capture (m0_vcapture.h) and of
 * the Vulkan compositor (ngp_k2ge.comp).  The runtime must be built with
 * NGP_VIDEO_CAPTURE=1: its K2GE RAM writers then mark dirty blocks.  One
 * captured machine per process. */
#ifdef __cplusplus
extern "C" {
#endif
#include "m0_vcapture.h"
#include "ngp.h"

enum {
    NGP_CAPTURE_CHAR = 0x0000,      /* 8 KiB of character RAM */
    NGP_CAPTURE_SCROLL = 0x2000,    /* 4 KiB of scroll maps */
    NGP_CAPTURE_PALETTE = 0x3000,   /* 512 bytes of palette RAM */
    NGP_CAPTURE_SPRITE = 0x3200,    /* 256 bytes of sprite VRAM */
    NGP_CAPTURE_SPRPAL = 0x3300,    /* 64 bytes of sprite palette index */
    NGP_CAPTURE_MEMORY = 0x3340,
    NGP_CAPTURE_REG_WORDS = 22      /* view settings, mode and mono LUTs */
};

int ngp_capture_init(M0VCapture *capture);
void ngp_capture_line(M0VCapture *capture, const ngp_t *m, unsigned line, const uint32_t *view);
void ngp_capture_attach(M0VCapture *capture);
void ngp_capture_detach(void);

#ifdef __cplusplus
}
#endif

#endif
