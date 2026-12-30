#ifndef M0_VK_H
#define M0_VK_H

/* The Vulkan video backend shared by the consoles: a device, a picture held as a buffer of XRGB8888 words, filled
 * either by the CPU (m0_vk_upload) or by a compute compositor from a capture (m0_vk_composite), and shown in a
 * window with the front end's scaling and filters.  No window system here: the caller gives the surface. */
#include "m0_vcapture.h"
#include "m0_vk_swapchain.h"

typedef struct M0Vk M0Vk;

typedef struct {
    const char *const *extensions;              /* of the instance, for the surface */
    uint32_t extension_count;
    VkSurfaceKHR (*surface)(void *context, VkInstance instance);  /* NULL: offscreen, nothing is presented */
    void (*size)(void *context, uint32_t *width, uint32_t *height);
    void *context;
    M0VkPresentPace pace;
    VkImageUsageFlags image_usage;              /* extra, for tests */
} M0VkConfig;

/* NULL: no usable Vulkan here; the caller keeps its other renderer. */
M0Vk *m0_vk_open(const M0VkConfig *config);
void m0_vk_close(M0Vk *v);
const char *m0_vk_device_name(const M0Vk *v);

/* A compositor: the compute shader draws lines `first`..`first + count - 1` of a width x height picture.
 *   binding 0: video memory, memory_size bytes (uint array, little endian)
 *   binding 1: line registers, lines x reg_words words
 *   binding 2: the picture, width x height words
 *   push constants: first, count, reg_words, width
 * local_size_x = 32, local_size_y = 1: dispatched (width + 31) / 32 x count. */
int m0_vk_compositor(M0Vk *v, const uint32_t *spirv, size_t spirv_size, uint32_t width, uint32_t height,
                     uint32_t memory_size, uint32_t reg_words);
/* Draws the captured frame (does not wait for the GPU) and resets the capture.  0: not drawn; the capture is then
 * invalidated. */
/* Offscreen benchmark only. Read both intervals after composite + read. */
typedef struct {
    double allocation, recording, submission, wait, copy, conversion, release;
} M0VkReadTimes;

unsigned m0_vk_dispatches(const M0Vk *v);
M0VkReadTimes m0_vk_read_times_us(const M0Vk *v);
void m0_vk_replay_barriers(M0Vk *v, int enabled);
unsigned m0_vk_patch_barriers(const M0Vk *v);
unsigned m0_vk_patch_copies(const M0Vk *v);
void m0_vk_limit_dispatch_lines(M0Vk *v, unsigned lines);
int m0_vk_enable_timing(M0Vk *v, int split);
int m0_vk_finish_frame(M0Vk *v);
int m0_vk_times_us(M0Vk *v, double *composition, double *copy, double phases[2]);
int m0_vk_composite(M0Vk *v, M0VCapture *capture);

/* The picture made by the CPU instead.  stride in words. */
int m0_vk_upload(M0Vk *v, const uint32_t *pixels, uint32_t width, uint32_t height, uint32_t stride);

/* Set once before the first capture. Uploads and readbacks keep their XRGB interface. */
void m0_vk_compositor_bgr555(M0Vk *v);
/* Set before the first capture when the shader writes a picture shaped unlike its dispatch (a turned panel). */
void m0_vk_compositor_picture(M0Vk *v, uint32_t width, uint32_t height);
/* Shows the current picture in the rectangle (window pixels, may go past the edges).  filter: the front end's
 * (0 none, 1 pixel, 2 DMG, 3 LCD RGB, 4 scanlines, 5 grid). */
int m0_vk_present_capture(M0Vk *v, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t filter, M0VCapture *capture);
int m0_vk_present(M0Vk *v, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t filter);
/* The window's size in pixels, as the last present saw it. */
void m0_vk_extent(const M0Vk *v, uint32_t *width, uint32_t *height);
void m0_vk_resized(M0Vk *v);

/* Reads the picture back (waits for the GPU): tests and screenshots only. */
VkDeviceSize m0_vk_read_capacity(const M0Vk *v);
int m0_vk_read(M0Vk *v, uint32_t *pixels);
/* Tests: the last presented window image, as B8G8R8A8 words.  Needs image_usage TRANSFER_SRC. */
int m0_vk_read_window(M0Vk *v, uint32_t *pixels, uint32_t capacity);

#endif
