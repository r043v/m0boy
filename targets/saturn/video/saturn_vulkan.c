#include "saturn_vulkan.h"
#include "saturn_vdp.h"
#include "saturn_capture_spirv.h"
#include "saturn_vdp1_spirv.h"
#include "saturn_vdp2_spirv.h"

#ifdef SATURN_VULKAN_PRESENT
#include "saturn_present.h"
#include <SDL_vulkan.h>
#endif

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>

enum {
    VIDEO_BYTES = 0x80000 + 0x1000 + sizeof(((Saturn *)0)->view.lines),
    VDP1_BYTES = 0x80000,
    SPRITE_BYTES = 512 * 256 * 2,   // one VDP1 framebuffer, the big-endian bus bytes the composition shader reads
    UPLOAD_PAGE = 4096,
    UPLOAD_REGIONS = (VIDEO_BYTES + VDP1_BYTES + SPRITE_BYTES) / UPLOAD_PAGE + 5,
    FRAME_BYTES = SATURN_VDP_MAX_W * SATURN_VDP_MAX_H * sizeof(uint32_t),
    HOST_ARGB = 1u << 0,
    HOST_RGB = 1u << 1,
    HOST_SPRITES = 1u << 2,
};

struct SaturnVulkan {
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    VkQueue queue;
    VkBuffer buffer, staging;
    VkDeviceMemory memory, staging_memory;
    uint8_t *mapped;
    uint8_t shadow[VIDEO_BYTES + VDP1_BYTES + SPRITE_BYTES];
    int uploaded_vdp1, uploaded_vdp1_vram, uploaded_register_bytes, frame_valid, rgb_valid, in_flight;
    unsigned host_valid, resident_vdp1, synced_vdp1;
    unsigned sprite_bank;
    VkDeviceSize sprite_offset, frame_offset, vdp1_offset;
    VkDescriptorSetLayout bindings;
    VkDescriptorPool descriptors;
    VkDescriptorSet set;
    VkPipelineLayout layout;
    VkPipeline vdp1, vdp2, capture;
    VkCommandPool commands;
    VkCommandBuffer command;
    VkFence fence;
#ifdef SATURN_VULKAN_PRESENT
    SaturnPresent present;
    uint32_t family;
#endif
};

static int open_device(SaturnVulkan *v, uint32_t *family)
{
    VkInstanceCreateInfo instance = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
#ifdef SATURN_VULKAN_PRESENT
    const char **extensions = NULL;
    if (v->present.window) {
        unsigned count = 0;
        if (!SDL_Vulkan_GetInstanceExtensions(v->present.window, &count, NULL)) return 0;
        extensions = calloc(count, sizeof *extensions);
        if (!extensions) return 0;
        if (!SDL_Vulkan_GetInstanceExtensions(v->present.window, &count, extensions)) {
            free(extensions);
            return 0;
        }
        instance.enabledExtensionCount = count;
        instance.ppEnabledExtensionNames = extensions;
    }
#endif
    VkResult created = vkCreateInstance(&instance, NULL, &v->instance);
#ifdef SATURN_VULKAN_PRESENT
    free(extensions);
    if (created == VK_SUCCESS && v->present.window &&
        !SDL_Vulkan_CreateSurface(v->present.window, v->instance, &v->present.surface)) return 0;
#endif
    if (created != VK_SUCCESS) return 0;

    uint32_t count = 0;
    if (vkEnumeratePhysicalDevices(v->instance, &count, NULL) != VK_SUCCESS || !count) return 0;
    VkPhysicalDevice *devices = calloc(count, sizeof *devices);
    if (!devices) return 0;
    int score = 0;
    if (vkEnumeratePhysicalDevices(v->instance, &count, devices) == VK_SUCCESS) {
        for (uint32_t i = 0; i < count; ++i) {
            VkPhysicalDeviceProperties props;
            vkGetPhysicalDeviceProperties(devices[i], &props);
            int rank = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 :
                       props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? 1 : 2;
            VkPhysicalDeviceFeatures features;
            vkGetPhysicalDeviceFeatures(devices[i], &features);
            if (rank <= score || !features.shaderFloat64) continue;
            uint32_t families = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &families, NULL);
            VkQueueFamilyProperties *queues = calloc(families, sizeof *queues);
            if (!queues) continue;
            vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &families, queues);
            for (uint32_t j = 0; j < families; ++j) {
                if (!queues[j].queueCount || !(queues[j].queueFlags & VK_QUEUE_COMPUTE_BIT)) continue;
#ifdef SATURN_VULKAN_PRESENT
                if (v->present.surface) {
                    VkBool32 supported = VK_FALSE;
                    if (!(queues[j].queueFlags & VK_QUEUE_GRAPHICS_BIT) ||
                        vkGetPhysicalDeviceSurfaceSupportKHR(devices[i], j, v->present.surface, &supported) != VK_SUCCESS ||
                        !supported) continue;
                }
#endif
                v->physical = devices[i];
                *family = j;
                score = rank;
                break;
            }
            free(queues);
        }
    }
    free(devices);
    if (!score) return 0;

    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo queue = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = *family, .queueCount = 1, .pQueuePriorities = &priority,
    };
    const VkPhysicalDeviceFeatures features = { .shaderFloat64 = VK_TRUE };
    VkDeviceCreateInfo device = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue, .pEnabledFeatures = &features,
    };
