#include "m0_vk.h"

#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "m0_present_vert_spirv.h"
#include "m0_present_frag_spirv.h"

typedef struct {
    VkBuffer buffer;
    VkDeviceMemory memory;
    VkDeviceSize size;
    void *map;                  /* host visible buffers stay mapped */
} Buffer;

enum { M0_VK_RING = 2 };

typedef struct {
    Buffer regs, staging;
    VkCommandBuffer command;
    VkFence fence;
    VkDescriptorSet set;
} VkSlot;

struct M0Vk {
    VkSlot slot[M0_VK_RING];
    VkCommandBuffer aux_command;
    VkSemaphore done[M0_VK_RING];
    int last_submit;
    unsigned next_slot;
    unsigned compositor_bgr, picture_bgr;
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    VkQueryPool timers;
    int split;
    uint32_t valid_bits;
    double tick_us;
    M0VkReadTimes read_times;
    unsigned dispatches;
    unsigned patch_barriers, patch_copies;
    int replay_barriers;
    unsigned max_lines;
    uint32_t reported_type;
    VkQueue queue;
    uint32_t family;
    char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    VkCommandPool commands;
    VkCommandBuffer command;
    VkFence fence;

    /* the picture: XRGB words or native BGR555 from the compositor */
    Buffer picture;
    uint32_t width, height;
    int picture_host;

    /* compositor */
    VkDescriptorSetLayout bindings;
    VkDescriptorPool pool;
    VkPipelineLayout layout;
    VkPipeline pipeline;
    Buffer memory;
    uint32_t cwidth, cheight, pwidth, pheight, reg_words, memory_size;
    VkBufferCopy *copies;
    uint32_t copy_capacity;

    /* presentation */
    M0VkConfig config;
    M0VkSwapchain chain;
    VkDescriptorSetLayout present_bindings;
    VkDescriptorPool present_pool;
    VkDescriptorSet present_set;
    VkPipelineLayout present_layout;
    VkPipeline present_pipeline;
    Buffer readback;
    int reuse_readback, readback_mode;
    Buffer window;              /* tests: a copy of the image presented */
    uint32_t window_w, window_h; /* 0: none yet */
};

typedef struct { uint32_t width, height, filtering; int32_t x, y, w, h; uint32_t bgr555; } Place;
typedef struct { uint32_t first, count, reg_words, width; } Span;

