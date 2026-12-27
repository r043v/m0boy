#include "saturn_vulkan.h"
#include "saturn_vdp.h"
#include "saturn_capture_spirv.h"
#include "saturn_vdp1_native_spirv.h"
#include "saturn_vdp1_spirv.h"
#include "saturn_vdp1_rows_spirv.h"
#include "saturn_vdp1_shapes_spirv.h"
#include "saturn_vdp1_stops_spirv.h"
#include "saturn_vdp1_raster_vert_spirv.h"
#include "saturn_vdp1_raster_frag_spirv.h"
#include "saturn_vdp1_store_vert_spirv.h"
#include "saturn_vdp1_store_frag_spirv.h"
#include "saturn_vdp2_spirv.h"
#include "saturn_vdp2_raster_spirv.h"
#include "saturn_vdp2_fixed_spirv.h"
#include "saturn_vdp2_raster_fixed_spirv.h"

#ifdef SATURN_VULKAN_PRESENT
#include "saturn_present.h"
#if __has_include("../host/pc_frontend.h")
#include "../host/pc_frontend.h"
#else
#include "../../consoles/pc/pc_frontend.h"
#endif
#include <SDL_vulkan.h>
#endif

#ifdef _WIN32
#include <windows.h>
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>

enum {
    VIDEO_BYTES = 0x80000 + 0x1000 + sizeof(((Saturn *)0)->view.lines),
    VDP1_BYTES = 0x80000,
    SPRITE_BYTES = 512 * 256 * 2,   // one VDP1 framebuffer, the big-endian bus bytes the composition shader reads
    UPLOAD_PAGE = 4096,
    UPLOAD_REGIONS = (VIDEO_BYTES + VDP1_BYTES + 3 * SPRITE_BYTES) / UPLOAD_PAGE + 6,   // the last two: the woven picture
    FRAME_BYTES = SATURN_VDP_MAX_W * SATURN_VDP_MAX_H * sizeof(uint32_t),
    HOST_ARGB = 1u << 0,
    HOST_RGB = 1u << 1,
    HOST_SPRITES = 1u << 2,
};

// The enlarged picture: at most `scale` dots per Saturn dot and per side (large_scale() for the ones of a frame
// buffer).  Its buffer: the VDP1 frame buffers, one VDP1
// frame buffer of the ordinary size (what the bus just wrote), the composed frame.
#define LARGE_SPRITES(scale) ((scale) * (scale) * (unsigned)SPRITE_BYTES)
#define LARGE_PICTURES(v) (2u << (v)->smooth)       /* with `smooth`, then the frames between of both */
#define LARGE_PIXELS(v) ((v)->raster.on ? 0 : LARGE_PICTURES(v) * (VkDeviceSize)LARGE_SPRITES((v)->scale))   /* an image holds them */
/* In the enlarged picture's buffer: the pictures, large_store()'s scratch, then with SATURN_DEINTERLACE the woven picture. */
#define LARGE_WOVEN(v) (LARGE_PIXELS(v) + SPRITE_BYTES)
#define LARGE_INPUT(v) (LARGE_WOVEN(v) + ((v)->weave ? 2 * SPRITE_BYTES : 0))
#define LARGE_WIDTH(v) ((v)->scale * (SATURN_VDP_MAX_W + 4 * (v)->margin))
#define LARGE_FRAME(v) (LARGE_WIDTH(v) * (v)->scale * (unsigned)(SATURN_VDP_MAX_H * sizeof(uint32_t)))

static int queue_submit(SaturnVulkan *v, const VkSubmitInfo *submit, VkFence fence);
static int wait_commands(SaturnVulkan *v);
static int begin_commands(SaturnVulkan *v);
static int submit_commands(SaturnVulkan *v);
static int allocate_buffer(SaturnVulkan *v, VkDeviceSize size, VkBufferUsageFlags usage,
                           VkMemoryPropertyFlags properties, VkBuffer *buffer, VkDeviceMemory *memory);
static const char *wanted(const char *name, const char *best);
static void upload_bytes(uint8_t *dst, const uint8_t *src, size_t size);
static int create_pipeline(SaturnVulkan *v, const uint32_t *code, size_t size, uint32_t scale, uint32_t margin, VkPipeline *out);
#define PUSH_STAGES (VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT)
#define SATURN_VULKAN_VDP1_TYPES
#include "saturn_vulkan_vdp1.h"
static int mesh_alpha(void);
#include "saturn_vulkan_raster.h"
#include "saturn_vulkan_fixed.h"
#undef SATURN_VULKAN_VDP1_TYPES

struct SaturnVulkan {
    Fixed fixed;               // the compositor for the settings in use
    Raster raster;             // the enlarged picture by the GPU's rasteriser
    Shapes shapes;             // the VDP1 thread's device
    pthread_mutex_t submits;   // the queue: that thread and the caller's both submit
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    VkQueue queue;
    VkBuffer buffer, staging;
    VkDeviceMemory memory, staging_memory;
    uint8_t *mapped;
    uint8_t shadow[VIDEO_BYTES + VDP1_BYTES + SPRITE_BYTES];
    int uploaded_vdp1, uploaded_vdp1_vram, uploaded_register_bytes, frame_valid, rgb_valid, in_flight;
    // SATURN_DEINTERLACE: both fields of double interlace drawing, 512 lines, and behind them what was uploaded of it.
    uint8_t *weave;
    uint32_t weave_at[2];   // frame buffer change of each field's lines, plus one; 0: none
    int uploaded_weave, woven;
    unsigned host_valid, resident_vdp1, synced_vdp1;
    // Deferred GPU erases (1u << buffer set in erase_pending_mask): the automatic erase was recorded for
    // these buffers and lands in the next submission that touches the slot (a draw dispatch or the frame
    // composition), so the exchange never stalls on the compose that is still finishing.
    unsigned erase_pending_mask;
    struct { uint32_t push[4]; } erase_pending[2];
    unsigned sprite_bank;
    VkDeviceSize sprite_offset, frame_offset, vdp1_offset;
    VkDescriptorSetLayout bindings;
    VkDescriptorPool descriptors;
    VkDescriptorSet set;
    VkPipelineLayout layout;
    VkPipeline vdp1, vdp1_rows, vdp1_shapes, vdp2, capture, native;
    int native_gpu;                            // SATURN_VDP1_NATIVE=gpu (vdp1_native.comp)
    uint32_t lanes;                            // subgroup size asked for the VDP1's tiles, 0: the driver's
    unsigned scale, margin, smooth, filter;    // 1, 0, 0: no enlarged picture
    unsigned rotation;                         // SATURN_ROTATION=fine
    unsigned back;                             // dots per side of the VDP2's backgrounds, 0: as the picture
    int auto_back;                             // one dot a dot when that gives the same picture (fixed_unit())
    // SATURN_SCALE=auto: each frame of the VDP1 starts at `goal`, which follows the time the GPU takes.
    struct {
        int on;
        atomic_uint goal, of[2];                   // dots per side, now and in each frame buffer
        atomic_ullong busy;                        // GPU time, in ns
        uint64_t frame, busy_then;
        unsigned calm, heavy, patience, raised, shown, settle;
        unsigned most;                  // more dots than this would not show in the window; 0 unknown
        VkQueryPool stamps;                        // of the compositions
        int stamped;
        uint64_t composed[3];                      // DEEPEEL_SAT_VAUDIT: GPU time of the layers, the last enlargement, the copy
    } load;
    // What the screen showed last, for the frames between: how many frames in a row it had the same VDP1 frame buffer.
    struct {
        uint64_t frame;
        unsigned visible, held;
        int valid, fresh, between, shown;
        SmoothScreen vdp2;
    } screen;
    int large_valid, large_shown, large_wanted;
    VkBuffer large;
    VkDeviceMemory large_memory;
    VkDeviceSize large_frame;
    VkDescriptorSet large_set;
    struct { VkPipeline vdp1, rows, shapes, vdp2; } large_at[SATURN_VULKAN_MAX_SCALE + 1];   // by scale
    VkCommandPool commands;
    VkCommandBuffer command;
    VkFence fence;
    // Diagnostic: DEEPEEL_SAT_VAUDIT=1 aggregates where the host time of this path goes (upload scans,
    // fence waits, compositions, framebuffer syncs) and prints the totals at close.  It backs the audit
    // in targets/saturn/VIDEO.fr.md: those numbers are the per-frame CPU share of the GPU path.
    struct {
        uint64_t render_ns, wait_ns, wait_n;          // render() wall time, fence waits on unfinished work
        uint64_t scan_ns[3], scan_bytes[3];           // upload scans: 0 VDP2 VRAM+CRAM+regs, 1 sprite bank, 2 VDP1 VRAM
        uint64_t pages[3], runs[3];                   // staged pages and coalesced copy regions per scan
        uint64_t compose, compose_skip;
        uint64_t undo_ns;                             // display-view undo around the VDP2 upload
        uint64_t draw_vdp1, erase;                    // rasterised command lists, GPU erase replays
        uint64_t access_read, access_write, access_over, access_erase, readback_ns;   // framebuffer syncs
        uint64_t frames, view_max, view_sum;
    } audit;
#ifdef SATURN_VULKAN_PRESENT
    SaturnPresent present;
    uint32_t family;
#endif
};

