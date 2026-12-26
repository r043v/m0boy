#include "saturn_present.h"
#if __has_include("../host/pc_frontend.h")
#include "../host/pc_frontend.h"
#else
#include "../../consoles/pc/pc_frontend.h"
#endif

#include "saturn_present_vert_spirv.h"
#include "saturn_present_frag_spirv.h"

#include <SDL_vulkan.h>
#include <stdlib.h>
#include <string.h>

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

void saturn_present_close(SaturnPresent *p, VkInstance instance, VkDevice device)
{
    if (device) {
        close_swapchain(p, device);
        vkDestroySemaphore(device, p->acquired, NULL);
        vkDestroyPipeline(device, p->pipeline, NULL);
        vkDestroyPipelineLayout(device, p->layout, NULL);
        vkDestroyRenderPass(device, p->pass, NULL);
        vkDestroyDescriptorPool(device, p->pool, NULL);
        vkDestroyDescriptorSetLayout(device, p->bindings, NULL);
    }
    if (p->surface) vkDestroySurfaceKHR(instance, p->surface, NULL);
    if (p->window) {
        SDL_DestroyWindow(p->window);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }
}

typedef struct { uint32_t size, first; int32_t at[2], to[2]; uint32_t filtering, crt, lines; } Place;

int saturn_present_init(SaturnPresent *p, VkDevice device, const VkDescriptorBufferInfo pictures[2])
{
    const char *crt = getenv("SATURN_CRT");
    p->crt = crt ? atoi(crt) : 0;
    const char *aa = getenv("SATURN_AA");
    p->aa = aa && atoi(aa);
    const VkDescriptorSetLayoutBinding binding = { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    const VkDescriptorSetLayoutCreateInfo bindings = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &binding };
    const VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 };
    const VkDescriptorPoolCreateInfo pool = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 2, .poolSizeCount = 1, .pPoolSizes = &size };
    const VkPushConstantRange push = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Place) };
    const VkPipelineLayoutCreateInfo layout = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &p->bindings,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &push };
    const VkSemaphoreCreateInfo semaphore = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    if (vkCreateDescriptorSetLayout(device, &bindings, NULL, &p->bindings) != VK_SUCCESS ||
        vkCreateDescriptorPool(device, &pool, NULL, &p->pool) != VK_SUCCESS ||
        vkCreatePipelineLayout(device, &layout, NULL, &p->layout) != VK_SUCCESS) return 0;
    for (int i = 0; i < 2; ++i) {
        const VkDescriptorSetAllocateInfo set = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = p->pool,
            .descriptorSetCount = 1, .pSetLayouts = &p->bindings };
        if (vkAllocateDescriptorSets(device, &set, &p->sets[i]) != VK_SUCCESS) return 0;
        const VkDescriptorBufferInfo whole = { pictures[i].buffer ? pictures[i].buffer : pictures[0].buffer, 0, VK_WHOLE_SIZE };
        const VkWriteDescriptorSet write = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = p->sets[i], .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &whole };
        vkUpdateDescriptorSets(device, 1, &write, 0, NULL);
        p->first[i] = pictures[i].offset;
    }
    return vkCreateSemaphore(device, &semaphore, NULL, &p->acquired) == VK_SUCCESS;
}

