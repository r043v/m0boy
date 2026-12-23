#ifndef SATURN_PRESENT_H
#define SATURN_PRESENT_H

#include <SDL.h>
#include <vulkan/vulkan.h>

typedef struct {
    SDL_Window *window;
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkImage *images;
    VkSemaphore *ready;
    uint32_t count;
    VkExtent2D extent;
    VkSemaphore acquired;
    VkImage source;
    VkDeviceMemory memory;
    uint32_t index;
    int rebuild, source_valid, refresh, displayed, display_on;
    int mode;   /* PcDisplay */
} SaturnPresent;

int saturn_present_window(SaturnPresent *p, const char *title);
int saturn_present_init(SaturnPresent *p, VkPhysicalDevice physical, VkDevice device, uint32_t width, uint32_t height);
void saturn_present_close(SaturnPresent *p, VkInstance instance, VkDevice device);
int saturn_present_acquire(SaturnPresent *p, VkPhysicalDevice physical, VkDevice device, uint32_t family);
void saturn_present_record(SaturnPresent *p, VkCommandBuffer cmd, VkBuffer frame,
                              VkDeviceSize offset, uint32_t w, uint32_t h, double aspect, int display_on);
int saturn_present_submit(SaturnPresent *p, VkQueue queue);

#endif