#ifdef SATURN_VULKAN_PRESENT
    const char *swapchain = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    if (v->present.surface) {
        device.enabledExtensionCount = 1;
        device.ppEnabledExtensionNames = &swapchain;
        v->family = *family;
    }
#endif
    if (vkCreateDevice(v->physical, &device, NULL, &v->device) != VK_SUCCESS) return 0;
    vkGetDeviceQueue(v->device, *family, 0, &v->queue);
    return 1;
}

static VkDeviceSize align_offset(VkDeviceSize size, VkDeviceSize alignment)
{
    return (size + alignment - 1) & ~(alignment - 1);
}

static int allocate_buffer(SaturnVulkan *v, VkDeviceSize size, VkBufferUsageFlags usage,
                           VkMemoryPropertyFlags properties, VkBuffer *buffer, VkDeviceMemory *memory)
{
    const VkBufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
        .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    if (vkCreateBuffer(v->device, &info, NULL, buffer) != VK_SUCCESS) return 0;

    VkMemoryRequirements requirements;
    VkPhysicalDeviceMemoryProperties types;
    vkGetBufferMemoryRequirements(v->device, *buffer, &requirements);
    vkGetPhysicalDeviceMemoryProperties(v->physical, &types);
    for (uint32_t i = 0; i < types.memoryTypeCount; ++i) {
        if (!(requirements.memoryTypeBits & (1u << i)) ||
            (types.memoryTypes[i].propertyFlags & properties) != properties) continue;
        const VkMemoryAllocateInfo allocation = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = requirements.size, .memoryTypeIndex = i,
        };
        if (vkAllocateMemory(v->device, &allocation, NULL, memory) != VK_SUCCESS) continue;
        return vkBindBufferMemory(v->device, *buffer, *memory, 0) == VK_SUCCESS;
    }
    return 0;
}

