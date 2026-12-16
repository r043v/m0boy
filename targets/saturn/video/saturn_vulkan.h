#ifndef SATURN_VULKAN_H
#define SATURN_VULKAN_H

#include "saturn_vdp.h"

typedef struct SaturnVulkan SaturnVulkan;

#define SATURN_VULKAN_CAPTURE_BYTES (320u * 224u * 3u)

SaturnVulkan *saturn_vulkan_create(void);
SaturnVulkan *saturn_vulkan_create_window(const char *title);
int saturn_vulkan_window_closed(SaturnVulkan *video);
void saturn_vulkan_window_title(SaturnVulkan *video, const char *title);
void saturn_vulkan_close(SaturnVulkan *video);

// Pass a sprite buffer to read back the raw 512 x 256 VDP1 framebuffer.
int saturn_vulkan_draw_vdp1(SaturnVulkan *v, const uint8_t *vram, unsigned buffer, unsigned eos);
int saturn_vulkan_access_vdp1(SaturnVulkan *v, unsigned buffer,
                               uint8_t *framebuffer, SaturnVdp1Access access);
int saturn_vulkan_render(SaturnVulkan *video, const Saturn *saturn,
                           uint16_t *sprites, uint32_t *argb,
                           unsigned *width, unsigned *height);

int saturn_vulkan_capture(SaturnVulkan *video, const Saturn *saturn,
                            uint8_t rgb[SATURN_VULKAN_CAPTURE_BYTES]);

#endif
