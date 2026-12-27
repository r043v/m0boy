#include "m0_vk_swapchain.h"

#include <stdlib.h>

static void close_swapchain(M0VkSwapchain *p, VkDevice device)
{
    for (uint32_t i = 0; p->targets && i < p->count; ++i)
        vkDestroyFramebuffer(device, p->targets[i], NULL);
    for (uint32_t i = 0; p->views && i < p->count; ++i)
        vkDestroyImageView(device, p->views[i], NULL);
    free(p->targets);
    free(p->views);
    p->targets = NULL;
    p->views = NULL;
    for (uint32_t i = 0; p->ready && i < p->count; ++i)
        vkDestroySemaphore(device, p->ready[i], NULL);
    free(p->ready);
    free(p->images);
    p->ready = NULL;
    p->images = NULL;
    p->count = 0;
    if (p->swapchain) vkDestroySwapchainKHR(device, p->swapchain, NULL);
    p->swapchain = VK_NULL_HANDLE;
}

int m0_vk_swapchain_init(M0VkSwapchain *c, VkDevice device)
{
    const VkSemaphoreCreateInfo semaphore = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    return vkCreateSemaphore(device, &semaphore, NULL, &c->acquired) == VK_SUCCESS;
}

void m0_vk_swapchain_destroy(M0VkSwapchain *p, VkInstance instance, VkDevice device)
{
    if (device) {
        close_swapchain(p, device);
        vkDestroySemaphore(device, p->acquired, NULL);
        vkDestroyRenderPass(device, p->pass, NULL);
        p->acquired = VK_NULL_HANDLE;
        p->pass = VK_NULL_HANDLE;
    }
    if (p->surface) vkDestroySurfaceKHR(instance, p->surface, NULL);
    p->surface = VK_NULL_HANDLE;
}

/* The pass and its pipeline depend on the window's format only. */
static int open_pass(M0VkSwapchain *p, VkDevice device, VkFormat format)
{
    if (p->pass && p->format == format) return 1;
    vkDestroyRenderPass(device, p->pass, NULL);
    p->pass = VK_NULL_HANDLE;
    p->format = format;
    const VkAttachmentDescription attachment = {
        .format = format, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR };
    const VkAttachmentReference colour = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    const VkSubpassDescription subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &colour };
    /* the layout transition waits for the window's image, as the submission does */
    const VkSubpassDependency wait = {
        .srcSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT };
    const VkRenderPassCreateInfo pass = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &attachment,
        .subpassCount = 1, .pSubpasses = &subpass, .dependencyCount = 1, .pDependencies = &wait };
    if (vkCreateRenderPass(device, &pass, NULL, &p->pass) != VK_SUCCESS) return 0;

    if (p->pass_changed(p->context, p->pass)) return 1;
    vkDestroyRenderPass(device, p->pass, NULL);     /* tried again next time */
    p->pass = VK_NULL_HANDLE;
    return 0;
}

static int choose_format(M0VkSwapchain *p, VkPhysicalDevice physical, VkSurfaceFormatKHR *out)
{
    uint32_t count = 0;
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(physical, p->surface, &count, NULL) != VK_SUCCESS || !count) return 0;
    VkSurfaceFormatKHR *formats = calloc(count, sizeof *formats);
    if (!formats) return 0;
    int ok = 0;
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(physical, p->surface, &count, formats) == VK_SUCCESS) {
        for (uint32_t i = 0; i < count; ++i) {
            VkSurfaceFormatKHR format = formats[i];
            if (format.format == VK_FORMAT_UNDEFINED) format.format = VK_FORMAT_B8G8R8A8_UNORM;
            if (format.format != VK_FORMAT_B8G8R8A8_UNORM && format.format != VK_FORMAT_R8G8B8A8_UNORM) continue;
            VkFormatProperties props;
            vkGetPhysicalDeviceFormatProperties(physical, format.format, &props);
            if (!(props.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) continue;
            *out = format;
            ok = 1;
            break;
        }
    }
    free(formats);
    return ok;
}

static VkPresentModeKHR choose_present_mode(VkPhysicalDevice physical, VkSurfaceKHR surface, M0VkPresentPace pace)
{
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    const int mailbox = pace == M0_VK_PRESENT_MAILBOX;
    uint32_t count = 0;
    if (pace == M0_VK_PRESENT_VSYNC ||
        vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &count, NULL) != VK_SUCCESS ||
        !count) return mode;
    VkPresentModeKHR *modes = calloc(count, sizeof *modes);
    if (!modes) return mode;
    if (vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &count, modes) == VK_SUCCESS) {
        for (uint32_t i = 0; i < count; ++i) {
            if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR && !mailbox) {
                mode = modes[i];
                break;
            }
            if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) mode = modes[i];
        }
    }
    free(modes);
    return mode;
}