static int open_buffer(SaturnVulkan *v)
{
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(v->physical, &props);
    VkDeviceSize alignment = props.limits.minStorageBufferOffsetAlignment;
    v->sprite_offset = align_offset(VIDEO_BYTES, alignment);
    v->frame_offset = align_offset(v->sprite_offset + 3 * SPRITE_BYTES, alignment);
    v->vdp1_offset = align_offset(v->frame_offset + FRAME_BYTES + SATURN_VULKAN_CAPTURE_BYTES, alignment);
    VkDeviceSize size = v->vdp1_offset + VDP1_BYTES;
    const VkBufferUsageFlags transfer = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    const VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkMemoryPropertyFlags cached = coherent | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    void *mapped;
    if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
        // Prefer CPU-cached memory: the readback memcpy of the frame/capture reads this mapping every frame and uncached
        // (write-combined) reads are an order of magnitude slower.
        if ((allocate_buffer(v, size, transfer | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                             cached | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &v->buffer, &v->memory) ||
             allocate_buffer(v, size, transfer | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                             coherent | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &v->buffer, &v->memory)) &&
            vkMapMemory(v->device, v->memory, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS) {
            v->mapped = mapped;
            return 1;
        }
        vkDestroyBuffer(v->device, v->buffer, NULL);
        vkFreeMemory(v->device, v->memory, NULL);
        v->buffer = VK_NULL_HANDLE;
        v->memory = VK_NULL_HANDLE;
    }
    if (!allocate_buffer(v, size, transfer | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &v->buffer, &v->memory) ||
        !(allocate_buffer(v, size, transfer, cached, &v->staging, &v->staging_memory) ||
          allocate_buffer(v, size, transfer, coherent, &v->staging, &v->staging_memory))) return 0;
    if (vkMapMemory(v->device, v->staging_memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) return 0;
    v->mapped = mapped;
    return 1;
}

static int open_descriptors(SaturnVulkan *v)
{
    VkDescriptorSetLayoutBinding bindings[4] = {0};
    for (uint32_t i = 0; i < 4; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    const VkDescriptorSetLayoutCreateInfo layout = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 4, .pBindings = bindings,
    };
    if (vkCreateDescriptorSetLayout(v->device, &layout, NULL, &v->bindings) != VK_SUCCESS) return 0;

    const VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4 };
    const VkDescriptorPoolCreateInfo pool = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &size,
    };
    if (vkCreateDescriptorPool(v->device, &pool, NULL, &v->descriptors) != VK_SUCCESS) return 0;
    const VkDescriptorSetAllocateInfo set = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = v->descriptors, .descriptorSetCount = 1, .pSetLayouts = &v->bindings,
    };
    if (vkAllocateDescriptorSets(v->device, &set, &v->set) != VK_SUCCESS) return 0;

    const VkDescriptorBufferInfo buffers[] = {
        { v->buffer, 0, VIDEO_BYTES },
        { v->buffer, v->sprite_offset, 3 * SPRITE_BYTES },
        { v->buffer, v->frame_offset, FRAME_BYTES + SATURN_VULKAN_CAPTURE_BYTES },
        { v->buffer, v->vdp1_offset, VDP1_BYTES },
    };
    VkWriteDescriptorSet writes[4] = {0};
    for (uint32_t i = 0; i < 4; ++i) {
        writes[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = v->set, .dstBinding = i,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &buffers[i],
        };
    }
    vkUpdateDescriptorSets(v->device, 4, writes, 0, NULL);
    return 1;
}

static int create_pipeline(SaturnVulkan *v, const uint32_t *code, size_t size, VkPipeline *out)
{
    const VkShaderModuleCreateInfo shader = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = size, .pCode = code,
    };
    VkShaderModule module;
    if (vkCreateShaderModule(v->device, &shader, NULL, &module) != VK_SUCCESS) return 0;
    const VkComputePipelineCreateInfo pipeline = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = v->layout,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main",
        },
    };
    VkResult result = vkCreateComputePipelines(v->device, VK_NULL_HANDLE, 1, &pipeline, NULL, out);
    vkDestroyShaderModule(v->device, module, NULL);
    return result == VK_SUCCESS;
}

static int open_pipeline(SaturnVulkan *v, uint32_t family)
{
    const VkPushConstantRange push = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 4 * sizeof(uint32_t) };
    const VkPipelineLayoutCreateInfo layout = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
        .pSetLayouts = &v->bindings, .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
    };
    if (vkCreatePipelineLayout(v->device, &layout, NULL, &v->layout) != VK_SUCCESS) return 0;

    if (!create_pipeline(v, saturn_vdp1_spirv, sizeof saturn_vdp1_spirv, &v->vdp1) ||
        !create_pipeline(v, saturn_vdp2_spirv, sizeof saturn_vdp2_spirv, &v->vdp2) ||
        !create_pipeline(v, saturn_capture_spirv, sizeof saturn_capture_spirv, &v->capture)) return 0;

    const VkCommandPoolCreateInfo pool = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
    };
    if (vkCreateCommandPool(v->device, &pool, NULL, &v->commands) != VK_SUCCESS) return 0;
    const VkCommandBufferAllocateInfo command = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = v->commands, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
    };
    if (vkAllocateCommandBuffers(v->device, &command, &v->command) != VK_SUCCESS) return 0;
    const VkFenceCreateInfo fence = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    return vkCreateFence(v->device, &fence, NULL, &v->fence) == VK_SUCCESS;
}