static uint32_t memory_type(const M0Vk *v, uint32_t bits, VkMemoryPropertyFlags wanted)
{
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(v->physical, &memory);
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
        if (bits & 1u << i && (memory.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    return UINT32_MAX;
}

static void buffer_free(M0Vk *v, Buffer *b)
{
    vkDestroyBuffer(v->device, b->buffer, NULL);
    vkFreeMemory(v->device, b->memory, NULL);      /* unmaps */
    memset(b, 0, sizeof *b);
}

enum { READBACK = 2, READBACK_CACHED = 3 };

/* host: mapped and coherent; else in the device's own memory. */
static int buffer_make(M0Vk *v, Buffer *b, VkDeviceSize size, VkBufferUsageFlags usage, int host)
{
    const VkBufferCreateInfo info = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage };
    if (vkCreateBuffer(v->device, &info, NULL, &b->buffer) != VK_SUCCESS) return 0;
    VkMemoryRequirements need;
    vkGetBufferMemoryRequirements(v->device, b->buffer, &need);
    const VkMemoryPropertyFlags wanted = host
        ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    VkMemoryAllocateInfo allocate = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size,
        .memoryTypeIndex = memory_type(v, need.memoryTypeBits, wanted) };
    if (host == READBACK || host == READBACK_CACHED) {
        uint32_t first = allocate.memoryTypeIndex;
        uint32_t cached = memory_type(v, need.memoryTypeBits, wanted | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (host == READBACK_CACHED && cached != UINT32_MAX) allocate.memoryTypeIndex = cached;
        uint32_t selected = allocate.memoryTypeIndex;
        if (selected != UINT32_MAX && v->reported_type != selected + 1) {
            VkPhysicalDeviceMemoryProperties memory;
            vkGetPhysicalDeviceMemoryProperties(v->physical, &memory);
            VkMemoryType type = memory.memoryTypes[selected];
            fprintf(stderr, "readback first=%u cached=%u selected=%u heap=%u flags=%#x\n",
                    first, cached, selected, type.heapIndex, type.propertyFlags);
            v->reported_type = selected + 1;
        }
    }
    if (allocate.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(v->device, &allocate, NULL, &b->memory) != VK_SUCCESS ||
        vkBindBufferMemory(v->device, b->buffer, b->memory, 0) != VK_SUCCESS ||
        (host && vkMapMemory(v->device, b->memory, 0, VK_WHOLE_SIZE, 0, &b->map) != VK_SUCCESS)) {
        buffer_free(v, b);
        return 0;
    }
    b->size = size;
    return 1;
}

static int open_device(M0Vk *v)
{
    const VkApplicationInfo application = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_0 };
    const VkInstanceCreateInfo instance = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application,
        .enabledExtensionCount = v->config.extension_count, .ppEnabledExtensionNames = v->config.extensions };
    if (vkCreateInstance(&instance, NULL, &v->instance) != VK_SUCCESS) return 0;
    if (v->config.surface && !(v->chain.surface = v->config.surface(v->config.context, v->instance))) return 0;

    uint32_t count = 0;
    if (vkEnumeratePhysicalDevices(v->instance, &count, NULL) != VK_SUCCESS || !count) return 0;
    VkPhysicalDevice *devices = calloc(count, sizeof *devices);
    if (!devices) return 0;
    int score = 0;
    if (vkEnumeratePhysicalDevices(v->instance, &count, devices) == VK_SUCCESS)
        for (uint32_t i = 0; i < count; ++i) {
            VkPhysicalDeviceProperties props;
            vkGetPhysicalDeviceProperties(devices[i], &props);
            const int rank = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 :
                             props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? 1 : 2;
            if (rank <= score) continue;
            uint32_t families = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &families, NULL);
            VkQueueFamilyProperties *queues = calloc(families, sizeof *queues);
            if (!queues) continue;
            vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &families, queues);
            for (uint32_t j = 0; j < families; ++j) {
                const VkQueueFlags need = VK_QUEUE_COMPUTE_BIT | (v->chain.surface ? VK_QUEUE_GRAPHICS_BIT : 0);
                VkBool32 shown = VK_TRUE;
                if ((queues[j].queueFlags & need) != need || (v->chain.surface &&
                    (vkGetPhysicalDeviceSurfaceSupportKHR(devices[i], j, v->chain.surface, &shown) != VK_SUCCESS || !shown)))
                    continue;
                v->physical = devices[i];
                v->family = j;
                v->valid_bits = queues[j].timestampValidBits;
                v->tick_us = props.limits.timestampPeriod / 1000.0;
                snprintf(v->name, sizeof v->name, "%s", props.deviceName);
                score = rank;
                break;
            }
            free(queues);
        }
    free(devices);
    if (!score) return 0;

    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo queue = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = v->family, .queueCount = 1, .pQueuePriorities = &priority };
    const char *const swapchain = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    const VkDeviceCreateInfo device = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
        .enabledExtensionCount = v->chain.surface ? 1u : 0u, .ppEnabledExtensionNames = &swapchain };
    if (vkCreateDevice(v->physical, &device, NULL, &v->device) != VK_SUCCESS) return 0;
    vkGetDeviceQueue(v->device, v->family, 0, &v->queue);

    const VkCommandPoolCreateInfo pool = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = v->family };
    if (vkCreateCommandPool(v->device, &pool, NULL, &v->commands) != VK_SUCCESS) return 0;
    VkCommandBufferAllocateInfo command = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = v->commands, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    if (vkAllocateCommandBuffers(v->device, &command, &v->aux_command) != VK_SUCCESS) return 0;
    const VkFenceCreateInfo fence = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT };
    if (vkCreateFence(v->device, &fence, NULL, &v->fence) != VK_SUCCESS) return 0;
    const VkSemaphoreCreateInfo semaphore = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (unsigned i = 0; i < M0_VK_RING; ++i) {
        command.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(v->device, &command, &v->slot[i].command) != VK_SUCCESS ||
            vkCreateFence(v->device, &fence, NULL, &v->slot[i].fence) != VK_SUCCESS ||
            vkCreateSemaphore(v->device, &semaphore, NULL, &v->done[i]) != VK_SUCCESS) return 0;
    }
    v->command = v->aux_command;
    v->last_submit = -1;
    return 1;
}