/* The pass and its pipeline depend on the window's format only. */
static int open_pass(SaturnPresent *p, VkDevice device, VkFormat format)
{
    if (p->pipeline && p->format == format) return 1;
    vkDestroyPipeline(device, p->pipeline, NULL);
    vkDestroyRenderPass(device, p->pass, NULL);
    p->pipeline = VK_NULL_HANDLE;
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

    VkShaderModule modules[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
    const VkShaderModuleCreateInfo code[2] = {
        { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof saturn_present_vert_spirv, .pCode = saturn_present_vert_spirv },
        { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof saturn_present_frag_spirv, .pCode = saturn_present_frag_spirv } };
    int ok = vkCreateShaderModule(device, &code[0], NULL, &modules[0]) == VK_SUCCESS &&
             vkCreateShaderModule(device, &code[1], NULL, &modules[1]) == VK_SUCCESS;
    const VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = modules[0], .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = modules[1], .pName = "main" } };
    const VkPipelineVertexInputStateCreateInfo input = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    const VkPipelineInputAssemblyStateCreateInfo assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    const VkPipelineViewportStateCreateInfo viewport = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1 };
    const VkPipelineRasterizationStateCreateInfo raster = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1 };
    const VkPipelineMultisampleStateCreateInfo samples = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    const VkPipelineColorBlendAttachmentState opaque = { .colorWriteMask = 15 };
    const VkPipelineColorBlendStateCreateInfo blending = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &opaque };
    const VkDynamicState moving[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    const VkPipelineDynamicStateCreateInfo dynamic = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = moving };
    const VkGraphicsPipelineCreateInfo pipeline = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = stages, .pVertexInputState = &input,
        .pInputAssemblyState = &assembly, .pViewportState = &viewport, .pRasterizationState = &raster, .pMultisampleState = &samples,
        .pColorBlendState = &blending, .pDynamicState = &dynamic, .layout = p->layout, .renderPass = p->pass };
    ok = ok && vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipeline, NULL, &p->pipeline) == VK_SUCCESS;
    vkDestroyShaderModule(device, modules[0], NULL);
    vkDestroyShaderModule(device, modules[1], NULL);
    return ok;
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
            if (!(props.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) continue;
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
    /* the display's refresh is waited for, unless SATURN_VSYNC=0 (or mailbox) or an unpaced run asks otherwise */
    const char *sync = getenv("SATURN_VSYNC");
    const int mailbox = sync && !strcmp(sync, "mailbox");
    if ((sync ? strcmp(sync, "0") && !mailbox : !getenv("DEEPEEL_NO_PACE")) ||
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

static int open_swapchain(SaturnPresent *p, VkPhysicalDevice physical, VkDevice device, uint32_t family)
{
    int w, h;
    SDL_Vulkan_GetDrawableSize(p->window, &w, &h);
    if (w <= 0 || h <= 0) return 0;
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR format;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, p->surface, &caps) != VK_SUCCESS ||
        !(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) || !choose_format(p, physical, &format)) return -1;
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
        .imageExtent = extent, .imageArrayLayers = 1, .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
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

SDL_Rect saturn_present_place(const SaturnPresent *p, uint32_t w, uint32_t h, double aspect)
{
    return pc_display_place((PcDisplay)p->mode, (int)p->extent.width, (int)p->extent.height, (int)w, (int)h, aspect);
}

/* The lines of the machine's picture within one enlarged by a whole factor. */
static uint32_t picture_lines(uint32_t h)
{
    static const uint16_t heights[3] = {224, 240, 256};
    for (int i = 0; i < 3; i++) if (!(h % heights[i])) return heights[i];
    return h;
}

void saturn_present_record(SaturnPresent *p, VkCommandBuffer cmd, int enlarged,
                              uint32_t w, uint32_t h, double aspect, int display_on)
{
    // Pixel aspect varies with TVMD. Keep the display aspect stable.
    const SDL_Rect at = saturn_present_place(p, w, h, aspect);
    const VkClearValue black = { .color = { .float32 = {0, 0, 0, 1} } };
    const VkRenderPassBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = p->pass, .framebuffer = p->targets[p->index],
        .renderArea = { {0, 0}, p->extent }, .clearValueCount = 1, .pClearValues = &black };
    vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
    /* the picture's place, cut to the window */
    const int32_t x = SDL_max(at.x, 0), y = SDL_max(at.y, 0);
    const int32_t right = SDL_min(at.x + at.w, (int)p->extent.width), bottom = SDL_min(at.y + at.h, (int)p->extent.height);
    if (display_on && right > x && bottom > y) {
        const VkViewport viewport = { 0, 0, (float)p->extent.width, (float)p->extent.height, 0, 1 };
        const VkRect2D scissor = { {x, y}, {(uint32_t)(right - x), (uint32_t)(bottom - y)} };
        const int shrunk = (int)w > at.w || (int)h > at.h;
        const Place place = {
            .size = w | h << 16, .first = (uint32_t)(p->first[enlarged] / 4), .at = {at.x, at.y}, .to = {at.w, at.h},
            .filtering = shrunk ? (p->aa ? 3u : 1u) : p->edges ? 2u : 0u, .lines = picture_lines(h) };
        /* scan lines need two window rows a line at least, or they beat against the pixels */
        const Place shown = { .size = place.size, .first = place.first, .at = {at.x, at.y}, .to = {at.w, at.h}, .filtering = place.filtering,
            .crt = (uint32_t)at.h >= 2u * place.lines ? (uint32_t)p->crt : 0u, .lines = place.lines };
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, 0, 1, &p->sets[enlarged], 0, NULL);
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        vkCmdPushConstants(cmd, p->layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof shown, &shown);
        vkCmdDraw(cmd, 3, 1, 0, 0);
    }
    vkCmdEndRenderPass(cmd);
    p->source_valid = 1;        /* the window has the current picture */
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