static int is_large(const SaturnVulkan *v) { return v->scale > 1 || v->margin || v->smooth; }

static unsigned large_scale(SaturnVulkan *v, unsigned buffer) { return atomic_load(&v->load.of[buffer]); }

static int queue_submit(SaturnVulkan *v, const VkSubmitInfo *submit, VkFence fence)
{
    pthread_mutex_lock(&v->submits);
    const VkResult result = vkQueueSubmit(v->queue, 1, submit, fence);
    pthread_mutex_unlock(&v->submits);
    return result == VK_SUCCESS;
}

#include "saturn_vulkan_vdp1.h"

static uint64_t render_mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#include "saturn_vulkan_fixed.h"

uint64_t saturn_vulkan_wait_ns(const SaturnVulkan *v)
{
    return v ? v->audit.wait_ns : 0;
}

static int v_audit_on(void)
{
    static int on = -1;
    if (on < 0) on = getenv("DEEPEEL_SAT_VAUDIT") != NULL;
    return on;
}

static void v_audit_report(const SaturnVulkan *v)
{
    fprintf(stderr, "audit vulkan: frames=%llu render=%.1fms waits=%.1fms/%llu"
            " scan=%.1f/%.1f/%.1fms pages=%llu/%llu/%llu regions=%llu/%llu/%llu"
            " compose=%llu skip=%llu undo=%.1fms draw1=%llu erase=%llu"
            " access r/w/o/e=%llu/%llu/%llu/%llu readback=%.1fms"
            " view avg=%.0f max=%llu\n",
            (unsigned long long)v->audit.frames, (double)v->audit.render_ns / 1e6,
            (double)v->audit.wait_ns / 1e6, (unsigned long long)v->audit.wait_n,
            (double)v->audit.scan_ns[0] / 1e6, (double)v->audit.scan_ns[1] / 1e6,
            (double)v->audit.scan_ns[2] / 1e6,
            (unsigned long long)v->audit.pages[0], (unsigned long long)v->audit.pages[1],
            (unsigned long long)v->audit.pages[2],
            (unsigned long long)v->audit.runs[0], (unsigned long long)v->audit.runs[1],
            (unsigned long long)v->audit.runs[2],
            (unsigned long long)v->audit.compose, (unsigned long long)v->audit.compose_skip,
            (double)v->audit.undo_ns / 1e6, (unsigned long long)v->audit.draw_vdp1,
            (unsigned long long)v->audit.erase,
            (unsigned long long)v->audit.access_read, (unsigned long long)v->audit.access_write,
            (unsigned long long)v->audit.access_over, (unsigned long long)v->audit.access_erase,
            (double)v->audit.readback_ns / 1e6,
            v->audit.frames ? (double)v->audit.view_sum / (double)v->audit.frames : 0.0,
            (unsigned long long)v->audit.view_max);
}

#ifdef VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME
/* 32, when the device runs wider subgroups by itself and lets a compute shader ask for this one: the VDP1's tiles walk
 * fewer rows per wave.  SATURN_VDP1_WAVE=0: the driver's choice. */
static uint32_t narrow_lanes(SaturnVulkan *v, VkPhysicalDeviceSubgroupSizeControlFeaturesEXT *sizes)
{
    const char *text = getenv("SATURN_VDP1_WAVE");
    VkPhysicalDeviceProperties device;
    vkGetPhysicalDeviceProperties(v->physical, &device);
    if ((text && !strcmp(text, "0")) || device.apiVersion < VK_API_VERSION_1_1) return 0;
    uint32_t count = 0, has = 0;
    if (vkEnumerateDeviceExtensionProperties(v->physical, NULL, &count, NULL) != VK_SUCCESS || !count) return 0;
    VkExtensionProperties *all = calloc(count, sizeof *all);
    if (all && vkEnumerateDeviceExtensionProperties(v->physical, NULL, &count, all) == VK_SUCCESS)
        for (uint32_t i = 0; i < count; i++) has |= !strcmp(all[i].extensionName, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME);
    free(all);
    if (!has) return 0;
    const PFN_vkGetPhysicalDeviceFeatures2 features = (PFN_vkGetPhysicalDeviceFeatures2)vkGetInstanceProcAddr(v->instance, "vkGetPhysicalDeviceFeatures2");
    const PFN_vkGetPhysicalDeviceProperties2 properties = (PFN_vkGetPhysicalDeviceProperties2)vkGetInstanceProcAddr(v->instance, "vkGetPhysicalDeviceProperties2");
    if (!features || !properties) return 0;
    VkPhysicalDeviceFeatures2 asked = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = sizes };
    features(v->physical, &asked);
    VkPhysicalDeviceSubgroupSizeControlPropertiesEXT range = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES_EXT };
    VkPhysicalDeviceProperties2 told = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &range };
    properties(v->physical, &told);
    sizes->pNext = NULL;
    return sizes->subgroupSizeControl && (range.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) &&
           range.minSubgroupSize <= 32 && range.maxSubgroupSize > 32 ? 32 : 0;
}
#endif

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
    /* 1.1, where the loader has it, to ask the device about its subgroups */
    VkApplicationInfo application = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_0 };
    uint32_t loader = VK_API_VERSION_1_0;
    const PFN_vkEnumerateInstanceVersion version = (PFN_vkEnumerateInstanceVersion)vkGetInstanceProcAddr(NULL, "vkEnumerateInstanceVersion");
    if (version && version(&loader) == VK_SUCCESS && loader >= VK_API_VERSION_1_1) application.apiVersion = VK_API_VERSION_1_1;
    instance.pApplicationInfo = &application;
    VkResult created = vkCreateInstance(&instance, NULL, &v->instance);
#ifdef SATURN_VULKAN_PRESENT
    free(extensions);
    if (created == VK_SUCCESS && v->present.window &&
        !SDL_Vulkan_CreateSurface(v->present.window, v->instance, &v->present.chain.surface)) return 0;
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
                if (v->present.chain.surface) {
                    VkBool32 supported = VK_FALSE;
                    if (!(queues[j].queueFlags & VK_QUEUE_GRAPHICS_BIT) ||
                        vkGetPhysicalDeviceSurfaceSupportKHR(devices[i], j, v->present.chain.surface, &supported) != VK_SUCCESS ||
                        !supported) continue;
                }
#endif
                v->raster.on = is_large(v) && raster_wanted() && queues[j].queueFlags & VK_QUEUE_GRAPHICS_BIT;
                v->raster.veils = v->raster.on && features.independentBlend && mesh_alpha();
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
    const VkPhysicalDeviceFeatures features = { .shaderFloat64 = VK_TRUE, .independentBlend = v->raster.veils ? VK_TRUE : VK_FALSE };
    VkDeviceCreateInfo device = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue, .pEnabledFeatures = &features,
    };
    const char *enabled[2];
    uint32_t wanted_extensions = 0;
#ifdef SATURN_VULKAN_PRESENT
    if (v->present.chain.surface) {
        enabled[wanted_extensions++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
        v->family = *family;
    }
#endif
#ifdef VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME
    VkPhysicalDeviceSubgroupSizeControlFeaturesEXT sizes = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES_EXT };
    v->lanes = application.apiVersion >= VK_API_VERSION_1_1 ? narrow_lanes(v, &sizes) : 0;
    if (v->lanes) {
        enabled[wanted_extensions++] = VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME;
        sizes.computeFullSubgroups = VK_FALSE;
        device.pNext = &sizes;
    }
#endif
    device.enabledExtensionCount = wanted_extensions;
    device.ppEnabledExtensionNames = enabled;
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
        if (vkBindBufferMemory(v->device, *buffer, *memory, 0) == VK_SUCCESS) return 1;
        vkFreeMemory(v->device, *memory, NULL);
        *memory = VK_NULL_HANDLE;
    }
    // No usable memory type: release the buffer the caller would never see again.
    vkDestroyBuffer(v->device, *buffer, NULL);
    *buffer = VK_NULL_HANDLE;
    return 0;
}

// The video memory goes to the GPU's own heap, copied there: on an integrated GPU too, where reading the host's cached memory
// cost the compositor 3 to 8 %.  SATURN_VRAM=host: read it where the host writes it.
static int vram_local(void)
{
    const char *text = getenv("SATURN_VRAM");
    return !text || strcmp(text, "host");
}

/* The upload of the bus, the two buffers the device draws, and with SATURN_DEINTERLACE the woven picture (two slots). */
static VkDeviceSize sprite_slots(const SaturnVulkan *v) { return v->weave ? 5 : 3; }

