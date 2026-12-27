#ifndef M0BOY_SG_CAPTURE_H
#define M0BOY_SG_CAPTURE_H

/* The SG-1000 / MSX side of the common capture (m0_vcapture.h) and of the
 * Vulkan compositor (tms9918.comp).  The runtime must be built with
 * SG_VIDEO_CAPTURE=1: its VRAM writers then mark sg_video_dirty.  One
 * captured machine per process. */
#ifdef __cplusplus
extern "C" {
#endif
#include "m0_vcapture.h"
#include "sg1000.h"

enum {
    SG_CAPTURE_VRAM = 0,                           /* 16 KiB of VRAM */
    SG_CAPTURE_PALETTE = 0x4000,                   /* 16 RGB565 colours, one word each */
    SG_CAPTURE_MEMORY = 0x4040,
    SG_CAPTURE_REG_WORDS = 8                       /* VDP registers 0..7 */
};

int sg_capture_init(M0VCapture *capture);
/* One visible line, from the state the renderer reads. */
void sg_capture_line(M0VCapture *capture, const sg1000_t *m, unsigned line);
/* The runtime hook of the PC front end: captures and skips the CPU pixels. */
void sg_capture_attach(M0VCapture *capture);
void sg_capture_detach(void);

#ifdef __cplusplus
}
#endif

#endif
