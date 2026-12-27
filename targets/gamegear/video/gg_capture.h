#ifndef M0BOY_GG_CAPTURE_H
#define M0BOY_GG_CAPTURE_H

/* The Game Gear / Master System side of the common capture (m0_vcapture.h)
 * and of the Vulkan compositor (sega_vdp.comp).  The runtime must be built
 * with GG_VIDEO_CAPTURE=1: its VRAM writers then mark gg_video_dirty.  One
 * captured machine per process. */
#ifdef __cplusplus
extern "C" {
#endif
#include "m0_vcapture.h"
#include "gg.h"

enum {
    GG_CAPTURE_VRAM = 0,
    GG_CAPTURE_CRAM = 0x4000,
    GG_CAPTURE_MEMORY = 0x4040,
    GG_CAPTURE_REG_WORDS = 20              /* vdp 0..15, vscroll, sat_base, Master System flag */
};

int gg_capture_init(M0VCapture *capture, int sms);
/* One VDP line y (0..191 for the Master System, 24..167 for the Game Gear). */
void gg_capture_line(M0VCapture *capture, const gg_t *m, unsigned y);
void gg_capture_attach(M0VCapture *capture);
void gg_capture_detach(void);

#ifdef __cplusplus
}
#endif

#endif
