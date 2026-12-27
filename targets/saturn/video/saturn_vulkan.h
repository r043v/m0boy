#ifndef SATURN_VULKAN_H
#define SATURN_VULKAN_H

#include "saturn_vdp.h"

typedef struct SaturnVulkan SaturnVulkan;

#define SATURN_VULKAN_CAPTURE_BYTES (320u * 224u * 3u)
#define SATURN_VULKAN_MAX_SCALE 8u

uint64_t saturn_vulkan_wait_ns(const SaturnVulkan *video);
SaturnVulkan *saturn_vulkan_create(void);
/* Presents into the window of the common front end (pc_frontend.h, SDL_WINDOW_VULKAN). */
struct SDL_Window;
SaturnVulkan *saturn_vulkan_create_window(struct SDL_Window *window);
/* What the front end says of that window: its PcDisplay, and what happened to it. */
void saturn_vulkan_window_state(SaturnVulkan *video, int display, int resized, int exposed);
void saturn_vulkan_close(SaturnVulkan *video);

// Pass a sprite buffer to read back the raw 512 x 256 VDP1 framebuffer.  `framebuffer` is the machine's
// 512 x 256 big-endian buffer a non-resident slot starts from (saturn_vulkan_draw_vdp1).
int saturn_vulkan_draw_vdp1(SaturnVulkan *v, const uint8_t *vram, unsigned buffer, unsigned eos,
                            const uint8_t *framebuffer);
// Replays one automatic erase window (rows y0..y1, columns x0 until x1, TVMR 8bpp+rotate, EWDR `fill`)
// on the GPU's copy of `buffer`; the CPU fill in the runtime stays the authoritative one.
int saturn_vulkan_erase_vdp1(SaturnVulkan *v, unsigned buffer, unsigned y0, unsigned y1,
                             unsigned x0, unsigned x1, unsigned rot8, unsigned fill);
int saturn_vulkan_access_vdp1(SaturnVulkan *v, unsigned buffer,
                               uint8_t *framebuffer, SaturnVdp1Access access);
// The VDP1 thread of the runtime draws on this device (saturn_vdp.h): its shapes, without waiting for them.  The other
// way in, saturn_vulkan_draw_vdp1 and its two companions above, interprets the list on the GPU and waits for the
// list before.  Not both at once; detach before saturn_vulkan_close.
int saturn_vulkan_attach_vdp1(SaturnVulkan *v, Saturn *s);
void saturn_vulkan_detach_vdp1(SaturnVulkan *v, Saturn *s);
int saturn_vulkan_on_gpu(const SaturnVulkan *video);   // 0: Vulkan computed by the CPU
// SATURN_SCALE=N in the environment when the video opens: the window shows N x N dots per Saturn dot, polygons and zooms
// drawn at that size, as long as the VDP1 thread draws on this device.  The machine's own pixels stay exact.
unsigned saturn_vulkan_scale(const SaturnVulkan *video);   // the most dots per side
void saturn_vulkan_set_scale(SaturnVulkan *video, unsigned scale);   // with SATURN_SCALE=auto: from the next frame of the VDP1 on
unsigned saturn_vulkan_shown_scale(const SaturnVulkan *video);   // of the last picture shown
// SATURN_WIDE=16:9 (or a number of dots) likewise: what the VDP1 and the VDP2 have on both sides of the screen, that many VDP1
// dots each.  A game leaves things out there unless it is told not to: saturn_port_wide().
unsigned saturn_vulkan_margin(const SaturnVulkan *video);
// SATURN_SMOOTH=1 likewise: a game that draws a picture every other frame shows one of its own and one between, 60 a second
// instead of 30.  Only the screen: the game runs as it does without.
unsigned saturn_vulkan_smooth(const SaturnVulkan *video);
// The enlarged frame and the enlarged VDP1 frame buffer on screen (512 N x 256 N big-endian dots); 0: there is none.
int saturn_vulkan_enlarged(SaturnVulkan *video, const Saturn *saturn, uint32_t *argb, uint8_t *sprites,
                             unsigned *width, unsigned *height);
int saturn_vulkan_render(SaturnVulkan *video, const Saturn *saturn,
                           uint16_t *sprites, uint32_t *argb,
                           unsigned *width, unsigned *height);

int saturn_vulkan_capture(SaturnVulkan *video, const Saturn *saturn,
                            uint8_t rgb[SATURN_VULKAN_CAPTURE_BYTES]);

#endif
