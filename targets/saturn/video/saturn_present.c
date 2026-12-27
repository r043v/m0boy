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

void saturn_present_close(SaturnPresent *p, VkInstance instance, VkDevice device)
{
    if (device) {
        vkDestroyPipeline(device, p->pipeline, NULL);
        vkDestroyPipelineLayout(device, p->layout, NULL);
        vkDestroyDescriptorPool(device, p->pool, NULL);
        vkDestroyDescriptorSetLayout(device, p->bindings, NULL);
    }
    m0_vk_swapchain_destroy(&p->chain, instance, device);
    if (p->window) {
        SDL_DestroyWindow(p->window);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }
}

typedef struct { uint32_t size, first; int32_t at[2], to[2]; uint32_t filtering, crt, lines; } Place;

static int open_pipeline(void *context, VkRenderPass pass);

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
    p->device = device;
    p->chain.pass_changed = open_pipeline;
    p->chain.context = p;
    return m0_vk_swapchain_init(&p->chain, device);
}

/* The pipeline of the window's pass (m0_vk_swapchain.h). */
static int open_pipeline(void *context, VkRenderPass pass)
{
    SaturnPresent *p = context;
    const VkDevice device = p->device;
    vkDestroyPipeline(device, p->pipeline, NULL);
    p->pipeline = VK_NULL_HANDLE;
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
        .pColorBlendState = &blending, .pDynamicState = &dynamic, .layout = p->layout, .renderPass = pass };
    ok = ok && vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipeline, NULL, &p->pipeline) == VK_SUCCESS;
    vkDestroyShaderModule(device, modules[0], NULL);
    vkDestroyShaderModule(device, modules[1], NULL);
    return ok;
}

int saturn_present_acquire(SaturnPresent *p, VkPhysicalDevice physical, VkDevice device, uint32_t family)
{
    int w, h;
    SDL_Vulkan_GetDrawableSize(p->window, &w, &h);
    /* the display's refresh is waited for, unless SATURN_VSYNC=0 (or mailbox) or an unpaced run asks otherwise */
    const char *sync = getenv("SATURN_VSYNC");
    const M0VkPresentPace pace = sync && !strcmp(sync, "mailbox") ? M0_VK_PRESENT_MAILBOX :
        (sync ? strcmp(sync, "0") != 0 : !getenv("DEEPEEL_NO_PACE")) ? M0_VK_PRESENT_VSYNC : M0_VK_PRESENT_UNPACED;
    return m0_vk_swapchain_acquire(&p->chain, physical, device, family, w > 0 ? (uint32_t)w : 0, h > 0 ? (uint32_t)h : 0, pace);
}

SDL_Rect saturn_present_place(const SaturnPresent *p, uint32_t w, uint32_t h, double aspect)
{
    return pc_display_place((PcDisplay)p->mode, (int)p->chain.extent.width, (int)p->chain.extent.height, (int)w, (int)h, aspect);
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
    m0_vk_swapchain_begin(&p->chain, cmd);
    /* the picture's place, cut to the window */
    const int32_t x = SDL_max(at.x, 0), y = SDL_max(at.y, 0);
    const int32_t right = SDL_min(at.x + at.w, (int)p->chain.extent.width), bottom = SDL_min(at.y + at.h, (int)p->chain.extent.height);
    if (display_on && right > x && bottom > y) {
        const VkViewport viewport = { 0, 0, (float)p->chain.extent.width, (float)p->chain.extent.height, 0, 1 };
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
    return m0_vk_swapchain_present(&p->chain, queue);
}