static SaturnVulkan *create_video(const char *title)
{
    SaturnVulkan *v = calloc(1, sizeof *v);
    if (!v) return NULL;
#ifdef SATURN_VULKAN_PRESENT
    if (title && !saturn_present_window(&v->present, title)) {
        free(v);
        return NULL;
    }
#else
    if (title) {
        free(v);
        return NULL;
    }
#endif
    uint32_t family;
    if (open_device(v, &family) && open_buffer(v) && open_descriptors(v) && open_pipeline(v, family)) {
#ifdef SATURN_VULKAN_PRESENT
        if (!title || saturn_present_init(&v->present, v->physical, v->device)) return v;
#else
        return v;
#endif
    }
    saturn_vulkan_close(v);
    return NULL;
}

SaturnVulkan *saturn_vulkan_create(void)
{
    return create_video(NULL);
}

SaturnVulkan *saturn_vulkan_create_window(const char *title)
{
    return create_video(title);
}

int saturn_vulkan_window_closed(SaturnVulkan *v)
{
#ifdef SATURN_VULKAN_PRESENT
    if (v && v->present.window) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT || (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_ESCAPE)) return 1;
            if (event.type != SDL_WINDOWEVENT || event.window.windowID != SDL_GetWindowID(v->present.window))
                continue;
            switch (event.window.event) {
            case SDL_WINDOWEVENT_CLOSE: return 1;
            case SDL_WINDOWEVENT_SIZE_CHANGED: v->present.rebuild = 1; break;
            case SDL_WINDOWEVENT_EXPOSED:
            case SDL_WINDOWEVENT_RESTORED:
                v->present.refresh = 1;
                break;
            }
        }
    }
#else
    (void)v;
#endif
    return 0;
}

void saturn_vulkan_window_title(SaturnVulkan *v, const char *title)
{
#ifdef SATURN_VULKAN_PRESENT
    if (v && v->present.window) SDL_SetWindowTitle(v->present.window, title);
#else
    (void)v;
    (void)title;
#endif
}

void saturn_vulkan_close(SaturnVulkan *v)
{
    if (!v) return;
    if (v->device) vkDeviceWaitIdle(v->device);
#ifdef SATURN_VULKAN_PRESENT
    saturn_present_close(&v->present, v->instance, v->device);
#endif
    if (v->device) {
        vkDestroyFence(v->device, v->fence, NULL);
        vkDestroyCommandPool(v->device, v->commands, NULL);
        vkDestroyPipeline(v->device, v->vdp1, NULL);
        vkDestroyPipeline(v->device, v->vdp2, NULL);
        vkDestroyPipeline(v->device, v->capture, NULL);
        vkDestroyPipelineLayout(v->device, v->layout, NULL);
        vkDestroyDescriptorPool(v->device, v->descriptors, NULL);
        vkDestroyDescriptorSetLayout(v->device, v->bindings, NULL);
        if (v->mapped) vkUnmapMemory(v->device, v->staging ? v->staging_memory : v->memory);
        vkDestroyBuffer(v->device, v->buffer, NULL);
        vkDestroyBuffer(v->device, v->staging, NULL);
        vkFreeMemory(v->device, v->staging_memory, NULL);
        vkFreeMemory(v->device, v->memory, NULL);
        vkDestroyDevice(v->device, NULL);
    }
    if (v->instance) vkDestroyInstance(v->instance, NULL);
    free(v);
}

static void upload_bytes(uint8_t *dst, const uint8_t *src, size_t size)
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    for (size_t i = 0; i < size; i += 4) {
        uint32_t word = src[i] | (uint32_t)src[i + 1] << 8 |
                        (uint32_t)src[i + 2] << 16 | (uint32_t)src[i + 3] << 24;
        memcpy(dst + i, &word, sizeof word);
    }
