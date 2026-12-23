#include "saturn_present.h"
#if __has_include("../host/pc_frontend.h")
#include "../host/pc_frontend.h"
#else
#include "../../consoles/pc/pc_frontend.h"
#endif

#include <SDL_vulkan.h>
#include <stdlib.h>

int saturn_present_window(SaturnPresent *p, const char *title)
{
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) return 0;
    p->window = pc_window_open(title, 640, 480,
                                 SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    p->mode = pc_display_default(PC_DISPLAY_FIT);
    if (!p->window) SDL_QuitSubSystem(SDL_INIT_VIDEO);
    return p->window != NULL;
}

static void close_swapchain(SaturnPresent *p, VkDevice device)
{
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

void saturn_present_close(SaturnPresent *p, VkInstance instance, VkDevice device)
{
    if (device) {
        close_swapchain(p, device);
        vkDestroySemaphore(device, p->acquired, NULL);
        vkDestroyImage(device, p->source, NULL);
        vkFreeMemory(device, p->memory, NULL);
    }
    if (p->surface) vkDestroySurfaceKHR(instance, p->surface, NULL);
    if (p->window) {
        SDL_DestroyWindow(p->window);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }
}

int saturn_present_init(SaturnPresent *p, VkPhysicalDevice physical, VkDevice device, uint32_t width, uint32_t height)
{
    VkFormatProperties format;
    vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_B8G8R8A8_UNORM, &format);
    if (!(format.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) return 0;
    const VkImageCreateInfo image = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = {width, height, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (vkCreateImage(device, &image, NULL, &p->source) != VK_SUCCESS) return 0;
    VkMemoryRequirements requirements;
    VkPhysicalDeviceMemoryProperties types;
    vkGetImageMemoryRequirements(device, p->source, &requirements);
    vkGetPhysicalDeviceMemoryProperties(physical, &types);
    for (uint32_t i = 0; i < types.memoryTypeCount; ++i) {
        if (!(requirements.memoryTypeBits & (1u << i)) ||
            !(types.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
        const VkMemoryAllocateInfo allocation = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = requirements.size, .memoryTypeIndex = i,
        };
        if (vkAllocateMemory(device, &allocation, NULL, &p->memory) != VK_SUCCESS) continue;
        if (vkBindImageMemory(device, p->source, p->memory, 0) != VK_SUCCESS) return 0;
        const VkSemaphoreCreateInfo semaphore = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        return vkCreateSemaphore(device, &semaphore, NULL, &p->acquired) == VK_SUCCESS;
    }
    return 0;
}

static int choose_format(SaturnPresent *p, VkPhysicalDevice physical, VkSurfaceFormatKHR *out)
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
            if (!(props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) continue;
            *out = format;
            ok = 1;
            break;
        }
    }
    free(formats);
    return ok;
}

static VkPresentModeKHR choose_present_mode(VkPhysicalDevice physical, VkSurfaceKHR surface)
{
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    uint32_t count = 0;
    if (!getenv("DEEPEEL_NO_PACE") ||
        vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &count, NULL) != VK_SUCCESS ||
        !count) return mode;
    VkPresentModeKHR *modes = calloc(count, sizeof *modes);
    if (!modes) return mode;
    if (vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &count, modes) == VK_SUCCESS) {
        for (uint32_t i = 0; i < count; ++i) {
            if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) {
                mode = modes[i];
                break;
            }
            if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) mode = modes[i];
        }
    }
    free(modes);
    return mode;
}

static int open_swapchain(SaturnPresent *p, VkPhysicalDevice physical, VkDevice device, uint32_t family)
{
    int w, h;
    SDL_Vulkan_GetDrawableSize(p->window, &w, &h);
    if (w <= 0 || h <= 0) return 0;
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR format;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, p->surface, &caps) != VK_SUCCESS ||
        !(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) || !choose_format(p, physical, &format)) return -1;
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        extent.width = SDL_clamp((uint32_t)w, caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = SDL_clamp((uint32_t)h, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (!extent.width || !extent.height) return 0;

    VkCompositeAlphaFlagBitsKHR alpha = caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
        ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : caps.supportedCompositeAlpha & -caps.supportedCompositeAlpha;
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    const VkSwapchainCreateInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = p->surface,
        .minImageCount = count, .imageFormat = format.format, .imageColorSpace = format.colorSpace,
        .imageExtent = extent, .imageArrayLayers = 1, .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .queueFamilyIndexCount = 1, .pQueueFamilyIndices = &family,
        .preTransform = caps.currentTransform, .compositeAlpha = alpha,
        .presentMode = choose_present_mode(physical, p->surface),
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
    p->swapped = format.format == VK_FORMAT_R8G8B8A8_UNORM;
    p->rebuild = 0;
    return 1;
}

int saturn_present_acquire(SaturnPresent *p, VkPhysicalDevice physical, VkDevice device, uint32_t family)
{
    if (p->rebuild || !p->swapchain) {
        if (p->swapchain) {
            if (vkDeviceWaitIdle(device) != VK_SUCCESS) return -1;
            close_swapchain(p, device);
        }
        int opened = open_swapchain(p, physical, device, family);
        if (opened <= 0) return opened;
    }
    VkResult result = vkAcquireNextImageKHR(device, p->swapchain, UINT64_MAX, p->acquired, VK_NULL_HANDLE, &p->index);
    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) p->rebuild = 1;
    if (result == VK_ERROR_OUT_OF_DATE_KHR) return 0;
    return result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR ? 1 : -1;
}