static int wait_fence(M0Vk *v, VkFence fence)
{
    return vkWaitForFences(v->device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
}

static int wait_slot(M0Vk *v, unsigned slot)
{
    return wait_fence(v, v->slot[slot].fence);
}

static int wait_idle(M0Vk *v)
{
    if (!wait_fence(v, v->fence)) return 0;
    for (unsigned i = 0; i < M0_VK_RING; ++i)
        if (!wait_slot(v, i)) return 0;
    return 1;
}

static int begin_command(M0Vk *v, VkCommandBuffer command)
{
    const VkCommandBufferBeginInfo info = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    return vkBeginCommandBuffer(command, &info) == VK_SUCCESS;
}

static int begin_aux(M0Vk *v)
{
    v->command = v->aux_command;
    return wait_idle(v) && begin_command(v, v->aux_command);
}

static int begin_slot(M0Vk *v, unsigned slot)
{
    v->command = v->slot[slot].command;
    return wait_slot(v, slot) && begin_command(v, v->command);
}

static int submit(M0Vk *v, VkSemaphore after, VkSemaphore signal)
{
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo info = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &v->aux_command };
    if (after) { info.waitSemaphoreCount = 1; info.pWaitSemaphores = &after; info.pWaitDstStageMask = &stage; }
    if (signal) { info.signalSemaphoreCount = 1; info.pSignalSemaphores = &signal; }
    return vkEndCommandBuffer(v->aux_command) == VK_SUCCESS && vkResetFences(v->device, 1, &v->fence) == VK_SUCCESS &&
           vkQueueSubmit(v->queue, 1, &info, v->fence) == VK_SUCCESS;
}

static int submit_slot(M0Vk *v, unsigned slot, VkSemaphore acquire, VkSemaphore ready)
{
    VkSemaphore waits[2];
    VkPipelineStageFlags stages[2];
    uint32_t wait_count = 0;
    if (v->last_submit >= 0) {
        waits[wait_count] = v->done[v->last_submit];
        stages[wait_count++] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    }
    if (acquire) {
        waits[wait_count] = acquire;
        stages[wait_count++] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    }
    VkSemaphore signals[2];
    uint32_t signal_count = 0;
    signals[signal_count++] = v->done[slot];
    if (ready) signals[signal_count++] = ready;
    VkSubmitInfo info = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
        .pCommandBuffers = &v->slot[slot].command, .waitSemaphoreCount = wait_count,
        .pWaitSemaphores = waits, .pWaitDstStageMask = stages, .signalSemaphoreCount = signal_count,
        .pSignalSemaphores = signals };
    if (vkEndCommandBuffer(v->slot[slot].command) != VK_SUCCESS ||
        vkResetFences(v->device, 1, &v->slot[slot].fence) != VK_SUCCESS ||
        vkQueueSubmit(v->queue, 1, &info, v->slot[slot].fence) != VK_SUCCESS) return 0;
    v->last_submit = (int)slot;
    return 1;
}

static void barrier(M0Vk *v, VkPipelineStageFlags from, VkAccessFlags written, VkPipelineStageFlags to, VkAccessFlags read)
{
    const VkMemoryBarrier memory = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = written, .dstAccessMask = read };
    vkCmdPipelineBarrier(v->command, from, to, 0, 1, &memory, 0, NULL, 0, NULL);
}

static int make_set(M0Vk *v, VkShaderStageFlags stage, uint32_t count, VkDescriptorSetLayout *bindings,
                    VkDescriptorPool *pool, VkDescriptorSet *set)
{
    VkDescriptorSetLayoutBinding binding[3];
    for (uint32_t i = 0; i < count; ++i)
        binding[i] = (VkDescriptorSetLayoutBinding){ i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, stage, NULL };
    const VkDescriptorSetLayoutCreateInfo layout = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = count, .pBindings = binding };
    const VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, count * 8 };
    const VkDescriptorPoolCreateInfo sizes = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 8, .poolSizeCount = 1, .pPoolSizes = &size };
    if (vkCreateDescriptorSetLayout(v->device, &layout, NULL, bindings) != VK_SUCCESS ||
        vkCreateDescriptorPool(v->device, &sizes, NULL, pool) != VK_SUCCESS) return 0;
    const VkDescriptorSetAllocateInfo allocate = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = *pool, .descriptorSetCount = 1, .pSetLayouts = bindings };
    return vkAllocateDescriptorSets(v->device, &allocate, set) == VK_SUCCESS;
}

static int alloc_set(M0Vk *v, VkDescriptorPool pool, VkDescriptorSetLayout *bindings, VkDescriptorSet *set)
{
    const VkDescriptorSetAllocateInfo allocate = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = bindings };
    return vkAllocateDescriptorSets(v->device, &allocate, set) == VK_SUCCESS;
}

static void bind_buffer(M0Vk *v, VkDescriptorSet set, uint32_t binding, VkBuffer buffer)
{
    const VkDescriptorBufferInfo info = { buffer, 0, VK_WHOLE_SIZE };
    const VkWriteDescriptorSet write = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
        .dstBinding = binding, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &info };
    vkUpdateDescriptorSets(v->device, 1, &write, 0, NULL);
}

