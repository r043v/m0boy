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
    /* the pass that draws the picture into the window */
    VkRenderPass pass;
    VkImageView *views;
    VkFramebuffer *targets;
    VkFormat format;
    VkDescriptorSetLayout bindings;
    VkDescriptorPool pool;
    VkDescriptorSet sets[2];    /* the machine's own picture, the enlarged one */
    VkDeviceSize first[2];      /* where each starts in its buffer */
    VkPipelineLayout layout;
    VkPipeline pipeline;
    uint32_t index;
    int rebuild, source_valid, refresh, displayed, display_on;
    int mode;   /* PcDisplay */
    int edges;              /* SATURN_UPSCALE: enlarge along the edges */
    int crt;                /* SATURN_CRT: 1 scan lines, 2 a shadow mask too */
    int aa;                 /* SATURN_AA: a picture larger than the window is averaged, not sampled */
} SaturnPresent;

int saturn_present_window(SaturnPresent *p, const char *title);
int saturn_present_init(SaturnPresent *p, VkDevice device, const VkDescriptorBufferInfo pictures[2]);
void saturn_present_close(SaturnPresent *p, VkInstance instance, VkDevice device);
int saturn_present_acquire(SaturnPresent *p, VkPhysicalDevice physical, VkDevice device, uint32_t family);
void saturn_present_record(SaturnPresent *p, VkCommandBuffer cmd, int enlarged,
                              uint32_t w, uint32_t h, double aspect, int display_on);
/* Where a picture of w x h goes in the window. */
SDL_Rect saturn_present_place(const SaturnPresent *p, uint32_t w, uint32_t h, double aspect);
int saturn_present_submit(SaturnPresent *p, VkQueue queue);

#endif
