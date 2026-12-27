#ifndef M0BOY_MD_CAPTURE_H
#define M0BOY_MD_CAPTURE_H

/* The Mega Drive side of the common capture (m0_vcapture.h) and of the
 * Vulkan compositor (md_vdp.comp).  The runtime must be built with
 * MD_VIDEO_CAPTURE=1: its VRAM writers then mark md_vram_dirty.  One
 * captured machine per process. */
#ifdef __cplusplus
extern "C" {
#endif
#include "m0_vcapture.h"
#include "md_full.h"

enum {
    MD_CAPTURE_VRAM = 0x0000,      /* 64 KiB of VRAM */
    MD_CAPTURE_VSRAM = 0x10000,    /* 80 bytes */
    MD_CAPTURE_CRAM = 0x10080,     /* 64 12-bit CRAM words */
    MD_CAPTURE_MEMORY = 0x10100,
    MD_CAPTURE_REG_WORDS = 24      /* VDP registers 0..23 */
};

int md_capture_init(M0VCapture *capture, unsigned lines); /* 224, or 240 on a PAL host */
void md_capture_line(M0VCapture *capture, const MdFull *m, unsigned line, const MdLineCtx *ctx);
void md_capture_attach(M0VCapture *capture);
void md_capture_detach(void);

#ifdef __cplusplus
}
#endif

#endif