static VkShaderModule module(M0Vk *v, const uint32_t *code, size_t size)
{
    const VkShaderModuleCreateInfo info = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = size, .pCode = code };
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(v->device, &info, NULL, &m) != VK_SUCCESS) m = VK_NULL_HANDLE;
    return m;
}

/* The picture buffer for w x h, host visible when the CPU fills it. */
static int picture(M0Vk *v, uint32_t w, uint32_t h, int host)
{
    if (v->picture.buffer && v->width == w && v->height == h && v->picture_host == host) return 1;
    if (vkDeviceWaitIdle(v->device) != VK_SUCCESS) return 0;
    buffer_free(v, &v->picture);
    if (!buffer_make(v, &v->picture, (VkDeviceSize)w * h * 4u,
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, host)) return 0;
    v->width = w;
    v->height = h;
    v->picture_host = host;
    if (v->present_set) bind_buffer(v, v->present_set, 0, v->picture.buffer);
    if (!host)
        for (unsigned i = 0; i < M0_VK_RING; ++i)
            if (v->slot[i].set) bind_buffer(v, v->slot[i].set, 2, v->picture.buffer);
    return 1;
}

static int present_pipeline(void *context, VkRenderPass pass)
{
    M0Vk *v = context;
    vkDestroyPipeline(v->device, v->present_pipeline, NULL);
    v->present_pipeline = VK_NULL_HANDLE;
    const VkShaderModule vertex = module(v, m0_present_vert_spirv, sizeof m0_present_vert_spirv);
    const VkShaderModule fragment = module(v, m0_present_frag_spirv, sizeof m0_present_frag_spirv);
    const VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vertex, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fragment, .pName = "main" } };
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
        .pColorBlendState = &blending, .pDynamicState = &dynamic, .layout = v->present_layout, .renderPass = pass };
    const int ok = vertex && fragment &&
        vkCreateGraphicsPipelines(v->device, VK_NULL_HANDLE, 1, &pipeline, NULL, &v->present_pipeline) == VK_SUCCESS;
    vkDestroyShaderModule(v->device, vertex, NULL);
    vkDestroyShaderModule(v->device, fragment, NULL);
    return ok;
}

static int open_present(M0Vk *v)
{
    const VkPushConstantRange push = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Place) };
    if (!make_set(v, VK_SHADER_STAGE_FRAGMENT_BIT, 1, &v->present_bindings, &v->present_pool, &v->present_set)) return 0;
    const VkPipelineLayoutCreateInfo layout = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &v->present_bindings, .pushConstantRangeCount = 1, .pPushConstantRanges = &push };
    v->chain.pass_changed = present_pipeline;
    v->chain.context = v;
    v->chain.usage = v->config.image_usage;
    return vkCreatePipelineLayout(v->device, &layout, NULL, &v->present_layout) == VK_SUCCESS &&
           m0_vk_swapchain_init(&v->chain, v->device);
}

M0Vk *m0_vk_open(const M0VkConfig *config)
{
    M0Vk *v = calloc(1, sizeof *v);
    const char *reuse = getenv("M0_VK_READ_REUSE");
    if (v) v->reuse_readback = reuse && !strcmp(reuse, "1");
    if (!v) return NULL;
    if (config) v->config = *config;
    if (open_device(v) && (!v->chain.surface || open_present(v))) return v;
    m0_vk_close(v);
    return NULL;
}

void m0_vk_close(M0Vk *v)
{
    if (!v) return;
    if (v->device) {
        vkDeviceWaitIdle(v->device);
        buffer_free(v, &v->picture);
        buffer_free(v, &v->memory);
        for (unsigned i = 0; i < M0_VK_RING; ++i) {
            buffer_free(v, &v->slot[i].regs);
            buffer_free(v, &v->slot[i].staging);
            if (v->slot[i].fence) vkDestroyFence(v->device, v->slot[i].fence, NULL);
            if (v->done[i]) vkDestroySemaphore(v->device, v->done[i], NULL);
        }
        buffer_free(v, &v->window);
        buffer_free(v, &v->readback);
        vkDestroyPipeline(v->device, v->pipeline, NULL);
        vkDestroyPipelineLayout(v->device, v->layout, NULL);
        vkDestroyDescriptorPool(v->device, v->pool, NULL);
        vkDestroyDescriptorSetLayout(v->device, v->bindings, NULL);
        vkDestroyPipeline(v->device, v->present_pipeline, NULL);
        vkDestroyPipelineLayout(v->device, v->present_layout, NULL);
        vkDestroyDescriptorPool(v->device, v->present_pool, NULL);
        vkDestroyDescriptorSetLayout(v->device, v->present_bindings, NULL);
        if (v->timers) vkDestroyQueryPool(v->device, v->timers, NULL);
        vkDestroyFence(v->device, v->fence, NULL);
        vkDestroyCommandPool(v->device, v->commands, NULL);
    }
    if (v->instance) {
        m0_vk_swapchain_destroy(&v->chain, v->instance, v->device);
        vkDestroyDevice(v->device, NULL);
        vkDestroyInstance(v->instance, NULL);
    }
    free(v->copies);
    free(v);
}