static int open_buffer(SaturnVulkan *v)
{
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(v->physical, &props);
    VkDeviceSize alignment = props.limits.minStorageBufferOffsetAlignment;
    v->sprite_offset = align_offset(VIDEO_BYTES, alignment);
    v->frame_offset = align_offset(v->sprite_offset + sprite_slots(v) * SPRITE_BYTES, alignment);
    v->vdp1_offset = align_offset(v->frame_offset + FRAME_BYTES + SATURN_VULKAN_CAPTURE_BYTES, alignment);
    VkDeviceSize size = v->vdp1_offset + VDP1_BYTES;
    const VkBufferUsageFlags transfer = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    const VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkMemoryPropertyFlags cached = coherent | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    void *mapped;
    if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU && !vram_local()) {
        // The host reads this mapping back every time the SH-2 touches the VDP1 framebuffer (and for captures), so
        // it must be CPU-cached: write-combined device-local memory reads one to two orders of magnitude slower
        // (measured 256 KiB in ~1 s on RADV Rembrandt).  On an integrated GPU the whole DRAM is device-visible
        // anyway, so plain cached host memory costs the shaders nothing.
        if ((allocate_buffer(v, size, transfer | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                             cached | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &v->buffer, &v->memory) ||
             allocate_buffer(v, size, transfer | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                             cached, &v->buffer, &v->memory) ||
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

static int open_large(SaturnVulkan *v)
{
    if (!is_large(v)) return 1;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(v->physical, &props);
    v->large_frame = align_offset(LARGE_INPUT(v), props.limits.minStorageBufferOffsetAlignment);
    if (v->raster.on && !raster_image(v)) return 0;
    return allocate_buffer(v, v->large_frame + LARGE_FRAME(v),
                           VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &v->large, &v->large_memory);
}

static int open_set(SaturnVulkan *v, const VkDescriptorBufferInfo buffers[5], VkDescriptorSet *set)
{
    const VkDescriptorSetAllocateInfo info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = v->descriptors, .descriptorSetCount = 1, .pSetLayouts = &v->bindings,
    };
    if (vkAllocateDescriptorSets(v->device, &info, set) != VK_SUCCESS) return 0;
    VkWriteDescriptorSet writes[5];
    for (uint32_t i = 0; i < 5; ++i) {
        writes[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = *set, .dstBinding = i,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &buffers[i],
        };
    }
    vkUpdateDescriptorSets(v->device, 5, writes, 0, NULL);
    return 1;
}

static int open_descriptors(SaturnVulkan *v)
{
    VkDescriptorSetLayoutBinding bindings[6] = {0};
    for (uint32_t i = 0; i < 5; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = PUSH_STAGES;
    }
    bindings[5] = (VkDescriptorSetLayoutBinding){ 5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
    const VkDescriptorSetLayoutCreateInfo layout = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = v->raster.on ? 6 : 5, .pBindings = bindings,
    };
    if (vkCreateDescriptorSetLayout(v->device, &layout, NULL, &v->bindings) != VK_SUCCESS) return 0;

    const VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 20 }, { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4 } };
    const VkDescriptorPoolCreateInfo pool = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 4, .poolSizeCount = 2, .pPoolSizes = sizes,
    };
    if (vkCreateDescriptorPool(v->device, &pool, NULL, &v->descriptors) != VK_SUCCESS) return 0;

    const VkDescriptorBufferInfo buffers[] = {
        { v->buffer, 0, VIDEO_BYTES },
        { v->buffer, v->sprite_offset, sprite_slots(v) * SPRITE_BYTES },
        { v->buffer, v->frame_offset, FRAME_BYTES + SATURN_VULKAN_CAPTURE_BYTES },
        { v->buffer, v->vdp1_offset, VDP1_BYTES },
        { v->shapes.local, 0, VK_WHOLE_SIZE },
    };
    if (!open_set(v, buffers, &v->set)) return 0;
    if (!is_large(v)) return 1;
    const VkDescriptorBufferInfo large[] = {   // the same shaders over the enlarged picture; the VDP1's own pixels as input
        buffers[0],
        { v->large, 0, LARGE_INPUT(v) },
        { v->large, v->large_frame, LARGE_FRAME(v) },
        buffers[1],
        buffers[4],
    };
    if (!open_set(v, large, &v->large_set)) return 0;
    if (v->raster.on) { raster_bind(v, v->large_set); raster_bind(v, v->set); }
    return 1;
}

static int create_pipeline(SaturnVulkan *v, const uint32_t *code, size_t size, uint32_t scale, uint32_t margin, VkPipeline *out)
{
    const uint32_t values[4] = { scale, margin, scale > 1 ? v->filter | v->rotation << 1 : 0, v->back };   // SCALE, MARGIN, FILTER and BACK in the shaders
    const VkSpecializationMapEntry entries[4] = { { 0, 0, 4 }, { 1, 4, 4 }, { 2, 8, 4 }, { 3, 12, 4 } };
    const VkSpecializationInfo constants = { 4, entries, sizeof values, values };
    const VkShaderModuleCreateInfo shader = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = size, .pCode = code,
    };
    VkShaderModule module;
    if (vkCreateShaderModule(v->device, &shader, NULL, &module) != VK_SUCCESS) return 0;
    VkComputePipelineCreateInfo pipeline = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = v->layout,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main", .pSpecializationInfo = &constants,
        },
    };
#ifdef VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME
    const VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT lanes = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT, .requiredSubgroupSize = v->lanes };
    if (v->lanes && code == saturn_vdp1_shapes_spirv) pipeline.stage.pNext = &lanes;
#endif
    VkResult result = vkCreateComputePipelines(v->device, VK_NULL_HANDLE, 1, &pipeline, NULL, out);
    vkDestroyShaderModule(v->device, module, NULL);
    return result == VK_SUCCESS;
}

static int open_pipeline(SaturnVulkan *v, uint32_t family, const char *title)
{
    // vdp2.comp reads three words (width, height, sprite bank); vdp1.comp uses the fourth for its
    // command/erase mode.
    const VkPushConstantRange push = { PUSH_STAGES, 0, 4 * sizeof(uint32_t) };
    const VkPipelineLayoutCreateInfo layout = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
        .pSetLayouts = &v->bindings, .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
    };
    if (vkCreatePipelineLayout(v->device, &layout, NULL, &v->layout) != VK_SUCCESS) return 0;

    if (!create_pipeline(v, saturn_vdp1_spirv, sizeof saturn_vdp1_spirv, 1, 0, &v->vdp1) ||
        !create_pipeline(v, saturn_vdp1_rows_spirv, sizeof saturn_vdp1_rows_spirv, 1, 0, &v->vdp1_rows) ||
        !create_pipeline(v, saturn_vdp1_shapes_spirv, sizeof saturn_vdp1_shapes_spirv, 1, 0, &v->vdp1_shapes) ||
        !create_pipeline(v, saturn_vdp2_spirv, sizeof saturn_vdp2_spirv, 1, 0, &v->vdp2) ||
        !create_pipeline(v, saturn_capture_spirv, sizeof saturn_capture_spirv, 1, 0, &v->capture) ||
        (v->raster.on && !create_pipeline(v, saturn_vdp1_native_spirv, sizeof saturn_vdp1_native_spirv, 1, 0, &v->native))) return 0;
    for (unsigned scale = v->load.on ? 1 : v->scale; is_large(v) && scale <= v->scale; scale++)
        if (v->raster.on) {
            if (!create_pipeline(v, saturn_vdp2_raster_spirv, sizeof saturn_vdp2_raster_spirv, scale, v->margin, &v->large_at[scale].vdp2)) return 0;
        } else if (!create_pipeline(v, saturn_vdp1_spirv, sizeof saturn_vdp1_spirv, scale, v->margin, &v->large_at[scale].vdp1) ||
            !create_pipeline(v, saturn_vdp1_rows_spirv, sizeof saturn_vdp1_rows_spirv, scale, v->margin, &v->large_at[scale].rows) ||
            !create_pipeline(v, saturn_vdp1_shapes_spirv, sizeof saturn_vdp1_shapes_spirv, scale, v->margin, &v->large_at[scale].shapes) ||
            !create_pipeline(v, saturn_vdp2_spirv, sizeof saturn_vdp2_spirv, scale, v->margin, &v->large_at[scale].vdp2)) return 0;
    if (v->raster.on && !raster_pipelines(v)) return 0;
    fixed_open(v, title);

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

// SATURN_QUALITY=max: every option below at its best for this screen, but the ones that are set.
static const char *wanted(const char *name, const char *best)
{
    const char *text = getenv(name), *quality = getenv("SATURN_QUALITY");
    return text || !quality || strcmp(quality, "max") ? text : best;
}

// SATURN_MESH=alpha: mesh shapes half transparent instead of one dot out of two, in the enlarged picture.
static int mesh_alpha(void)
{
    const char *text = wanted("SATURN_MESH", "alpha");
    return text && !strcmp(text, "alpha");
}

