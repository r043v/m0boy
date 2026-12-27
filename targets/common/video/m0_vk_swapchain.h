#ifndef M0_VK_SWAPCHAIN_H
#define M0_VK_SWAPCHAIN_H

/* A window's swapchain: images, one render pass that clears and draws into them, the semaphores, rebuild on resize.
 * The caller owns the device, the pipeline drawn in the pass and the surface's creation.  No window system here:
 * the drawable size is passed in. */
#include <vulkan/vulkan.h>

typedef struct M0VkSwapchain {
    VkSurfaceKHR surface;       /* made by the caller, destroyed by m0_vk_swapchain_destroy */
    VkSwapchainKHR swapchain;
    VkImage *images;
    VkSemaphore *ready;         /* one per image: the picture is drawn */
    uint32_t count;
    VkExtent2D extent;
    VkSemaphore acquired;
    VkRenderPass pass;
    VkImageView *views;
    VkFramebuffer *targets;
    VkFormat format;
    uint32_t index;             /* of the image acquired */
    int rebuild;
    VkImageUsageFlags usage;    /* beyond the colour attachment (tests read the image) */
    /* the render pass was (re)made: make the pipeline drawn in it */
    int (*pass_changed)(void *context, VkRenderPass pass);
    void *context;
} M0VkSwapchain;

typedef enum {
    M0_VK_PRESENT_VSYNC,    /* the display's refresh is waited for */
    M0_VK_PRESENT_UNPACED,  /* immediate, else mailbox */
    M0_VK_PRESENT_MAILBOX
} M0VkPresentPace;

/* The acquire semaphore; call once the device exists. */
int m0_vk_swapchain_init(M0VkSwapchain *c, VkDevice device);
/* The swapchain, its pass and semaphores, and the surface (the device may be VK_NULL_HANDLE). */
void m0_vk_swapchain_destroy(M0VkSwapchain *c, VkInstance instance, VkDevice device);
/* 1: an image is acquired (index, acquired); 0: nothing to show now; -1: error.  width, height: the window's drawable size. */
int m0_vk_swapchain_acquire(M0VkSwapchain *c, VkPhysicalDevice physical, VkDevice device, uint32_t family,
                            uint32_t width, uint32_t height, M0VkPresentPace pace);
/* Presents the acquired image once ready[index] is signalled. */
int m0_vk_swapchain_present(M0VkSwapchain *c, VkQueue queue);
/* Begins the pass on the acquired image, cleared to black. */
void m0_vk_swapchain_begin(const M0VkSwapchain *c, VkCommandBuffer cmd);

#endif