#else
    memcpy(dst, src, size);
#endif
}

static uint32_t upload_changed(SaturnVulkan *v, const uint8_t *bytes, size_t size, int uploaded,
                               uint8_t *shadow, VkDeviceSize offset, VkBufferCopy *regions)
{
    uint32_t count = 0;
    for (size_t page = 0; page < size; page += UPLOAD_PAGE) {
        size_t length = size - page < UPLOAD_PAGE ? size - page : UPLOAD_PAGE;
        if (uploaded && !memcmp(shadow + page, bytes + page, length)) continue;
        memcpy(shadow + page, bytes + page, length);
        upload_bytes(v->mapped + offset + page, bytes + page, length);
        if (count && regions[count - 1].srcOffset + regions[count - 1].size == offset + page)
            regions[count - 1].size += length;
        else
            regions[count++] = (VkBufferCopy){ offset + page, offset + page, length };
    }
    return count;
}

static uint64_t render_mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int render(SaturnVulkan *v, const Saturn *s, uint16_t *sprites,
                  uint32_t *argb, uint8_t *rgb, unsigned *width, unsigned *height)
{
    const uint64_t render_ns = render_mono_ns();
    const SaturnState *state = &s->state;
    const unsigned tvmd = (state->vdp2_regs[0] << 8) | state->vdp2_regs[1];
    const unsigned vres = (tvmd >> 4) & 3;
    const unsigned visible = state->vdp1_draw_fb ^ 1u;
    const unsigned bank = v->resident_vdp1 & (1u << visible) ? 1u + visible : 0u;
    const VkDeviceSize sprite_offset = v->sprite_offset + bank * SPRITE_BYTES;
    const uint32_t dimensions[] = {
        ((tvmd & 1) ? 352u : 320u) * ((tvmd & 2) ? 2u : 1u),
        (vres == 0 ? 224u : vres == 1 ? 240u : 256u) * ((tvmd & 0xc0) == 0xc0 ? 2u : 1u),
        bank * SPRITE_BYTES / sizeof(uint32_t),
        s->view.valid ? sizeof s->view.lines[0] / sizeof(uint32_t) : 0,
    };
    const size_t frame_size = (size_t)dimensions[0] * dimensions[1] * sizeof *argb;
    if (v->in_flight) {
        if (vkWaitForFences(v->device, 1, &v->fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) return 0;
        v->in_flight = 0;
    }
    int presenting = 0, window = 0;
#ifdef SATURN_VULKAN_PRESENT
    window = v->present.surface != VK_NULL_HANDLE;
#endif
    const int display_on = (tvmd & 0x8000) != 0;
    const unsigned host_requested = (argb && display_on ? HOST_ARGB : 0) |
                                    (rgb && display_on ? HOST_RGB : 0) |
                                    (sprites ? HOST_SPRITES : 0);
    const VkDeviceSize rgb_offset = v->frame_offset + FRAME_BYTES;
    if (argb && !display_on) memset(argb, 0, frame_size);
    if (rgb && !display_on) memset(rgb, 0, SATURN_VULKAN_CAPTURE_BYTES);
    if (!host_requested && !window) goto finish;
    VkBufferCopy upload[UPLOAD_REGIONS];
    uint32_t uploads = 0;
    if (display_on) {
        const size_t vram_size = sizeof state->vdp2;
        const size_t cram_size = sizeof state->cram;
        saturn_display_begin((Saturn *)s);
        uploads += upload_changed(v, state->vdp2, vram_size, v->uploaded_register_bytes, v->shadow, 0, upload + uploads);
        uploads += upload_changed(v, state->cram, cram_size, v->uploaded_register_bytes, v->shadow + vram_size, vram_size, upload + uploads);
        // A restored state without display history uses the same registers on every line.
        const size_t reg_size = s->view.valid ? sizeof s->view.lines : sizeof s->view.lines[0];
        const uint8_t *regs = s->view.valid ? (const uint8_t *)s->view.lines : state->vdp2_regs;
        uploads += upload_changed(v, regs, reg_size, v->uploaded_register_bytes == (int)reg_size,
                                  v->shadow + vram_size + cram_size, vram_size + cram_size, upload + uploads);
        saturn_display_end((Saturn *)s);
        v->uploaded_register_bytes = (int)reg_size;
    }
    const int vdp2_changed = uploads != 0;
    uint32_t sprite_uploads = 0;
    if ((display_on || sprites) && !bank) {
        sprite_uploads = upload_changed(v, state->framebuffer[visible], SPRITE_BYTES, v->uploaded_vdp1,
                                        v->shadow + VIDEO_BYTES + VDP1_BYTES, sprite_offset, upload + uploads);
        v->uploaded_vdp1 = 1;
    }
    uploads += sprite_uploads;
    const int sprite_changed = sprite_uploads || v->sprite_bank != bank;
    v->sprite_bank = bank;
    const int compose = display_on && (!v->frame_valid || vdp2_changed || sprite_changed);
    if (sprite_changed) {
        v->frame_valid = 0;
        v->host_valid &= ~HOST_SPRITES;
    }
    if (compose) {
        v->rgb_valid = 0;
        v->host_valid &= ~(HOST_ARGB | HOST_RGB);
#ifdef SATURN_VULKAN_PRESENT
        v->present.source_valid = 0;
#endif
    }
#ifdef SATURN_VULKAN_PRESENT
    if (window && (compose || !v->present.displayed || v->present.display_on != display_on ||
                   v->present.refresh || v->present.rebuild)) {
        presenting = saturn_present_acquire(&v->present, v->physical, v->device, v->family);
        if (presenting < 0) return 0;
        if (!presenting) v->present.refresh = 1;
    }
#endif
    const unsigned readback = host_requested & ~v->host_valid;
    const int pack = (host_requested & HOST_RGB) && !v->rgb_valid;
    if (!uploads && !compose && !readback && !presenting) goto finish;

    if (vkResetCommandPool(v->device, v->commands, 0) != VK_SUCCESS ||
        vkResetFences(v->device, 1, &v->fence) != VK_SUCCESS) return 0;
    const VkCommandBufferBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (vkBeginCommandBuffer(v->command, &begin) != VK_SUCCESS) return 0;
    // Queue submission makes coherent host writes visible to the shaders.
    if (v->staging && uploads) {
        vkCmdCopyBuffer(v->command, v->staging, v->buffer, uploads, upload);
        const VkMemoryBarrier upload_barrier = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        };
        vkCmdPipelineBarrier(v->command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 1, &upload_barrier, 0, NULL, 0, NULL);
    }
    if (sprite_uploads || compose || pack)
        vkCmdBindDescriptorSets(v->command, VK_PIPELINE_BIND_POINT_COMPUTE, v->layout, 0, 1, &v->set, 0, NULL);
    if (compose) {
        vkCmdBindPipeline(v->command, VK_PIPELINE_BIND_POINT_COMPUTE, v->vdp2);
        vkCmdPushConstants(v->command, v->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof dimensions, dimensions);
        vkCmdDispatch(v->command, (dimensions[0] + 7) / 8, (dimensions[1] + 7) / 8, 1);
        v->frame_valid = 1;
    }
    const VkPipelineStageFlags output_stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    const VkAccessFlags output_writes = VK_ACCESS_SHADER_WRITE_BIT;
    if (pack) {
        const VkMemoryBarrier capture_input = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = output_writes, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        };
        vkCmdPipelineBarrier(v->command, output_stages, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 1, &capture_input, 0, NULL, 0, NULL);
        vkCmdBindPipeline(v->command, VK_PIPELINE_BIND_POINT_COMPUTE, v->capture);
        vkCmdPushConstants(v->command, v->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof dimensions, dimensions);
        vkCmdDispatch(v->command, 10, 28, 1);
        v->rgb_valid = 1;
    }
    int copy_to_present_image = 0;