// SATURN_VDP2_SCALE=1..8: the backgrounds at that size at most, the sprites at the picture's (vdp2.comp).
static unsigned wanted_back(void)
{
    const char *text = wanted("SATURN_VDP2_SCALE", "2");
    const unsigned back = text ? (unsigned)strtoul(text, NULL, 10) : 0;
    return back > SATURN_VULKAN_MAX_SCALE ? 0 : back;
}

// SATURN_SCALE=1..8: the size of the enlarged picture; "window": the one that fills the desktop's height.
static unsigned wanted_scale(int windowed)
{
    const char *text = wanted("SATURN_SCALE", "auto");
    unsigned scale = text ? (unsigned)strtoul(text, NULL, 10) : 1;
#ifdef SATURN_VULKAN_PRESENT
    SDL_DisplayMode mode;
    const int follows = text && !strcmp(text, "auto");
    if (follows) scale = 4;
    if (windowed && text && (follows || !strcmp(text, "window")) && SDL_GetDesktopDisplayMode(0, &mode) == 0) scale = ((unsigned)mode.h + 120) / 240 * (follows ? 2 : 1);   // twice the dots of the desktop when the GPU has time: smooth edges
#else
    (void)windowed;
#endif
    return scale < 1 ? 1 : scale > SATURN_VULKAN_MAX_SCALE ? SATURN_VULKAN_MAX_SCALE : scale;
}

// SATURN_WIDE=16:9: the margins that make that shape out of a 352 dot picture shown in 4:3; a plain number: the dots of each
// one.  Even, so that meshes keep their pattern; the VDP1's 512 columns hold at most 80 on each side.
static unsigned wanted_margin(int windowed)
{
    const char *text = wanted("SATURN_WIDE", "window");
    if (!text) return 0;
    char shape[32], *end;
    if (!strcmp(text, "window")) {   // the shape of the desktop
#ifdef SATURN_VULKAN_PRESENT
        SDL_DisplayMode mode;
        if (!windowed || SDL_GetDesktopDisplayMode(0, &mode) != 0) return 0;
        snprintf(shape, sizeof shape, "%d:%d", mode.w, mode.h);
        text = shape;
#else
        (void)windowed;
        return 0;
#endif
    }
    double dots = strtod(text, &end);
    if (*end == ':') {
        const double high = strtod(end + 1, NULL);
        dots = high > 0 ? (352.0 * 3 * dots / (4 * high) - 352) / 2 : 0;
    }
    return dots >= 80 ? 80 : dots >= 2 ? (unsigned)dots & ~1u : 0;
}

// SATURN_FILTER=1: with an enlarged picture, the VDP1's textures get colours between their texels.
static unsigned wanted_filter(void)
{
    const char *text = wanted("SATURN_FILTER", "1");
    return text && *text && strcmp(text, "0");
}

// SATURN_ROTATION=fine: in the enlarged picture, a rotating background has its own place (and coefficient) for every dot
// between two lines too, filtered or not.
static unsigned wanted_rotation(void)
{
    const char *text = wanted("SATURN_ROTATION", "fine");
    return text && !strcmp(text, "fine");
}

static unsigned wanted_smooth(void)
{
    const char *text = wanted("SATURN_SMOOTH", "1");
    return text && *text && strcmp(text, "0");
}

unsigned saturn_vulkan_smooth(const SaturnVulkan *v)
{
    return v->smooth;
}

int saturn_vulkan_on_gpu(const SaturnVulkan *v)
{
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(v->physical, &props);
    return props.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU;
}

unsigned saturn_vulkan_scale(const SaturnVulkan *v)
{
    return v->scale;
}

unsigned saturn_vulkan_margin(const SaturnVulkan *v)
{
    return v->margin;
}

unsigned saturn_vulkan_shown_scale(const SaturnVulkan *v)
{
    return v->load.shown;
}

void saturn_vulkan_set_scale(SaturnVulkan *v, unsigned scale)
{
    if (!v->load.on) scale = v->scale;
    atomic_store(&v->load.goal, scale < 1 ? 1 : scale > v->scale ? v->scale : scale);
}

/* Follows the part of the machine's time the GPU takes.  A GPU with little to do lowers its clock: x2 and x4 can show the
 * same figure, so only a frame that is truly late counts as too much, and the load at another scale cannot be computed.
 * More than 180 % over 2 frames, or 130 % over 4: down at once, by as many steps as the dots ask for.  Every 20 frames
 * otherwise: two looks in a row above 90 %, one step down; below 55 % for a while, one step up, to see.  x1 is a blur in a
 * large window: only for a GPU late at x2 as well (100 %).  Never more dots than the window has, rounded up (up to x4:
 * twice).  A step up that had to be undone makes the next one wait twice as long. */
static void follow_load(SaturnVulkan *v, uint64_t frame)
{
    enum { FRAMES = 20, URGENT = 2, SETTLE = 4, SOON = 3, LATE = 48, KEPT = 30 };
    const uint64_t busy = atomic_load(&v->load.busy);
    if (v->load.settle) {                               // the frames under way are still at the scale before
        v->load.settle--;
        v->load.frame = frame;
        v->load.busy_then = busy;
        return;
    }
    const uint64_t frames = frame - v->load.frame, spent = busy - v->load.busy_then;
    if (frames < URGENT) return;
    const int urgent = frames <= 4 * FRAMES && (double)spent > (frames < 4 ? 1.8 : 1.3) * (double)frames * 1e9 / 60 && atomic_load(&v->load.goal) > 1;
    if (frames < FRAMES && !urgent) return;
    v->load.frame = frame;
    v->load.busy_then = busy;
    if (frames > 4 * FRAMES || !spent) return;          // a pause, a restored state, or no clock on this GPU
    const double load = (double)spent / ((double)frames * 1e9 / 60);
    const unsigned now = atomic_load(&v->load.goal), most = v->load.most && v->load.most < v->scale ? v->load.most : v->scale;
    unsigned next = now;
    if (v->load.raised && ++v->load.raised > KEPT) v->load.raised = 0, v->load.patience = SOON;     // that step was right
    v->load.heavy = load > (now > 2 ? 0.9 : 1.0) ? v->load.heavy + 1 : 0;
    v->load.calm = load < 0.55 ? v->load.calm + 1 : 0;
    if (urgent || (v->load.heavy >= 2 && now > 1)) {
        next = now - 1;
        while (urgent && next > 1 && load * next * next > 0.9 * now * now) next--;
        if (!next || (urgent && now > 2 && next < 2)) next = now > 2 ? 2 : 1;
        if (v->load.raised && v->load.patience < LATE) v->load.patience *= 2;
        v->load.heavy = v->load.raised = 0;
    } else if (now > most) {
        next = most;
    } else if (v->load.calm >= v->load.patience && now < most) {
        next = now + 1;
        v->load.calm = 0;
        v->load.raised = 1;
    }
    if (next == now) return;
    v->load.settle = SETTLE;
    if (v_audit_on()) fprintf(stderr, "audit vulkan scale: frame %llu, GPU %.0f%%, x%u to x%u\n", (unsigned long long)frame, load * 100, now, next);
    saturn_vulkan_set_scale(v, next);
}