static uint32_t clamp_u32(uint32_t v, uint32_t low, uint32_t high) { return v < low ? low : v > high ? high : v; }

static int open_swapchain(M0VkSwapchain *p, VkPhysicalDevice physical, VkDevice device, uint32_t family,
                          int w, int h, M0VkPresentPace pace)
{
    if (w <= 0 || h <= 0) return 0;
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR format;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, p->surface, &caps) != VK_SUCCESS ||
        !(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) || !choose_format(p, physical, &format)) return -1;
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        extent.width = clamp_u32((uint32_t)w, caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = clamp_u32((uint32_t)h, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (!extent.width || !extent.height) return 0;

    VkCompositeAlphaFlagBitsKHR alpha = caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
        ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : caps.supportedCompositeAlpha & -caps.supportedCompositeAlpha;
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    const VkSwapchainCreateInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = p->surface,
        .minImageCount = count, .imageFormat = format.format, .imageColorSpace = format.colorSpace,
        .imageExtent = extent, .imageArrayLayers = 1, .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | p->usage,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .queueFamilyIndexCount = 1, .pQueueFamilyIndices = &family,
        .preTransform = caps.currentTransform, .compositeAlpha = alpha,
        .presentMode = choose_present_mode(physical, p->surface, pace),
        .clipped = VK_TRUE,
    };
    VkResult result = vkCreateSwapchainKHR(device, &info, NULL, &p->swapchain);
    if (result == VK_ERROR_OUT_OF_DATE_KHR) return 0;
    if (result != VK_SUCCESS ||
        vkGetSwapchainImagesKHR(device, p->swapchain, &p->count, NULL) != VK_SUCCESS) return -1;
    p->images = calloc(p->count, sizeof *p->images);
    p->ready = calloc(p->count, sizeof *p->ready);
    if (!p->images || !p->ready ||
        vkGetSwapchainImagesKHR(device, p->swapchain, &p->count, p->images) != VK_SUCCESS) return -1;
    const VkSemaphoreCreateInfo semaphore = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (uint32_t i = 0; i < p->count; ++i)
        if (vkCreateSemaphore(device, &semaphore, NULL, &p->ready[i]) != VK_SUCCESS) return -1;
    p->extent = extent;
    if (!open_pass(p, device, format.format)) return -1;
    p->views = calloc(p->count, sizeof *p->views);
    p->targets = calloc(p->count, sizeof *p->targets);
    if (!p->views || !p->targets) return -1;
    for (uint32_t i = 0; i < p->count; ++i) {
        const VkImageViewCreateInfo view = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = p->images[i], .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = format.format, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
        if (vkCreateImageView(device, &view, NULL, &p->views[i]) != VK_SUCCESS) return -1;
        const VkFramebufferCreateInfo target = {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = p->pass, .attachmentCount = 1,
            .pAttachments = &p->views[i], .width = extent.width, .height = extent.height, .layers = 1 };
        if (vkCreateFramebuffer(device, &target, NULL, &p->targets[i]) != VK_SUCCESS) return -1;
    }
    p->rebuild = 0;
    return 1;
}

int m0_vk_swapchain_acquire(M0VkSwapchain *p, VkPhysicalDevice physical, VkDevice device, uint32_t family,
                            uint32_t width, uint32_t height, M0VkPresentPace pace)
{
    if (p->rebuild || !p->swapchain) {
        if (p->swapchain) {
            if (vkDeviceWaitIdle(device) != VK_SUCCESS) return -1;
            close_swapchain(p, device);
        }
        int opened = open_swapchain(p, physical, device, family, (int)width, (int)height, pace);
        if (opened <= 0) return opened;
    }
    VkResult result = vkAcquireNextImageKHR(device, p->swapchain, UINT64_MAX, p->acquired, VK_NULL_HANDLE, &p->index);
    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) p->rebuild = 1;
    if (result == VK_ERROR_OUT_OF_DATE_KHR) return 0;
    return result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR ? 1 : -1;
}

int m0_vk_swapchain_present(M0VkSwapchain *p, VkQueue queue)
{
    const VkPresentInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &p->ready[p->index],
        .swapchainCount = 1, .pSwapchains = &p->swapchain, .pImageIndices = &p->index,
    };
    VkResult result = vkQueuePresentKHR(queue, &info);
    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) {
        p->rebuild = 1;
        return 1;
    }
    return result == VK_SUCCESS;
}

void m0_vk_swapchain_begin(const M0VkSwapchain *p, VkCommandBuffer cmd)
{
    const VkClearValue black = { .color = { .float32 = {0, 0, 0, 1} } };
    const VkRenderPassBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = p->pass, .framebuffer = p->targets[p->index],
        .renderArea = { {0, 0}, p->extent }, .clearValueCount = 1, .pClearValues = &black };
    vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
}