static void transition(VkCommandBuffer cmd, VkImage image, VkImageLayout old_layout, VkImageLayout new_layout,
                       VkAccessFlags src, VkAccessFlags dst, VkPipelineStageFlags from, VkPipelineStageFlags to)
{
    const VkImageMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = src, .dstAccessMask = dst,
        .oldLayout = old_layout, .newLayout = new_layout, .image = image,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    vkCmdPipelineBarrier(cmd, from, to, 0, 0, NULL, 0, NULL, 1, &barrier);
}

SDL_Rect saturn_present_place(const SaturnPresent *p, uint32_t w, uint32_t h, double aspect)
{
    return pc_display_place((PcDisplay)p->mode, (int)p->extent.width, (int)p->extent.height, (int)w, (int)h, aspect);
}

/* `sharp`: the picture already at its size in the window (saturn_present_place(), inside it), or none. */
void saturn_present_record(SaturnPresent *p, VkCommandBuffer cmd, VkBuffer frame,
                              VkDeviceSize offset, uint32_t w, uint32_t h, double aspect, int display_on, VkBuffer sharp)
{
    const VkImage destination = p->images[p->index];
    // Pixel aspect varies with TVMD. Keep the display aspect stable.
    const int32_t ww = (int32_t)p->extent.width, wh = (int32_t)p->extent.height;
    const SDL_Rect at = saturn_present_place(p, w, h, aspect);
    const int bars = at.w < ww || at.h < wh;
    // a blit must stay inside the window: what goes past it is cut from the source
    const int32_t cx = at.w > ww ? (int32_t)((int64_t)w * (at.w - ww) / 2 / at.w) : 0;
    const int32_t cy = at.h > wh ? (int32_t)((int64_t)h * (at.h - wh) / 2 / at.h) : 0;

    if (display_on && sharp) p->source_valid = p->source_skipped = 1;
    else if (display_on && !p->source_valid) {
        p->source_skipped = 0;
        transition(cmd, p->source, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        const VkBufferImageCopy copy = {
            .bufferOffset = offset, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageExtent = {w, h, 1},
        };
        vkCmdCopyBufferToImage(cmd, frame, p->source, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        transition(cmd, p->source, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        p->source_valid = 1;
    }

    // Chain the layout transition to the swapchain acquire wait at the transfer stage.
    transition(cmd, destination, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    if (!display_on || bars) {
        const VkClearColorValue black = { .float32 = {0, 0, 0, 1} };
        const VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(cmd, destination, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
    }
    if (display_on) {
        if (bars)
            transition(cmd, destination, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        const int32_t x = SDL_max(at.x, 0), y = SDL_max(at.y, 0);
        const VkBufferImageCopy whole = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageOffset = {x, y, 0},
            .imageExtent = {(uint32_t)at.w, (uint32_t)at.h, 1},
        };
        const VkImageBlit blit = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = {{cx, cy, 0}, {(int32_t)w - cx, (int32_t)h - cy, 1}},
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = {{x, y, 0}, {x + SDL_min(at.w, ww), y + SDL_min(at.h, wh), 1}},
        };
        if (sharp) vkCmdCopyBufferToImage(cmd, sharp, destination, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &whole);
        else vkCmdBlitImage(cmd, p->source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       destination, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                       (int)w > at.w || (int)h > at.h ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);   // smaller than the picture: no dropped rows
    }
    transition(cmd, destination, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
               VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
}

int saturn_present_submit(SaturnPresent *p, VkQueue queue)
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