static SaturnVulkan *create_video(const char *title)
{
    SaturnVulkan *v = calloc(1, sizeof *v);
    if (!v) return NULL;
    pthread_mutex_init(&v->submits, NULL);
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
    v->scale = wanted_scale(title != NULL);
    v->load.on = v->scale > 1 && wanted("SATURN_SCALE", "auto") && !strcmp(wanted("SATURN_SCALE", "auto"), "auto");
    v->load.patience = 3;
    saturn_vulkan_set_scale(v, v->load.on ? (v->scale + 1) / 2 : v->scale);
    for (unsigned i = 0; i < 2; i++) atomic_store(&v->load.of[i], atomic_load(&v->load.goal));
    v->margin = wanted_margin(title != NULL);
    v->smooth = wanted_smooth();
    v->filter = wanted_filter();
    v->rotation = wanted_rotation();
    v->back = wanted_back();
    const char *weave = getenv("SATURN_DEINTERLACE");
    if (weave && *weave && strcmp(weave, "0")) v->weave = calloc(4, SPRITE_BYTES);
    const char *native = getenv("SATURN_VDP1_NATIVE");
    v->native_gpu = native && !strcmp(native, "gpu");
    v->auto_back = !getenv("SATURN_VDP2_AUTO") || strcmp(getenv("SATURN_VDP2_AUTO"), "0");
    if (open_device(v, &family) && open_buffer(v) && open_large(v) && open_batch_memory(v) && open_descriptors(v) &&
        open_pipeline(v, family, title) && open_batches(v, family)) {
#ifdef SATURN_VULKAN_PRESENT
        const VkDescriptorBufferInfo pictures[2] = { { v->buffer, v->frame_offset, 0 }, { v->large, v->large_frame, 0 } };
        const char *edges = wanted("SATURN_UPSCALE", "1");
        v->present.edges = edges && *edges && strcmp(edges, "0");
        if (!title || saturn_present_init(&v->present, v->device, pictures)) return v;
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
#ifdef _WIN32
    /* vulkan-1.dll comes with the graphics driver and is linked delayed: without it, the software renderer */
    if (!LoadLibraryA("vulkan-1.dll")) return NULL;
#endif
    return create_video(title);
}

static int snapshot_asked;

int saturn_vulkan_snapshot_asked(void)
{
    const int asked = snapshot_asked;
    snapshot_asked = 0;
    return asked;
}

int saturn_vulkan_window_closed(SaturnVulkan *v)
{
#ifdef SATURN_VULKAN_PRESENT
    if (v && v->present.window) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT || (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_ESCAPE)) return 1;
            if (event.type == SDL_KEYDOWN && !event.key.repeat) {
                if (event.key.keysym.sym == SDLK_F5) {
                    snapshot_asked = 1;
                } else if (event.key.keysym.sym == SDLK_F10) {
                    v->present.mode = (v->present.mode + 1) % PC_DISPLAYS;
                    v->present.refresh = 1;
                    fprintf(stderr, "display: %s (F10)\n", pc_display_name((PcDisplay)v->present.mode));
                } else if (event.key.keysym.sym == SDLK_F11) {
                    SDL_SetWindowFullscreen(v->present.window, SDL_GetWindowFlags(v->present.window) & SDL_WINDOW_FULLSCREEN_DESKTOP ?
                                                               0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
                }
            }
            if (event.type != SDL_WINDOWEVENT || event.window.windowID != SDL_GetWindowID(v->present.window))
                continue;
            switch (event.window.event) {
            case SDL_WINDOWEVENT_CLOSE: return 1;
            case SDL_WINDOWEVENT_SIZE_CHANGED: v->present.chain.rebuild = 1; break;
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
    if (v_audit_on()) v_audit_report(v);
    fixed_close(v);
    if (v->device) vkDeviceWaitIdle(v->device);
#ifdef SATURN_VULKAN_PRESENT
    saturn_present_close(&v->present, v->instance, v->device);
#endif
    if (v->device) {
        close_batches(v);
        raster_close(v);
        vkDestroyFence(v->device, v->fence, NULL);
        vkDestroyCommandPool(v->device, v->commands, NULL);
        vkDestroyPipeline(v->device, v->vdp1, NULL);
        vkDestroyPipeline(v->device, v->vdp1_rows, NULL);
        vkDestroyPipeline(v->device, v->vdp1_shapes, NULL);
        vkDestroyPipeline(v->device, v->vdp2, NULL);
        vkDestroyPipeline(v->device, v->capture, NULL);
        vkDestroyPipeline(v->device, v->native, NULL);
        for (unsigned scale = 1; scale <= SATURN_VULKAN_MAX_SCALE; scale++) {
            vkDestroyPipeline(v->device, v->large_at[scale].vdp1, NULL);
            vkDestroyPipeline(v->device, v->large_at[scale].rows, NULL);
            vkDestroyPipeline(v->device, v->large_at[scale].shapes, NULL);
            vkDestroyPipeline(v->device, v->large_at[scale].vdp2, NULL);
        }
        vkDestroyQueryPool(v->device, v->load.stamps, NULL);
        vkDestroyBuffer(v->device, v->large, NULL);
        vkFreeMemory(v->device, v->large_memory, NULL);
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
    pthread_mutex_destroy(&v->submits);
    free(v->weave);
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
                               uint8_t *shadow, VkDeviceSize offset, VkBufferCopy *regions, unsigned region)
{
    const uint64_t started = v_audit_on() ? render_mono_ns() : 0;
    uint32_t count = 0;
    uint64_t pages = 0;
    for (size_t page = 0; page < size; page += UPLOAD_PAGE) {
        size_t length = size - page < UPLOAD_PAGE ? size - page : UPLOAD_PAGE;
        if (uploaded && !memcmp(shadow + page, bytes + page, length)) continue;
        pages++;
        memcpy(shadow + page, bytes + page, length);
        upload_bytes(v->mapped + offset + page, bytes + page, length);
        if (count && regions[count - 1].srcOffset + regions[count - 1].size == offset + page)
            regions[count - 1].size += length;
        else
            regions[count++] = (VkBufferCopy){ offset + page, offset + page, length };
    }
    if (started) {
        v->audit.scan_ns[region] += render_mono_ns() - started;
        v->audit.scan_bytes[region] += size;
        v->audit.pages[region] += pages;
        v->audit.runs[region] += count;
    }
    return count;
}

static void record_erase(SaturnVulkan *v, const uint32_t *push, unsigned rows);

/* A game that keeps each picture for two frames or more gets the one between first, then its own: a frame late, twice as
 * smooth.  The same answer as long as the machine stays on the same frame. */
static int screen_between(SaturnVulkan *v, const Saturn *s, unsigned visible)
{
    if (!v->screen.valid || v->screen.frame != s->state.frame) {
        const int follows = v->screen.valid && s->view.valid && v->screen.frame + 1 == s->state.frame;
        v->screen.between = 0;
        if (follows && v->screen.visible == visible) v->screen.held++;
        else {
            v->screen.between = follows && v->screen.held >= 2;
            v->screen.held = 1;
        }
        if (s->view.valid) smooth_lines(&v->screen.vdp2, (uint8_t (*)[0x120])s->view.lines, follows);
        else v->screen.vdp2.valid = 0;
        smooth_palette(&v->screen.vdp2, s->state.cram, s->view.valid && (s->view.lines[0][0x0e] >> 4 & 3) < 2, follows);
        v->screen.fresh = s->view.valid;
        v->screen.valid = 1;
        v->screen.frame = s->state.frame;
        v->screen.visible = visible;
    }
    return v->screen.between && atomic_load(&v->shapes.between[visible]);
}

/* The rotation parameters halfway, in the machine's memory for the time of the upload; its own go to `keep`. */
static uint8_t *screen_rotation(SaturnVulkan *v, Saturn *s, uint8_t keep[SMOOTH_TABLE])
{
    const uint8_t *regs = s->view.lines[0];
    const uint32_t at = smooth_get32(regs + 0xbc) << 1 & 0x7ff00u;
    uint8_t *table = s->state.vdp2 + at;
    if (v->screen.fresh) smooth_rotation(&v->screen.vdp2, table, at);
    v->screen.fresh = 0;
    memcpy(keep, table, SMOOTH_TABLE);
    memcpy(table, v->screen.vdp2.table_mixed, SMOOTH_TABLE);
    return table;
}

/* Double interlace drawing keeps one field a frame buffer, at half height, and the other buffer is being drawn into by now:
 * the lines of the other field are those kept from the previous picture.  Without it (the first picture, a field drawn
 * twice running, pictures not composed) the lines are doubled. */
static void weave_field(SaturnVulkan *v, const Saturn *s, unsigned visible)
{
    const unsigned field = s->vdp1_field[visible] >> 2 & 1u;
    const uint32_t at = s->vdp1_field_at[visible];
    const int other = at && v->weave_at[field ^ 1u] == at;
    const uint8_t *fb = (const uint8_t *)s->state.framebuffer[visible];
    enum { LINE = 1024 };
    for (size_t y = 0; y < 256; y++) {
        memcpy(v->weave + (2 * y + field) * LINE, fb + y * LINE, LINE);
        if (!other) memcpy(v->weave + (2 * y + (field ^ 1u)) * LINE, fb + y * LINE, LINE);
    }
    v->weave_at[field] = at + 1;
    if (!other) v->weave_at[field ^ 1u] = 0;
}

static int render(SaturnVulkan *v, const Saturn *s, uint16_t *sprites,
                  uint32_t *argb, uint8_t *rgb, unsigned *width, unsigned *height)
{
    const uint64_t render_ns = render_mono_ns();
    const SaturnState *state = &s->state;
    // The composition shows the machine as it stood at VBlank-in (the display view): the shader reads the
    // snapshot registers, so the frame geometry and the display switch must come from the same snapshot,
    // not from the registers the game has already changed for its next frame.
    const uint8_t *view_regs = s->view.valid ? s->view.regs : state->vdp2_regs;
    const unsigned tvmd = (view_regs[0] << 8) | view_regs[1];
    const unsigned vres = (tvmd >> 4) & 3;
    const unsigned visible = state->vdp1_draw_fb ^ 1u;
    const int on_device = v->shapes.attached && saturn_vdp1_on_device(s, visible);
    const unsigned bank = on_device || v->resident_vdp1 & (1u << visible) ? 1u + visible : 0u;
    const unsigned drawn = atomic_load(&v->shapes.drawn[visible]);
    const int redrawn = on_device && drawn != v->shapes.composed[visible];
    if (redrawn) v->shapes.composed[visible] = drawn;
    const unsigned shown_scale = large_scale(v, visible);
    if (shown_scale != v->load.shown) v->large_valid = 0;
    v->load.shown = shown_scale;
    const VkDeviceSize sprite_offset = v->sprite_offset + bank * SPRITE_BYTES;
    const int woven = v->weave && (tvmd & 0x80c0) == 0x80c0 && !bank && s->vdp1_field[visible] & 8u;
    const uint32_t dimensions[] = {
        ((tvmd & 1) ? 352u : 320u) * ((tvmd & 2) ? 2u : 1u),
        (vres == 0 ? 224u : vres == 1 ? 240u : 256u) * ((tvmd & 0xc0) == 0xc0 ? 2u : 1u),
        woven ? 3 * SPRITE_BYTES / sizeof(uint32_t) | 1u << 31 : bank * SPRITE_BYTES / sizeof(uint32_t),   // bit 31: 512 lines
        s->view.valid ? sizeof s->view.lines[0] / sizeof(uint32_t) : 0,
    };
    const size_t frame_size = (size_t)dimensions[0] * dimensions[1] * sizeof *argb;
    if (v->in_flight) {
        const uint64_t wait_started = v_audit_on() ? render_mono_ns() : 0;
        if (vkWaitForFences(v->device, 1, &v->fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) return 0;
        if (wait_started) { v->audit.wait_ns += render_mono_ns() - wait_started; v->audit.wait_n++; }
        v->in_flight = 0;
    }
    if (v->load.stamps) {
        uint64_t at[4];
        if (v->load.stamped && vkGetQueryPoolResults(v->device, v->load.stamps, 0, 4, sizeof at, at, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            const uint64_t spent = (uint64_t)((double)(at[3] - at[0]) * v->shapes.stamp_ns);
            for (unsigned i = 0; i < 3; i++) v->load.composed[i] += (uint64_t)((double)(at[i + 1] - at[i]) * v->shapes.stamp_ns);
            atomic_fetch_add(&v->load.busy, spent);
        }
        v->load.stamped = 0;
        if (v->load.on) follow_load(v, state->frame);
    }
    int presenting = 0, window = 0;
#ifdef SATURN_VULKAN_PRESENT
    window = v->present.chain.surface != VK_NULL_HANDLE;
#endif
    const int display_on = (tvmd & 0x8000) != 0;
    // The enlarged picture exists where the VDP1 thread's device draws; what the bus wrote is brought in below.
    const int large = is_large(v) && v->shapes.attached && (window || v->large_wanted);
    const unsigned host_requested = (argb && display_on ? HOST_ARGB : 0) |
                                    (rgb && display_on ? HOST_RGB : 0) |
                                    (sprites ? HOST_SPRITES : 0);
    const int between = v->smooth && screen_between(v, s, visible) && large && on_device && !host_requested;
    if (v->screen.shown != between) v->large_valid = 0;
    v->screen.shown = between;
    const unsigned large_width = dimensions[0] + 2 * v->margin * (dimensions[0] > 352 ? 2 : 1);
    const VkDeviceSize rgb_offset = v->frame_offset + FRAME_BYTES;
    if (argb && !display_on) memset(argb, 0, frame_size);
    if (rgb && !display_on) memset(rgb, 0, SATURN_VULKAN_CAPTURE_BYTES);
    if (!host_requested && !window && !large) goto finish;
    VkBufferCopy upload[UPLOAD_REGIONS];
    uint32_t uploads = 0;
    if (display_on) {
        const size_t vram_size = sizeof state->vdp2;
        const size_t cram_size = sizeof state->cram;
        const int mixed = v->smooth && large && !host_requested && s->view.valid;
        uint8_t keep[SMOOTH_TABLE], *table = NULL;
        saturn_display_begin((Saturn *)s);
        uint8_t keep_cram[sizeof state->cram];
        if (mixed) {
            table = screen_rotation(v, (Saturn *)s, keep);
            memcpy(keep_cram, state->cram, cram_size);
            memcpy(((Saturn *)s)->state.cram, v->screen.vdp2.cram_mixed, cram_size);
        }
        uploads += upload_changed(v, state->vdp2, vram_size, v->uploaded_register_bytes, v->shadow, 0, upload + uploads, 0);
        uploads += upload_changed(v, state->cram, cram_size, v->uploaded_register_bytes, v->shadow + vram_size, vram_size, upload + uploads, 0);
        // A restored state without display history uses the same registers on every line.
        const size_t reg_size = s->view.valid ? sizeof s->view.lines : sizeof s->view.lines[0];
        const uint8_t *regs = mixed ? (const uint8_t *)v->screen.vdp2.mixed : s->view.valid ? (const uint8_t *)s->view.lines : state->vdp2_regs;
        uploads += upload_changed(v, regs, reg_size, v->uploaded_register_bytes == (int)reg_size,
                                  v->shadow + vram_size + cram_size, vram_size + cram_size, upload + uploads, 0);
        if (table) {
            memcpy(table, keep, sizeof keep);
            memcpy(((Saturn *)s)->state.cram, keep_cram, cram_size);
        }
        saturn_display_end((Saturn *)s);
        v->uploaded_register_bytes = (int)reg_size;
    }
    const int vdp2_changed = uploads != 0;
    uint32_t sprite_uploads = 0;
    if ((display_on || sprites) && !bank) {
        saturn_vdp1_wait(s, visible);
        sprite_uploads = upload_changed(v, state->framebuffer[visible], SPRITE_BYTES, v->uploaded_vdp1,
                                        v->shadow + VIDEO_BYTES + VDP1_BYTES, sprite_offset, upload + uploads, 1);
        v->uploaded_vdp1 = 1;
    }
    if (woven) {
        weave_field(v, s, visible);
        sprite_uploads += upload_changed(v, v->weave, 2 * SPRITE_BYTES, v->uploaded_weave, v->weave + 2 * SPRITE_BYTES,
                                         v->sprite_offset + 3 * SPRITE_BYTES, upload + uploads + sprite_uploads, 1);
        v->uploaded_weave = 1;
    } else v->weave_at[0] = v->weave_at[1] = 0;
    uploads += sprite_uploads;
    const int sprite_changed = sprite_uploads || redrawn || v->sprite_bank != bank || v->woven != woven;
    v->sprite_bank = bank;
    v->woven = woven;
    if (v->erase_pending_mask & (1u << visible)) v->frame_valid = 0;   // the erase lands in this frame
    /* the frame buffer itself is wanted: a capture, or a picture composed at the machine's size */
    const int derive = native_from_gpu(v) && on_device && (host_requested || !large);
    const int changed = vdp2_changed || sprite_changed;
    const int compose_large = display_on && large && (!v->large_valid || changed);
    const int compose = display_on && (!large || host_requested & (HOST_ARGB | HOST_RGB)) && (!v->frame_valid || changed);
    if (changed) v->large_valid = 0;
    if (sprite_changed) {
        v->frame_valid = 0;
        v->host_valid &= ~HOST_SPRITES;
    }
    if (compose || changed) {
        v->frame_valid = 0;
        v->rgb_valid = 0;
        v->host_valid &= ~(HOST_ARGB | HOST_RGB);
    }
    v->audit.compose += compose || compose_large;
    const int show = large ? compose_large : compose;
#ifdef SATURN_VULKAN_PRESENT
    if (show || v->large_shown != large) v->present.source_valid = 0;
    v->large_shown = large;
#endif
#ifdef SATURN_VULKAN_PRESENT
    if (window && (!v->present.source_valid || !v->present.displayed || v->present.display_on != display_on ||
                   v->present.refresh || v->present.chain.rebuild)) {
        pthread_mutex_lock(&v->submits);   // a resized window waits for the queue
        presenting = saturn_present_acquire(&v->present, v->physical, v->device, v->family);
        pthread_mutex_unlock(&v->submits);
        if (presenting < 0) return 0;
        if (!presenting) v->present.refresh = 1;
    }
#endif
    const unsigned readback = host_requested & ~v->host_valid;
    const int pack = (host_requested & HOST_RGB) && !v->rgb_valid;
    if (!show && display_on) v->audit.compose_skip++;
    if (!uploads && !compose && !compose_large && !readback && !presenting) goto finish;

    if (vkResetCommandPool(v->device, v->commands, 0) != VK_SUCCESS ||
        vkResetFences(v->device, 1, &v->fence) != VK_SUCCESS) return 0;
    const VkCommandBufferBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (vkBeginCommandBuffer(v->command, &begin) != VK_SUCCESS) return 0;
    if (v->load.stamps) {
        vkCmdResetQueryPool(v->command, v->load.stamps, 0, 4);
        vkCmdWriteTimestamp(v->command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, v->load.stamps, 0);
        v->load.stamped = 1;
    }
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
    if (v->erase_pending_mask) {   // recorded erases land here or in the next draw dispatch (both wait)
        for (unsigned buffer = 0; buffer < 2; ++buffer) {
            const unsigned bit = 1u << buffer;
            if (!(v->erase_pending_mask & bit)) continue;
            v->erase_pending_mask &= ~bit;
            if (v->resident_vdp1 & bit)
                record_erase(v, v->erase_pending[buffer].push,
                             (v->erase_pending[buffer].push[1] >> 9 & 0x1ffu)
                             - (v->erase_pending[buffer].push[1] & 0x1ffu) + 1u);
        }
    }
    if (derive) native_derive(v, v->command, visible, shown_scale);
    uint32_t key[FIXED_KEY];
    const unsigned varied = !(compose || compose_large) || !v->fixed.on ? 0 :
        fixed_key(v->shadow + sizeof state->vdp2 + sizeof state->cram, dimensions[1] >> ((tvmd & 0xc0) == 0xc0), dimensions[3], key);
    if (compose) {
        vkCmdBindPipeline(v->command, VK_PIPELINE_BIND_POINT_COMPUTE, fixed_pipeline(v, key, varied, 0, 0, v->vdp2));
        vkCmdPushConstants(v->command, v->layout, PUSH_STAGES, 0, sizeof dimensions, dimensions);
        vkCmdDispatch(v->command, (dimensions[0] + 7) / 8, (dimensions[1] + 7) / 8, 1);
        v->frame_valid = 1;
    }
    if (compose_large) {
        if (!on_device) {
            queue_barrier(v->command);
            large_store(v, v->command, v->buffer, sprite_offset, visible, LARGE_CHANGED);
            const VkBufferCopy copy = { sprite_offset, v->sprite_offset + (1u + visible) * SPRITE_BYTES, SPRITE_BYTES };
            vkCmdCopyBuffer(v->command, v->buffer, v->buffer, 1, &copy);
            if (woven) {
                const VkBufferCopy lines = { v->sprite_offset + 3 * SPRITE_BYTES, LARGE_WOVEN(v), 2 * SPRITE_BYTES };
                vkCmdCopyBuffer(v->command, v->buffer, v->large, 1, &lines);
            }
            queue_barrier(v->command);
        }
        const unsigned scale = shown_scale;
        uint32_t push[4];
        memcpy(push, dimensions, sizeof push);
        push[2] = (visible + 2 * (unsigned)between) * (v->raster.on ? 1 : LARGE_SPRITES(v->scale) / 4);
        if (v->raster.veils) push[2] |= LARGE_PICTURES(v) << 8;   /* where the mesh layers are (vdp2.comp) */
        if (woven) push[2] = (uint32_t)(LARGE_WOVEN(v) / sizeof(uint32_t)) | 1u << 31;   /* the machine's dots instead */
        vkCmdBindDescriptorSets(v->command, VK_PIPELINE_BIND_POINT_COMPUTE, v->layout, 0, 1, &v->large_set, 0, NULL);
        unsigned unit = !(v->auto_back && scale > 1 && v->fixed.on) ? 0 :
                        fixed_unit(v, v->shadow + sizeof state->vdp2 + sizeof state->cram, dimensions[1] >> ((tvmd & 0xc0) == 0xc0), dimensions[3]);
        if (unit != UNIT_ALL && v->back && v->back < scale) unit = 0;   /* coarser backgrounds asked for: they stay so */
        const VkPipeline special = fixed_pipeline(v, key, varied, scale, unit, v->large_at[scale].vdp2);
        vkCmdBindPipeline(v->command, VK_PIPELINE_BIND_POINT_COMPUTE, special);
        v->fixed.unit += unit == UNIT_ALL && special != v->large_at[scale].vdp2;
        vkCmdPushConstants(v->command, v->layout, PUSH_STAGES, 0, sizeof push, push);
        const unsigned back = special != v->large_at[scale].vdp2 && unit ? 1 : v->back;   /* the general one keeps the setting */
        const unsigned fine = back && back < scale ? back : scale;
        vkCmdDispatch(v->command, (large_width * fine + 7) / 8, (dimensions[1] * fine + 7) / 8, 1);
        vkCmdBindDescriptorSets(v->command, VK_PIPELINE_BIND_POINT_COMPUTE, v->layout, 0, 1, &v->set, 0, NULL);
        v->large_valid = 1;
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
        vkCmdPushConstants(v->command, v->layout, PUSH_STAGES, 0, sizeof dimensions, dimensions);
        vkCmdDispatch(v->command, 10, 28, 1);
        v->rgb_valid = 1;
    }
    if (v->load.stamps) vkCmdWriteTimestamp(v->command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, v->load.stamps, 1);
#ifdef SATURN_VULKAN_PRESENT
    const unsigned times = large ? shown_scale : 1;
    const uint32_t from_width = (large ? large_width : dimensions[0]) * times, from_height = dimensions[1] * times;
    const double aspect = 4.0 / 3.0 * (large ? large_width : dimensions[0]) / dimensions[0];
    if (presenting && display_on) {
        const int height = saturn_present_place(&v->present, from_width, from_height, aspect).h;
        const unsigned rows = height > 0 ? (unsigned)height : 0;       // up to x4, two dots for one of the window smooth the edges
        v->load.most = rows ? SDL_max(SDL_max(1u, (rows + dimensions[1] - 1) / dimensions[1]), SDL_min(4u, 2 * rows / dimensions[1])) : 0;
    }
#endif
    if (v->load.stamps) vkCmdWriteTimestamp(v->command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, v->load.stamps, 2);
    if (v->staging && readback) {
        const VkMemoryBarrier shader_output = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = output_writes, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        };
        vkCmdPipelineBarrier(v->command, output_stages, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 1, &shader_output, 0, NULL, 0, NULL);
    }
#ifdef SATURN_VULKAN_PRESENT
    if (presenting) {
        const VkMemoryBarrier picture = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = output_writes, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        };
        vkCmdPipelineBarrier(v->command, output_stages, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, &picture, 0, NULL, 0, NULL);
        saturn_present_record(&v->present, v->command, large != 0, from_width, from_height, aspect, display_on);
    }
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
    if (v->load.stamps) vkCmdWriteTimestamp(v->command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, v->load.stamps, 3);
    if (vkEndCommandBuffer(v->command) != VK_SUCCESS) return 0;
    VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &v->command,
    };
#ifdef SATURN_VULKAN_PRESENT
    const VkPipelineStageFlags acquire_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    if (presenting) {
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &v->present.chain.acquired;
        submit.pWaitDstStageMask = &acquire_stage;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &v->present.chain.ready[v->present.chain.index];
    }
#endif
    if (!queue_submit(v, &submit, v->fence)) return 0;
    v->in_flight = 1;
#ifdef SATURN_VULKAN_PRESENT
    if (presenting) {
        pthread_mutex_lock(&v->submits);
        const int shown = saturn_present_submit(&v->present, v->queue);
        pthread_mutex_unlock(&v->submits);
        if (!shown) return 0;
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

int saturn_vulkan_enlarged(SaturnVulkan *v, const Saturn *s, uint32_t *argb, uint8_t *sprites, unsigned *width, unsigned *height)
{
    if (!is_large(v) || !v->shapes.attached) return 0;
    v->large_valid = 0;
    v->large_wanted = 1;
    const int rendered = render(v, s, NULL, NULL, NULL, width, height);
    v->large_wanted = 0;
    if (!rendered || !v->large_valid || !wait_commands(v)) return 0;
    const unsigned scale = v->load.shown;
    *width = (*width + 2 * v->margin * (*width > 352 ? 2 : 1)) * scale;
    *height *= scale;
    const VkDeviceSize frame = (VkDeviceSize)*width * *height * 4, pixels = LARGE_SPRITES(scale) * (v->raster.on ? 2 : 1), picture = LARGE_SPRITES(v->scale);
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void *mapped;
    int ok = 0;
    if ((allocate_buffer(v, frame + pixels, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, &buffer, &memory) ||
         allocate_buffer(v, frame + pixels, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host, &buffer, &memory)) &&
        vkMapMemory(v->device, memory, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS && begin_commands(v)) {
        const unsigned shown = (s->state.vdp1_draw_fb ^ 1u) + 2 * (unsigned)v->screen.shown;
        const VkBufferCopy copies[2] = { { v->large_frame, 0, frame }, { shown * picture, frame, pixels } };
        queue_barrier(v->command);
        vkCmdCopyBuffer(v->command, v->large, buffer, v->raster.on ? 1 : 2, copies);
        if (v->raster.on) raster_download(v, shown, scale, buffer, frame);
        queue_barrier(v->command);
        if (submit_commands(v) && wait_commands(v)) {
            if (argb) memcpy(argb, mapped, frame);
            if (sprites && v->raster.on) raster_words((const uint8_t *)mapped + frame, pixels / 4, sprites);
            else if (sprites) memcpy(sprites, (const uint8_t *)mapped + frame, pixels);
            ok = 1;
        }
    }
    vkDestroyBuffer(v->device, buffer, NULL);
    vkFreeMemory(v->device, memory, NULL);
    return ok;
}

static int wait_commands(SaturnVulkan *v)
{
    if (!v->in_flight) return 1;
    const uint64_t started = v_audit_on() ? render_mono_ns() : 0;
    if (vkWaitForFences(v->device, 1, &v->fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) return 0;
    if (started) { v->audit.wait_ns += render_mono_ns() - started; v->audit.wait_n++; }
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
        !queue_submit(v, &submit, v->fence)) return 0;
    v->in_flight = 1;
    return 1;
}

// Records the erase-window fill (vdp1.comp Erase mode) into the command buffer that is currently
// recording, with the barrier its readers need.  The slot word offset sits in the recorded push block.
static void record_erase(SaturnVulkan *v, const uint32_t *push, unsigned rows)
{
    vkCmdBindDescriptorSets(v->command, VK_PIPELINE_BIND_POINT_COMPUTE, v->layout, 0, 1, &v->set, 0, NULL);
    vkCmdBindPipeline(v->command, VK_PIPELINE_BIND_POINT_COMPUTE, v->vdp1);
    vkCmdPushConstants(v->command, v->layout, PUSH_STAGES, 0, 4 * sizeof(uint32_t), push);
    vkCmdDispatch(v->command, (rows + 31u) / 32u, 1, 1);
    const VkMemoryBarrier output = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_HOST_READ_BIT,
    };
    vkCmdPipelineBarrier(v->command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                         VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &output, 0, NULL, 0, NULL);
    v->audit.erase++;
}

int saturn_vulkan_draw_vdp1(SaturnVulkan *v, const uint8_t *vram, unsigned buffer, unsigned eos,
                            const uint8_t *framebuffer)
{
    if (!wait_commands(v) || !begin_commands(v)) return 0;
    v->audit.draw_vdp1++;
    const unsigned bit = 1u << buffer;
    const VkDeviceSize offset = v->sprite_offset + (1u + buffer) * SPRITE_BYTES;
    VkBufferCopy input[VDP1_BYTES / UPLOAD_PAGE + 1];
    uint32_t count = 0;
    if (v->erase_pending_mask & bit) {
        v->erase_pending_mask &= ~bit;
        if (v->resident_vdp1 & bit)   // the slot is current: land the erase on the GPU, then draw over it
            record_erase(v, v->erase_pending[buffer].push, (v->erase_pending[buffer].push[1] >> 9 & 0x1ffu)
                                                           - (v->erase_pending[buffer].push[1] & 0x1ffu) + 1u);
    }
    if (!(v->resident_vdp1 & bit) && framebuffer) {
        // The GPU slot has no current content of its own (first list, or the buffer was overwritten through
        // the bus): start from the machine's framebuffer, exactly what the software rasteriser would draw over.
        memcpy(v->mapped + offset, framebuffer, SPRITE_BYTES);
        input[count++] = (VkBufferCopy){ offset, offset, SPRITE_BYTES };
    }
    count += upload_changed(v, vram, VDP1_BYTES, v->uploaded_vdp1_vram,
                            v->shadow + VIDEO_BYTES, v->vdp1_offset, input + count, 2);
    if (v->staging && count) {
        vkCmdCopyBuffer(v->command, v->staging, v->buffer, count, input);
        const VkMemoryBarrier upload = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        };
        vkCmdPipelineBarrier(v->command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 1, &upload, 0, NULL, 0, NULL);
    }

    // Shader Draw block: { slot word offset, EOS, mode = draw, unused }.
    const uint32_t draw[4] = { (1u + buffer) * SPRITE_BYTES / sizeof(uint32_t), eos != 0, 0u, 0u };
    vkCmdBindDescriptorSets(v->command, VK_PIPELINE_BIND_POINT_COMPUTE, v->layout, 0, 1, &v->set, 0, NULL);
    vkCmdBindPipeline(v->command, VK_PIPELINE_BIND_POINT_COMPUTE, v->vdp1);
    vkCmdPushConstants(v->command, v->layout, PUSH_STAGES, 0, sizeof draw, draw);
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
    v->resident_vdp1 |= bit;
    v->synced_vdp1 &= ~bit;
    if (v->sprite_bank == 1u + buffer) {
        v->frame_valid = 0;
        v->host_valid &= ~HOST_SPRITES;
    }
    return 1;
}

// Records the automatic VDP1 erase (Saturnus EraseParams: EWLR upper left, EWRR lower right, X in 8-dot
// units, the EWDR fill word) for replay on the GPU slot the CPU is filling, so the slot keeps tracking the
// machine's framebuffer without copying the whole 256 KiB back and forth per frame.  The CPU fill still
// runs (the state must stay exact); the GPU fill is deferred to the next draw or composition, both of
// which already wait for the queue, so the exchange never blocks on the compose still finishing.  Rows
// wrap at 256 with the TVMR 8bpp+rotate bit, columns at 256 there too, as in saturn_devices.c.
int saturn_vulkan_erase_vdp1(SaturnVulkan *v, unsigned buffer, unsigned y0, unsigned y1,
                             unsigned x0, unsigned x1, unsigned rot8, unsigned fill)
{
    const unsigned bit = 1u << buffer;
    if (y0 > y1 || x0 >= x1) return 1;   // empty window: the CPU fill writes nothing either
    if (v->erase_pending_mask & bit) {   // a second erase before anything replayed the first: the slot is
        v->erase_pending_mask &= ~bit;   // cheaper to re-upload than to chain windows
        v->resident_vdp1 &= ~bit;
        return 1;
    }
    if (!(v->resident_vdp1 & bit)) return 1;   // CPU bytes are authoritative, the next draw uploads them
    v->erase_pending[buffer].push[0] = (1u + buffer) * SPRITE_BYTES / sizeof(uint32_t);
    v->erase_pending[buffer].push[1] = (y0 & 0x1ffu) | (y1 & 0x1ffu) << 9 | (rot8 ? 1u : 0u) << 18;
    v->erase_pending[buffer].push[2] = 0x80000000u | (x0 & 0x3ffu) | (x1 & 0x3ffu) << 10;
    v->erase_pending[buffer].push[3] = fill & 0xffffu;
    v->erase_pending_mask |= bit;
    v->synced_vdp1 &= ~bit;              // the slot lags the machine until the fill lands
    if (v->sprite_bank == 1u + buffer) { // manual-exchange modes erase the displayed buffer in place
        v->frame_valid = 0;
        v->host_valid &= ~HOST_SPRITES;
    }
    return 1;
}

int saturn_vulkan_access_vdp1(SaturnVulkan *v, unsigned buffer,
                               uint8_t *framebuffer, SaturnVdp1Access access)
{
    const unsigned bit = 1u << buffer;
    if (access == SATURN_VDP1_READ) v->audit.access_read++;
    else if (access == SATURN_VDP1_ERASE) v->audit.access_erase++;
    else if (access == SATURN_VDP1_WRITE) v->audit.access_write++;
    else v->audit.access_over++;
    if (!(v->resident_vdp1 & bit)) return 1;
    if (access != SATURN_VDP1_ERASE && (v->erase_pending_mask & bit)) {
        // A recorded erase has not landed yet, so the slot still shows the pre-erase picture: replay it
        // synchronously before pulling bytes back or letting the bus writes supersede them.  The erase
        // hook itself needs no replay (its fill was recorded right before this call).
        if (!wait_commands(v) || !begin_commands(v)) return 0;
        record_erase(v, v->erase_pending[buffer].push,
                     (v->erase_pending[buffer].push[1] >> 9 & 0x1ffu)
                     - (v->erase_pending[buffer].push[1] & 0x1ffu) + 1u);
        v->erase_pending_mask &= ~bit;
        if (!submit_commands(v) || !wait_commands(v)) return 0;
    }
    // The GPU slot holds the machine's rasterised list, the CPU framebuffer only what the last sync pulled
    // back: READ and WRITE pull the slot (the machine's truth) so the CPU array carries it before the bus
    // stores land, and a bus OVERWRITE syncs first so it does not supersede draws the state never saw.  The
    // automatic erase needs no sync: the CPU fill that follows rewrites the same window the GPU fill covers.
    if (access != SATURN_VDP1_ERASE && !(v->synced_vdp1 & bit)) {
        const uint64_t started = v_audit_on() ? render_mono_ns() : 0;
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
        if (started) v->audit.readback_ns += render_mono_ns() - started;
        v->synced_vdp1 |= bit;
    }
    // WRITE and OVERWRITE hand the buffer back to the CPU array, which carries the state from now on: the
    // next GPU draw uploads it (saturn_vulkan_draw_vdp1) and the erase is no longer replayed on the GPU.
    // READ and the automatic erase keep the slot resident and authoritative.
    if (access == SATURN_VDP1_WRITE || access == SATURN_VDP1_OVERWRITE) v->resident_vdp1 &= ~bit;
    return 1;
}