const char *m0_vk_device_name(const M0Vk *v) { return v->name; }

int m0_vk_compositor(M0Vk *v, const uint32_t *spirv, size_t spirv_size, uint32_t width, uint32_t height,
                     uint32_t memory_size, uint32_t reg_words)
{
    if (v->pipeline) return 0;
    v->cwidth = width;
    v->cheight = height;
    v->pwidth = width;
    v->pheight = height;
    v->memory_size = memory_size;
    v->reg_words = reg_words;
    if (!buffer_make(v, &v->memory, memory_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0) ||
        !make_set(v, VK_SHADER_STAGE_COMPUTE_BIT, 3, &v->bindings, &v->pool, &v->slot[0].set) ||
        !picture(v, width, height, 0)) return 0;
    for (unsigned i = 0; i < M0_VK_RING; ++i) {
        if (!buffer_make(v, &v->slot[i].regs, (VkDeviceSize)height * reg_words * 4u,
                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 1)) return 0;
        if (i && !alloc_set(v, v->pool, &v->bindings, &v->slot[i].set)) return 0;
        bind_buffer(v, v->slot[i].set, 0, v->memory.buffer);
        bind_buffer(v, v->slot[i].set, 1, v->slot[i].regs.buffer);
        bind_buffer(v, v->slot[i].set, 2, v->picture.buffer);
    }
    const VkPushConstantRange push = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Span) };
    const VkPipelineLayoutCreateInfo layout = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &v->bindings, .pushConstantRangeCount = 1, .pPushConstantRanges = &push };
    if (vkCreatePipelineLayout(v->device, &layout, NULL, &v->layout) != VK_SUCCESS) return 0;
    const VkShaderModule shader = module(v, spirv, spirv_size);
    if (!shader) return 0;
    const VkComputePipelineCreateInfo pipeline = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                   .module = shader, .pName = "main" },
        .layout = v->layout };
    const VkResult result = vkCreateComputePipelines(v->device, VK_NULL_HANDLE, 1, &pipeline, NULL, &v->pipeline);
    vkDestroyShaderModule(v->device, shader, NULL);
    return result == VK_SUCCESS;
}

void m0_vk_compositor_picture(M0Vk *v, uint32_t width, uint32_t height)
{
    v->pwidth = width;
    v->pheight = height;
}

