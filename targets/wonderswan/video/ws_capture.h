#ifndef M0BOY_WS_CAPTURE_H
#define M0BOY_WS_CAPTURE_H

/* The WonderSwan's side of the common capture (m0_vcapture.h) and of the Vulkan compositor (ws.comp).  The runtime
 * must be built with WS_VIDEO_CAPTURE=1: its RAM writers then mark ws_video_dirty.  One captured machine per
 * process. */
#include "m0_vcapture.h"
#include "ws.h"

enum {
    WS_CAPTURE_SPRITES = 0x10000,                   /* the sprite table follows the RAM */
    WS_CAPTURE_MEMORY = 0x10000 + 512,
    WS_CAPTURE_REG_WORDS = 17                       /* ports 0x00-0x3f, then the video mode */
};

int ws_capture_init(M0VCapture *capture);
/* A WsLineSink: the context is the M0VCapture. */
void ws_capture_line(void *context, const Ws *ws, unsigned line);

#endif