#ifdef SATURN_VULKAN_PRESENT
    copy_to_present_image = presenting && display_on && !v->present.source_valid;
#endif
    if (copy_to_present_image || (v->staging && readback)) {
        const VkMemoryBarrier shader_output = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = output_writes, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        };
        vkCmdPipelineBarrier(v->command, output_stages, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 1, &shader_output, 0, NULL, 0, NULL);
    }
#ifdef SATURN_VULKAN_PRESENT
    if (presenting) saturn_present_record(&v->present, v->command, v->buffer, v->frame_offset,
                                             dimensions[0], dimensions[1], display_on);
#endif
    if (v->staging && readback) {
        VkBufferCopy download[3];
        uint32_t count = 0;
        if (readback & HOST_ARGB) download[count++] = (VkBufferCopy){ v->frame_offset, v->frame_offset, frame_size };
        if (readback & HOST_RGB) download[count++] = (VkBufferCopy){ rgb_offset, rgb_offset, SATURN_VULKAN_CAPTURE_BYTES };
        if (readback & HOST_SPRITES) download[count++] = (VkBufferCopy){ sprite_offset, sprite_offset, SPRITE_BYTES };
        vkCmdCopyBuffer(v->command, v->buffer, v->staging, count, download);
    }
    if (readback) {
        const VkMemoryBarrier readback = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = v->staging ? VK_ACCESS_TRANSFER_WRITE_BIT : output_writes,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        };
        vkCmdPipelineBarrier(v->command, v->staging ? VK_PIPELINE_STAGE_TRANSFER_BIT : output_stages,
                             VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &readback, 0, NULL, 0, NULL);
    }
    if (vkEndCommandBuffer(v->command) != VK_SUCCESS) return 0;
    VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &v->command,
    };