/* The patches of one line: copies from the staging buffer into the video memory. */
static void record_patches(M0Vk *v, const M0VCapture *c, uint32_t from, uint32_t to, unsigned slot)
{
    for (uint32_t i = from; i < to; ++i)
        v->copies[i - from] = (VkBufferCopy){ c->patch[i].src, c->patch[i].dst, c->patch[i].size };
    barrier(v, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    if (v->timers) ++v->patch_barriers;
    if (to != from) {
        vkCmdCopyBuffer(v->command, v->slot[slot].staging.buffer, v->memory.buffer, to - from, v->copies);
        if (v->timers) ++v->patch_copies;
    }
    barrier(v, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    if (v->timers) ++v->patch_barriers;
}

void m0_vk_replay_barriers(M0Vk *v, int enabled) { v->replay_barriers = enabled; }
unsigned m0_vk_patch_barriers(const M0Vk *v) { return v->patch_barriers; }
unsigned m0_vk_patch_copies(const M0Vk *v) { return v->patch_copies; }

void m0_vk_limit_dispatch_lines(M0Vk *v, unsigned lines) { v->max_lines = lines; }

int m0_vk_enable_timing(M0Vk *v, int split)
{
    if (!v->valid_bits || v->timers) return 0;
    v->split = !!split;
    const VkQueryPoolCreateInfo info = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 4u + v->split };
    return vkCreateQueryPool(v->device, &info, NULL, &v->timers) == VK_SUCCESS;
}

int m0_vk_finish_frame(M0Vk *v) { return wait_idle(v); }

int m0_vk_times_us(M0Vk *v, double *composition, double *copy, double phases[2])
{
    uint64_t ticks[5];
    if (!v->timers || vkGetQueryPoolResults(v->device, v->timers, 0, 4u + v->split, sizeof ticks, ticks,
            sizeof ticks[0], VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return 0;
    const uint64_t mask = UINT64_MAX >> (64 - v->valid_bits);
    if (v->split) {
        const uint64_t before = (ticks[4] - ticks[0]) & mask;
        const uint64_t after = (ticks[1] - ticks[4]) & mask;
        const uint64_t total = (ticks[1] - ticks[0]) & mask;
        if (before > total || after != total - before) return 0;
        phases[0] = before * v->tick_us;
        phases[1] = after * v->tick_us;
    }
    *composition = ((ticks[1] - ticks[0]) & mask) * v->tick_us;
    *copy = ((ticks[3] - ticks[2]) & mask) * v->tick_us;
    return 1;
}

static int composite(M0Vk *v, const M0VCapture *c, unsigned slot)
{
    if (!v->pipeline || c->failed || c->memory_size > v->memory_size || c->reg_words != v->reg_words ||
        c->lines != v->cheight || !picture(v, v->pwidth, v->pheight, 0)) return 0;
    if (c->used > v->slot[slot].staging.size) {
        VkDeviceSize size = v->slot[slot].staging.size ? v->slot[slot].staging.size : 2u * v->memory_size;
        while (size < c->used) size *= 2;
        buffer_free(v, &v->slot[slot].staging);
        if (!buffer_make(v, &v->slot[slot].staging, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1)) return 0;
    }
    if (c->patches > v->copy_capacity) {
        VkBufferCopy *copies = realloc(v->copies, c->patches * sizeof *copies);
        if (!copies) return 0;
        v->copies = copies;
        v->copy_capacity = c->patches;
    }
    if (c->used) memcpy(v->slot[slot].staging.map, c->data, c->used);
    memcpy((uint32_t *)v->slot[slot].regs.map + (size_t)c->first * c->reg_words,
           c->regs + (size_t)c->first * c->reg_words, (size_t)(c->end - c->first) * c->reg_words * 4u);
    if (!begin_slot(v, slot)) return 0;
    if (v->timers) {
        v->dispatches = v->patch_barriers = v->patch_copies = 0;
        vkCmdResetQueryPool(v->command, v->timers, 0, 2);
        if (v->split) vkCmdResetQueryPool(v->command, v->timers, 4, 1);
        vkCmdWriteTimestamp(v->command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, v->timers, 0);
    }
    /* the frame before may still be read by its presentation */
    barrier(v, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0);
    vkCmdBindPipeline(v->command, VK_PIPELINE_BIND_POINT_COMPUTE, v->pipeline);
    vkCmdBindDescriptorSets(v->command, VK_PIPELINE_BIND_POINT_COMPUTE, v->layout, 0, 1, &v->slot[slot].set, 0, NULL);
    /* lines that share the same video memory are one dispatch */
    uint32_t patch = 0;
    for (uint32_t line = c->first; line < c->end; ) {
        uint32_t next = patch;
        while (next < c->patches && c->patch[next].line <= line) ++next;
        if (next != patch) record_patches(v, c, patch, next, slot);
        else if (v->replay_barriers && line != c->first)
            record_patches(v, c, patch, patch, slot);
        patch = next;
        uint32_t stop = patch < c->patches && c->patch[patch].line < c->end ? c->patch[patch].line : c->end;
        /* Subdivide a stable span without replaying transfers or barriers. */
        if (v->max_lines && stop - line > v->max_lines) stop = line + v->max_lines;
        const Span span = { line, stop - line, v->reg_words, v->cwidth };
        vkCmdPushConstants(v->command, v->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof span, &span);
        /* Later patches and barriers belong to the second interval. */
        if (v->timers && v->split && line == c->first)
            vkCmdWriteTimestamp(v->command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, v->timers, 4);
        vkCmdDispatch(v->command, (v->cwidth + 31u) >> 5, span.count, 1);
        if (v->timers) ++v->dispatches;
        line = stop;
    }
    barrier(v, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
    if (v->timers) vkCmdWriteTimestamp(v->command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, v->timers, 1);
    v->picture_bgr = v->compositor_bgr;
    return 1;
}

int m0_vk_composite(M0Vk *v, M0VCapture *c)
{
    if (!c->end) return 1;      /* nothing was drawn: the picture stays */
    const unsigned slot = v->next_slot;
    if (!wait_slot(v, slot) || !composite(v, c, slot) ||
        !submit_slot(v, slot, VK_NULL_HANDLE, VK_NULL_HANDLE)) {
        m0_vc_invalidate(c);
        return 0;
    }
    v->next_slot = (slot + 1) % M0_VK_RING;
    v->picture_bgr = v->compositor_bgr;
    m0_vc_reset(c);
    return 1;
}

int m0_vk_upload(M0Vk *v, const uint32_t *pixels, uint32_t width, uint32_t height, uint32_t stride)
{
    if (!wait_idle(v) || !picture(v, width, height, 1)) return 0;
    v->picture_bgr = 0;
    uint32_t *to = v->picture.map;
    for (uint32_t y = 0; y < height; ++y)
        memcpy(to + (size_t)y * width, pixels + (size_t)y * stride, (size_t)width * 4u);
    return 1;
}

void m0_vk_extent(const M0Vk *v, uint32_t *width, uint32_t *height)
{
    *width = v->chain.extent.width;
    *height = v->chain.extent.height;
}

void m0_vk_resized(M0Vk *v) { v->chain.rebuild = 1; }

/* Tests: the image drawn, copied before it goes to the window. */
static void copy_window(M0Vk *v)
{
    const uint32_t w = v->chain.extent.width, h = v->chain.extent.height;
    v->window_w = v->window_h = 0;
    if (v->window.size < (VkDeviceSize)w * h * 4u) {
        buffer_free(v, &v->window);
        if (!buffer_make(v, &v->window, (VkDeviceSize)w * h * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1)) return;
    }
    VkImageMemoryBarrier move = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = v->chain.images[v->chain.index], .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier(v->command, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &move);
    const VkBufferImageCopy copy = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { w, h, 1 } };
    vkCmdCopyImageToBuffer(v->command, move.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, v->window.buffer, 1, &copy);
    move.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    move.dstAccessMask = 0;
    move.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    move.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    vkCmdPipelineBarrier(v->command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, NULL, 0, NULL, 1, &move);
    barrier(v, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    v->window_w = w;
    v->window_h = h;
}

void m0_vk_compositor_bgr555(M0Vk *v) { v->compositor_bgr = 1; }

int m0_vk_present(M0Vk *v, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t filter)
{
    return m0_vk_present_capture(v, x, y, w, h, filter, NULL);
}

int m0_vk_present_capture(M0Vk *v, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t filter, M0VCapture *capture)
{
    const int recorded = capture && capture->end;
    if (!v->chain.surface) return !recorded || m0_vk_composite(v, capture);
    const unsigned slot = v->next_slot;
    if (!wait_slot(v, slot)) {
        if (recorded) m0_vc_invalidate(capture);
        return 0;
    }
    if (recorded) {
        if (!composite(v, capture, slot)) {
            m0_vc_invalidate(capture);
            return 0;
        }
        v->picture_bgr = v->compositor_bgr;
    } else if (!v->picture.buffer || !begin_slot(v, slot)) return 0;
    uint32_t dw = 0, dh = 0;
    if (v->config.size) v->config.size(v->config.context, &dw, &dh);
    const int got = m0_vk_swapchain_acquire(&v->chain, v->physical, v->device, v->family, dw, dh, v->config.pace);
    /* Keep incremental VRAM current even when the window is minimized. */
    if (got <= 0) {
        const int submitted = !recorded || submit_slot(v, slot, VK_NULL_HANDLE, VK_NULL_HANDLE);
        if (submitted && recorded) {
            v->next_slot = (slot + 1) % M0_VK_RING;
            m0_vc_reset(capture);
        }
        return submitted && got == 0;
    }
    barrier(v, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    m0_vk_swapchain_begin(&v->chain, v->command);
    const int32_t left = x > 0 ? x : 0, top = y > 0 ? y : 0;
    const int32_t right = x + w < (int32_t)v->chain.extent.width ? x + w : (int32_t)v->chain.extent.width;
    const int32_t bottom = y + h < (int32_t)v->chain.extent.height ? y + h : (int32_t)v->chain.extent.height;
    if (w > 0 && h > 0 && right > left && bottom > top) {
        const VkViewport viewport = { 0, 0, (float)v->chain.extent.width, (float)v->chain.extent.height, 0, 1 };
        const VkRect2D scissor = { { left, top }, { (uint32_t)(right - left), (uint32_t)(bottom - top) } };
        const Place place = { v->width, v->height, filter, x, y, w, h, v->picture_bgr };
        vkCmdBindPipeline(v->command, VK_PIPELINE_BIND_POINT_GRAPHICS, v->present_pipeline);
        vkCmdBindDescriptorSets(v->command, VK_PIPELINE_BIND_POINT_GRAPHICS, v->present_layout, 0, 1, &v->present_set, 0, NULL);
        vkCmdSetViewport(v->command, 0, 1, &viewport);
        vkCmdSetScissor(v->command, 0, 1, &scissor);
        vkCmdPushConstants(v->command, v->present_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof place, &place);
        vkCmdDraw(v->command, 3, 1, 0, 0);
    }
    vkCmdEndRenderPass(v->command);
    if (v->config.image_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) copy_window(v);
    const int submitted = submit_slot(v, slot, v->chain.acquired, v->chain.ready[v->chain.index]);
    const int presented = submitted && m0_vk_swapchain_present(&v->chain, v->queue);
    if (recorded) {
        if (submitted) m0_vc_reset(capture);
        else m0_vc_invalidate(capture);
    }
    if (submitted) v->next_slot = (slot + 1) % M0_VK_RING;
    return presented;
}

unsigned m0_vk_dispatches(const M0Vk *v) { return v->dispatches; }
M0VkReadTimes m0_vk_read_times_us(const M0Vk *v) { return v->read_times; }

static double read_clock_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1000.;
}

static void read_split(double *start, double *duration)
{
    double end = read_clock_us();
    *duration = end - *start;
    *start = end;
}

VkDeviceSize m0_vk_read_capacity(const M0Vk *v) { return v->readback.size; }

int m0_vk_read(M0Vk *v, uint32_t *pixels)
{
    Buffer *host = &v->readback;
    const VkDeviceSize size = (VkDeviceSize)v->width * v->height * 4u;
    if (!v->picture.buffer || !wait_idle(v)) return 0;
    const char *mode = getenv("M0_VK_READ_CACHED");
    int host_mode = mode && !strcmp(mode, "1") ? READBACK_CACHED : READBACK;
    double start = v->timers ? read_clock_us() : 0;
    /* The previous transfer has finished. Copy only the current frame on shrink. */
    if (!host->buffer || host->size < size || host_mode != v->readback_mode) {
        if (host->buffer) buffer_free(v, host);
        if (!buffer_make(v, host, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host_mode)) return 0;
        v->readback_mode = host_mode;
    }
    if (v->timers) read_split(&start, &v->read_times.allocation);
    int ok = begin_aux(v);
    if (ok) {
        if (v->timers) {
            vkCmdResetQueryPool(v->command, v->timers, 2, 2);
            vkCmdWriteTimestamp(v->command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, v->timers, 2);
        }
        barrier(v, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        const VkBufferCopy copy = { 0, 0, size };
        vkCmdCopyBuffer(v->command, v->picture.buffer, host->buffer, 1, &copy);
        barrier(v, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
        if (v->timers) vkCmdWriteTimestamp(v->command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, v->timers, 3);
        if (v->timers) read_split(&start, &v->read_times.recording);
        ok = submit(v, VK_NULL_HANDLE, VK_NULL_HANDLE);
        if (v->timers) read_split(&start, &v->read_times.submission);
        if (ok) ok = wait_idle(v);
        if (v->timers) read_split(&start, &v->read_times.wait);
    }
    if (ok) memcpy(pixels, host->map, (size_t)size);
    if (v->timers) read_split(&start, &v->read_times.copy);
    if (ok && v->picture_bgr) {
        for (size_t i = 0; i < size / 4; ++i) {
            uint32_t c = pixels[i];
            pixels[i] = 0xff000000u | ((c & 31u) << 19) | ((c & 992u) << 6) | ((c >> 10 & 31u) << 3);
        }
    }
    if (v->timers) read_split(&start, &v->read_times.conversion);
    if (!v->reuse_readback) buffer_free(v, host);
    if (v->timers) read_split(&start, &v->read_times.release);
    return ok;
}

int m0_vk_read_window(M0Vk *v, uint32_t *pixels, uint32_t capacity)
{
    const size_t count = (size_t)v->window_w * v->window_h;
    if (!count || count > capacity || !wait_idle(v)) return 0;
    memcpy(pixels, v->window.map, count * 4u);
    if (v->chain.format == VK_FORMAT_R8G8B8A8_UNORM)        /* given as B8G8R8A8 */
        for (size_t i = 0; i < count; ++i)
            pixels[i] = (pixels[i] & 0xff00ff00u) | (pixels[i] & 0xffu) << 16 | ((pixels[i] >> 16) & 0xffu);
    return 1;
}