#ifdef SATURN_VULKAN_PRESENT
    const VkPipelineStageFlags acquire_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (presenting) {
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &v->present.acquired;
        submit.pWaitDstStageMask = &acquire_stage;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &v->present.ready[v->present.index];
    }
#endif
    if (vkQueueSubmit(v->queue, 1, &submit, v->fence) != VK_SUCCESS) return 0;
    v->in_flight = 1;
#ifdef SATURN_VULKAN_PRESENT
    if (presenting) {
        if (!saturn_present_submit(&v->present, v->queue)) return 0;
        v->present.displayed = 1;
        v->present.display_on = display_on;
        v->present.refresh = 0;
    }
#endif
    if (readback) {
        if (vkWaitForFences(v->device, 1, &v->fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) return 0;
        v->in_flight = 0;
        v->host_valid |= readback;
    }
finish:
    if (host_requested & HOST_ARGB) memcpy(argb, v->mapped + v->frame_offset, frame_size);
    if (host_requested & HOST_RGB) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        const uint32_t *words = (const uint32_t *)(v->mapped + rgb_offset);
        for (size_t i = 0; i < SATURN_VULKAN_CAPTURE_BYTES; ++i)
            rgb[i] = (uint8_t)(words[i / 4] >> ((i % 4) * 8));
#else
        memcpy(rgb, v->mapped + rgb_offset, SATURN_VULKAN_CAPTURE_BYTES);
#endif
    }
    if (host_requested & HOST_SPRITES) {
        const uint8_t *bytes = v->mapped + sprite_offset;
        for (size_t i = 0; i < 512 * 256; ++i) sprites[i] = (uint16_t)((bytes[i * 2] << 8) | bytes[i * 2 + 1]);
    }
    *width = dimensions[0];
    *height = dimensions[1];
    saturn_vdp2_report((Saturn *)s, dimensions[0], dimensions[1],
                       (double)(render_mono_ns() - render_ns) / 1000.0);
    return 1;
}

int saturn_vulkan_render(SaturnVulkan *v, const Saturn *s, uint16_t *sprites,
                           uint32_t *argb, unsigned *width, unsigned *height)
{
    return render(v, s, sprites, argb, NULL, width, height);
}

int saturn_vulkan_capture(SaturnVulkan *v, const Saturn *s, uint8_t rgb[SATURN_VULKAN_CAPTURE_BYTES])
{
    unsigned width, height;
    return render(v, s, NULL, NULL, rgb, &width, &height);
}

static int wait_commands(SaturnVulkan *v)
{
    if (!v->in_flight) return 1;
    if (vkWaitForFences(v->device, 1, &v->fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) return 0;
    v->in_flight = 0;
    return 1;
}

static int begin_commands(SaturnVulkan *v)
{
    const VkCommandBufferBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    return vkResetCommandPool(v->device, v->commands, 0) == VK_SUCCESS &&
           vkResetFences(v->device, 1, &v->fence) == VK_SUCCESS &&
           vkBeginCommandBuffer(v->command, &begin) == VK_SUCCESS;
}

static int submit_commands(SaturnVulkan *v)
{
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &v->command,
    };
    if (vkEndCommandBuffer(v->command) != VK_SUCCESS ||
        vkQueueSubmit(v->queue, 1, &submit, v->fence) != VK_SUCCESS) return 0;
    v->in_flight = 1;
    return 1;
}

int saturn_vulkan_draw_vdp1(SaturnVulkan *v, const uint8_t *vram, unsigned buffer, unsigned eos)
{
    if (!wait_commands(v) || !begin_commands(v)) return 0;
    VkBufferCopy input[VDP1_BYTES / UPLOAD_PAGE];
    const uint32_t count = upload_changed(v, vram, VDP1_BYTES, v->uploaded_vdp1_vram,
                                          v->shadow + VIDEO_BYTES, v->vdp1_offset, input);
    if (v->staging && count) {
        vkCmdCopyBuffer(v->command, v->staging, v->buffer, count, input);
        const VkMemoryBarrier upload = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        };
        vkCmdPipelineBarrier(v->command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 1, &upload, 0, NULL, 0, NULL);
    }

    const uint32_t draw[2] = { (1u + buffer) * SPRITE_BYTES / sizeof(uint32_t), eos != 0 };   // shader Draw block
    vkCmdBindDescriptorSets(v->command, VK_PIPELINE_BIND_POINT_COMPUTE, v->layout, 0, 1, &v->set, 0, NULL);
    vkCmdBindPipeline(v->command, VK_PIPELINE_BIND_POINT_COMPUTE, v->vdp1);
    vkCmdPushConstants(v->command, v->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof draw, draw);
    vkCmdDispatch(v->command, 8, 1, 1);
    const VkMemoryBarrier output = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_HOST_READ_BIT,
    };
    vkCmdPipelineBarrier(v->command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                         VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &output, 0, NULL, 0, NULL);
    if (!submit_commands(v)) return 0;
    v->uploaded_vdp1_vram = 1;
    v->resident_vdp1 |= 1u << buffer;
    v->synced_vdp1 &= ~(1u << buffer);
    if (v->sprite_bank == 1u + buffer) {
        v->frame_valid = 0;
        v->host_valid &= ~HOST_SPRITES;
    }
    return 1;
}

int saturn_vulkan_access_vdp1(SaturnVulkan *v, unsigned buffer,
                               uint8_t *framebuffer, SaturnVdp1Access access)
{
    const unsigned bit = 1u << buffer;
    if (!(v->resident_vdp1 & bit)) return 1;
    if (access != SATURN_VDP1_OVERWRITE && !(v->synced_vdp1 & bit)) {
        if (!wait_commands(v)) return 0;
        const VkDeviceSize offset = v->sprite_offset + (1u + buffer) * SPRITE_BYTES;
        if (v->staging) {
            if (!begin_commands(v)) return 0;
            const VkBufferCopy copy = { offset, offset, SPRITE_BYTES };
            vkCmdCopyBuffer(v->command, v->buffer, v->staging, 1, &copy);
            const VkMemoryBarrier readback = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            };
            vkCmdPipelineBarrier(v->command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                 0, 1, &readback, 0, NULL, 0, NULL);
            if (!submit_commands(v) || !wait_commands(v)) return 0;
        }
        memcpy(framebuffer, v->mapped + offset, SPRITE_BYTES);
        v->synced_vdp1 |= bit;
    }
    if (access != SATURN_VDP1_READ) v->resident_vdp1 &= ~bit;
    return 1;
}
