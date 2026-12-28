/* The enlarged picture of the VDP1 drawn by the GPU's rasteriser, inside saturn_vulkan.c.
 *
 * The machine's own picture keeps the compute shaders, to the dot.  The enlarged ones are for the eyes: here a shape is
 * two triangles (a mesh when it is folded), an instance each, blended by the GPU in the order of the list
 * (vdp1_raster.vert, vdp1_raster.frag).  An image holds them, a layer each: the two frame buffers, then with `smooth` the
 * frames between.  A smaller scale uses the corner of the layer.
 *
 * SATURN_RASTER=0, or a queue without graphics: the compute shaders again, over buffers. */

#ifdef SATURN_VULKAN_VDP1_TYPES

enum { RASTER_OPAQUE, RASTER_HALF, RASTER_SHADOW, RASTER_MSB_ON, RASTER_VEIL, RASTER_BLENDS };
/* SATURN_MESH=alpha: the dots of mesh shapes go to a second target, a layer per picture after the pictures; whatever is
 * drawn over them empties it, and vdp2.comp mixes what is left with what shows under it. */
#define RASTER_LAYERS(v) (LARGE_PICTURES(v) << (v)->raster.veils)
enum {   /* what a batch adds, in place of the lists of vdp1_shapes.comp for the frame between */
    RASTER_LIST = BATCH_SHAPES * SATURN_VDP1_SHAPE_WORDS * 4,
    RASTER_STOPS = BATCH_CHUNKS, RASTER_STOPS_AT = 2 * RASTER_LIST,          /* one list a picture, the groups of rows */
    RASTER_RESULT_AT = RASTER_STOPS_AT + RASTER_STOPS * 4,                   /* the GPU's: a word a row */
    RASTER_BYTES = RASTER_RESULT_AT + RASTER_STOPS * 16 * 4,
    RASTER_FOLDED = 1, RASTER_LINE = 2, RASTER_HIGH_SPEED = 4,               /* word 14 of a shape there */
    RASTER_MESH = 8 * 8 * 6,
    RASTER_OUTLINE = 10 * 3,   // the fan of a quad's outline (vdp1_raster.vert)
};
typedef struct {
    int on, veils;
    VkImage image;
    VkDeviceMemory memory;
    VkImageView layers[8], all;
    VkFramebuffer targets[4];
    VkRenderPass pass;
    VkSampler sampler;
    VkPipeline shapes[RASTER_BLENDS], store, stops;
    unsigned groups, between;                       /* of rows with end codes; shapes of the frame between */
} Raster;

#else

static int raster_wanted(void)
{
    const char *text = getenv("SATURN_RASTER");
    return !text || strcmp(text, "0");
}

static int raster_image(SaturnVulkan *v)
{
    Raster *r = &v->raster;
    const uint32_t layers = RASTER_LAYERS(v);
    const VkImageCreateInfo image = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { 512 * v->scale, 256 * v->scale, 1 }, .mipLevels = 1, .arrayLayers = layers,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    };
    if (vkCreateImage(v->device, &image, NULL, &r->image) != VK_SUCCESS) return 0;
    VkMemoryRequirements needs;
    VkPhysicalDeviceMemoryProperties types;
    vkGetImageMemoryRequirements(v->device, r->image, &needs);
    vkGetPhysicalDeviceMemoryProperties(v->physical, &types);
    for (uint32_t i = 0; i < types.memoryTypeCount && !r->memory; i++) {
        if (!(needs.memoryTypeBits >> i & 1) || !(types.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
        const VkMemoryAllocateInfo memory = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = needs.size, .memoryTypeIndex = i };
        if (vkAllocateMemory(v->device, &memory, NULL, &r->memory) != VK_SUCCESS) r->memory = VK_NULL_HANDLE;
    }
    if (!r->memory || vkBindImageMemory(v->device, r->image, r->memory, 0) != VK_SUCCESS) return 0;

    const VkAttachmentDescription attachment = {
        .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, .finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
    const VkAttachmentDescription attachments[2] = { attachment, attachment };
    const VkAttachmentReference color[2] = { { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL }, { 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL } };
    const uint32_t targets = 1u + (uint32_t)r->veils;
    const VkSubpassDescription subpass = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = targets, .pColorAttachments = color };
    const VkPipelineStageFlags compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    const VkAccessFlags drawn = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    const VkSubpassDependency around[2] = {
        { .srcSubpass = VK_SUBPASS_EXTERNAL, .dstSubpass = 0,
          .srcStageMask = compute | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
          .dstStageMask = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
          .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
          .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | drawn },
        { .srcSubpass = 0, .dstSubpass = VK_SUBPASS_EXTERNAL,
          .srcStageMask = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
          .dstStageMask = compute | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
          .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
          .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | drawn },
    };
    const VkRenderPassCreateInfo pass = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = targets, .pAttachments = attachments,
        .subpassCount = 1, .pSubpasses = &subpass, .dependencyCount = 2, .pDependencies = around,
    };
    if (vkCreateRenderPass(v->device, &pass, NULL, &r->pass) != VK_SUCCESS) return 0;
    VkImageViewCreateInfo view = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = r->image, .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers },
    };
    if (vkCreateImageView(v->device, &view, NULL, &r->all) != VK_SUCCESS) return 0;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.subresourceRange.layerCount = 1;
    for (uint32_t i = 0; i < layers; i++) {
        view.subresourceRange.baseArrayLayer = i;
        if (vkCreateImageView(v->device, &view, NULL, &r->layers[i]) != VK_SUCCESS) return 0;
    }
    for (uint32_t i = 0; i < LARGE_PICTURES(v); i++) {
        const VkImageView views[2] = { r->layers[i], r->veils ? r->layers[i + LARGE_PICTURES(v)] : VK_NULL_HANDLE };
        const VkFramebufferCreateInfo target = {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = r->pass, .attachmentCount = targets, .pAttachments = views,
            .width = 512 * v->scale, .height = 256 * v->scale, .layers = 1,
        };
        if (vkCreateFramebuffer(v->device, &target, NULL, &r->targets[i]) != VK_SUCCESS) return 0;
    }
    const VkSamplerCreateInfo sampler = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    };
    return vkCreateSampler(v->device, &sampler, NULL, &r->sampler) == VK_SUCCESS;
}

/* What vdp2.comp reads the sprites of the enlarged picture from. */
static void raster_bind(SaturnVulkan *v, VkDescriptorSet set)
{
    const VkDescriptorImageInfo image = { v->raster.sampler, v->raster.all, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    const VkWriteDescriptorSet write = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 5, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &image,
    };
    vkUpdateDescriptorSets(v->device, 1, &write, 0, NULL);
}

static VkShaderModule raster_module(SaturnVulkan *v, const uint32_t *code, size_t size)
{
    const VkShaderModuleCreateInfo info = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code };
    VkShaderModule module = VK_NULL_HANDLE;
    return vkCreateShaderModule(v->device, &info, NULL, &module) == VK_SUCCESS ? module : VK_NULL_HANDLE;
}

static int raster_pipeline(SaturnVulkan *v, VkShaderModule vertex, VkShaderModule fragment, int blend, VkPipeline *out)
{
    if (!vertex || !fragment) return 0;
    const VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vertex, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fragment, .pName = "main" },
    };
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
    /* alpha says whether the dot under this one is a colour (vdp1_raster.frag) */
    const VkPipelineColorBlendAttachmentState mix = {
        .blendEnable = blend == RASTER_HALF || blend == RASTER_SHADOW,
        .srcColorBlendFactor = blend == RASTER_HALF ? VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA : VK_BLEND_FACTOR_ZERO,
        .dstColorBlendFactor = blend == RASTER_HALF ? VK_BLEND_FACTOR_DST_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
        .srcAlphaBlendFactor = blend == RASTER_HALF ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ZERO,
        .dstAlphaBlendFactor = blend == RASTER_HALF ? VK_BLEND_FACTOR_ZERO : VK_BLEND_FACTOR_ONE,
        .colorWriteMask = 15,
    };
    VkPipelineColorBlendAttachmentState both[2] = { mix, { .colorWriteMask = 15 } };
    if (blend == RASTER_MSB_ON) {   /* the alpha only, the larger one: a colour stays, a palette code gets its mark */
        both[0] = (VkPipelineColorBlendAttachmentState){
            .blendEnable = VK_TRUE, .srcColorBlendFactor = VK_BLEND_FACTOR_ONE, .dstColorBlendFactor = VK_BLEND_FACTOR_ONE,
            .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
            .alphaBlendOp = VK_BLEND_OP_MAX, .colorWriteMask = VK_COLOR_COMPONENT_A_BIT };
        both[1].colorWriteMask = 0;
    }
    if (blend == RASTER_VEIL) both[0] = (VkPipelineColorBlendAttachmentState){ 0 };   /* what is under stays */
    const VkPipelineColorBlendStateCreateInfo blending = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1u + (uint32_t)v->raster.veils, .pAttachments = both };
    const VkDynamicState moving[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    const VkPipelineDynamicStateCreateInfo dynamic = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = moving };
    const VkGraphicsPipelineCreateInfo pipeline = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = stages, .pVertexInputState = &input,
        .pInputAssemblyState = &assembly, .pViewportState = &viewport, .pRasterizationState = &raster, .pMultisampleState = &samples,
        .pColorBlendState = &blending, .pDynamicState = &dynamic, .layout = v->layout, .renderPass = v->raster.pass,
    };
    return vkCreateGraphicsPipelines(v->device, VK_NULL_HANDLE, 1, &pipeline, NULL, out) == VK_SUCCESS;
}

static int raster_pipelines(SaturnVulkan *v)
{
    Raster *r = &v->raster;
    const VkShaderModule modules[4] = {
        raster_module(v, saturn_vdp1_raster_vert_spirv, sizeof saturn_vdp1_raster_vert_spirv),
        raster_module(v, saturn_vdp1_raster_frag_spirv, sizeof saturn_vdp1_raster_frag_spirv),
        raster_module(v, saturn_vdp1_store_vert_spirv, sizeof saturn_vdp1_store_vert_spirv),
        raster_module(v, saturn_vdp1_store_frag_spirv, sizeof saturn_vdp1_store_frag_spirv),
    };
    int ok = raster_pipeline(v, modules[2], modules[3], RASTER_OPAQUE, &r->store) &&
             create_pipeline(v, saturn_vdp1_stops_spirv, sizeof saturn_vdp1_stops_spirv, 1, 0, &r->stops);
    for (int blend = 0; ok && blend < (r->veils ? RASTER_BLENDS : RASTER_VEIL); blend++) ok = raster_pipeline(v, modules[0], modules[1], blend, &r->shapes[blend]);
    for (unsigned i = 0; i < 4; i++) vkDestroyShaderModule(v->device, modules[i], NULL);
    return ok;
}

static void raster_close(SaturnVulkan *v)
{
    Raster *r = &v->raster;
    for (unsigned i = 0; i < RASTER_BLENDS; i++) vkDestroyPipeline(v->device, r->shapes[i], NULL);
    vkDestroyPipeline(v->device, r->store, NULL);
    vkDestroyPipeline(v->device, r->stops, NULL);
    vkDestroySampler(v->device, r->sampler, NULL);
    for (unsigned i = 0; i < 4; i++) vkDestroyFramebuffer(v->device, r->targets[i], NULL);
    for (unsigned i = 0; i < 8; i++) vkDestroyImageView(v->device, r->layers[i], NULL);
    vkDestroyImageView(v->device, r->all, NULL);
    vkDestroyRenderPass(v->device, r->pass, NULL);
    vkDestroyImage(v->device, r->image, NULL);
    vkFreeMemory(v->device, r->memory, NULL);
}

static void raster_layout(SaturnVulkan *v, VkCommandBuffer command, VkImageLayout from, VkImageLayout to)
{
    const VkImageMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = v->raster.image, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, RASTER_LAYERS(v) },
    };
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
}

static void raster_clear(SaturnVulkan *v, VkCommandBuffer command)
{
    const VkClearColorValue black = {{0}};
    const VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, RASTER_LAYERS(v) };
    raster_layout(v, command, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdClearColorImage(command, v->raster.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
    raster_layout(v, command, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

static void raster_begin(SaturnVulkan *v, VkCommandBuffer command, unsigned picture, unsigned scale)
{
    const VkRect2D area = { { 0, 0 }, { 512 * scale, 256 * scale } };
    const VkRenderPassBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = v->raster.pass, .framebuffer = v->raster.targets[picture], .renderArea = area };
    const VkViewport viewport = { 0, 0, 512.0f * (float)scale, 256.0f * (float)scale, 0, 1 };
    vkCmdBeginRenderPass(command, &begin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdSetViewport(command, 0, 1, &viewport);
    vkCmdSetScissor(command, 0, 1, &area);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, v->layout, 0, 1, &v->large_set, 0, NULL);
}

/* large_store(): what the bus wrote, `from` words of the frame buffer it has now, in the buffer of the enlarged picture. */
static void raster_store(SaturnVulkan *v, VkCommandBuffer command, unsigned picture, unsigned scale, uint32_t mode, uint32_t from)
{
    const uint32_t push[4] = { scale | v->margin << 8, (1u + (picture & 1)) * SPRITE_BYTES / 4, mode, from };
    raster_begin(v, command, picture, scale);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, v->raster.store);
    vkCmdPushConstants(command, v->layout, PUSH_STAGES, 0, sizeof push, push);
    vkCmdDraw(command, 3, 1, 0, 0);
    vkCmdEndRenderPass(command);
}

/* The window of eraseRow() (vdp1.comp), over the enlarged picture. */
static void raster_erase(SaturnVulkan *v, VkCommandBuffer command, const uint32_t push[4], unsigned scale)
{
    const unsigned y0 = push[1] & 0x1ff, y1 = push[1] >> 9 & 0x1ff, rotate = push[1] >> 18 & 1, fill = push[3];
    unsigned x0 = push[2] & 0x3ff, x1 = push[2] >> 10 & 0x3ff;
    if (v->margin && !rotate) {
        if (x0) x0 += v->margin;
        x1 += x1 >= 320 ? 2 * v->margin : v->margin;
    }
    const unsigned most = rotate ? 256 : 512;
    if (x0 >= x1 || y0 > y1) return;
    if (x1 > most) { if (rotate) x0 = 0; x1 = most; }    /* a rotated row wraps */
    if (x0 >= x1) return;
    const VkClearAttachment color = { VK_IMAGE_ASPECT_COLOR_BIT, 0, { .color = {{
        fill & 0x8000 ? (float)(fill & 31) * 8 / 255 : (float)(fill & 255) / 255,
        fill & 0x8000 ? (float)(fill >> 5 & 31) * 8 / 255 : (float)(fill >> 8) / 255,
        fill & 0x8000 ? (float)(fill >> 10 & 31) * 8 / 255 : 0, fill & 0x8000 ? 128.0f / 255 : 0 }} } };
    for (unsigned y = y0; y <= y1;) {                    /* rows past 255 come back, in the other half when rotated */
        const unsigned half = y >> 8, last = y1 >> 8 > half ? half << 8 | 255 : y1, left = rotate && half ? 256 : 0;
        const VkClearRect rect = { { { (int32_t)((x0 + left) * scale), (int32_t)((y & 255) * scale) },
                                     { (x1 - x0) * scale, (last - y + 1) * scale } }, 0, 1 };
        vkCmdClearAttachments(command, 1, &color, 1, &rect);
        if (v->raster.veils) {
            const VkClearAttachment none = { VK_IMAGE_ASPECT_COLOR_BIT, 1, { .color = {{0}} } };
            vkCmdClearAttachments(command, 1, &none, 1, &rect);
        }
        y = last + 1;
    }
}

/* The quad crosses itself or has a hollow: its dots are not between its edges one way only. */
static int raster_folded(const uint32_t w[SATURN_VDP1_SHAPE_WORDS])
{
    int left = 0, right = 0;
    for (unsigned i = 0; i < 4; i++) {
        const unsigned j = (i + 1) & 3, k = (i + 2) & 3;
        const int64_t turn = (int64_t)((int16_t)w[j] - (int16_t)w[i]) * (((int32_t)w[k] >> 16) - ((int32_t)w[j] >> 16)) -
                             (int64_t)(((int32_t)w[j] >> 16) - ((int32_t)w[i] >> 16)) * ((int16_t)w[k] - (int16_t)w[j]);
        left |= turn < 0; right |= turn > 0;
    }
    return left && right;
}

static int raster_has_stops(const uint32_t w[SATURN_VDP1_SHAPE_WORDS])
{
    return w[5] >> 16 == SATURN_VDP1_TEXTURED && !(w[4] >> 16 & 0x80);
}

/* Groups of 16 rows of its texture a shape asks for. */
static unsigned raster_groups(const uint32_t w[SATURN_VDP1_SHAPE_WORDS])
{
    return raster_has_stops(w) ? ((w[7] >> 16) + 15) / 16 : 0;
}

/* High speed shrink skips columns only where the enlarged row is still shorter than the texture's, as vdp1_shapes.comp. */
static void raster_flags(uint32_t w[SATURN_VDP1_SHAPE_WORDS], unsigned scale)
{
    const unsigned kind = w[5] >> 16, across = (unsigned)longer(w[0], w[1]), below = (unsigned)longer(w[3], w[2]);
    if (kind == SATURN_VDP1_LINE) { w[14] = RASTER_LINE; return; }
    w[14] = raster_folded(w) ? RASTER_FOLDED : 0;
    if (kind == SATURN_VDP1_TEXTURED && w[4] >> 28 & 1 && ((across > below ? across : below) + 1) * scale < (w[7] & 0xffff)) w[14] |= RASTER_HIGH_SPEED;
}

/* The lists of the batch, for both pictures.  Returns the copies to make. */
static uint32_t raster_lists(SaturnVulkan *v, uint8_t *bytes, VkDeviceSize from, VkBufferCopy *copies)
{
    Shapes *d = &v->shapes;
    Raster *r = &v->raster;
    uint8_t *lists = bytes + BATCH_BETWEEN_AT;
    uint32_t (*now)[SATURN_VDP1_SHAPE_WORDS] = (void *)lists, (*between)[SATURN_VDP1_SHAPE_WORDS] = (void *)(lists + RASTER_LIST);
    uint32_t *groups = (uint32_t *)(lists + RASTER_STOPS_AT);
    const VkDeviceSize to = LOCAL_BETWEEN(v), size = d->shapes * sizeof *now;
    const unsigned scale = large_scale(v, d->target);
    uint32_t count = 0;
    memcpy(now, bytes, size);
    r->between = 0;
    if (v->smooth) {
        if (d->smooth.buffer != (int)d->target) atomic_store(&d->between[d->target], 1);
        smooth_begin(&d->smooth, d->target);
        memcpy(between, now, size);
        smooth_shapes(&d->smooth, between, d->shapes);
        r->between = d->shapes;
        copies[count++] = (VkBufferCopy){ from + BATCH_BETWEEN_AT + RASTER_LIST, to + RASTER_LIST, size };
    }
    r->groups = 0;
    for (unsigned i = 0; i < d->shapes; i++) {
        const unsigned rows = raster_groups(now[i]);
        now[i][13] = r->groups * 16;
        for (unsigned k = 0; k < rows; k++) groups[r->groups++] = i;
        raster_flags(now[i], scale);
        if (!v->smooth) continue;
        between[i][13] = now[i][13];
        raster_flags(between[i], scale);
        between[i][14] = (between[i][14] & ~(uint32_t)RASTER_HIGH_SPEED) | (now[i][14] & RASTER_HIGH_SPEED);
    }
    copies[count++] = (VkBufferCopy){ from + BATCH_BETWEEN_AT, to, size };
    if (r->groups) copies[count++] = (VkBufferCopy){ from + BATCH_BETWEEN_AT + RASTER_STOPS_AT, to + RASTER_STOPS_AT, r->groups * 4 };
    return count;
}

static int raster_blend(const uint32_t w[SATURN_VDP1_SHAPE_WORDS], int veils)
{
    const unsigned mode = w[4] >> 16 & 3;
    if (w[4] >> 16 & 0x8000) return RASTER_MSB_ON;
    if (veils && w[4] >> 16 & 0x100 && mode != 1) return RASTER_VEIL;   /* a mesh shadow keeps its pattern */
    return mode == 1 ? RASTER_SHADOW : mode == 3 ? RASTER_HALF : RASTER_OPAQUE;
}

/* large_draw(): the erases and the shapes of the batch. */
static void raster_draw(SaturnVulkan *v, Batch *b, int between)
{
    Shapes *d = &v->shapes;
    Raster *r = &v->raster;
    const uint32_t lists = LOCAL_BETWEEN(v), list = lists + (between ? RASTER_LIST : 0);
    const unsigned shapes = between ? r->between : d->shapes;
    if (!between && d->shapes && r->groups) {
        const uint32_t push[4] = { lists / 4, (lists + RASTER_STOPS_AT) / 4, (lists + RASTER_RESULT_AT) / 4, r->groups };
        bind_set(v, b->command, v->large_set);
        dispatch(v, b->command, r->stops, push, (r->groups * 16 + 63) / 64, 1);
    }
    for (unsigned buffer = 0; buffer < 2; buffer++) {
        const unsigned scale = large_scale(v, buffer);
        unsigned begun = 0;
        for (unsigned i = 0; i < d->erases; i++) {
            if (d->erase[i].push[0] / (SPRITE_BYTES / 4) - 1 != buffer) continue;
            if (!begun++) raster_begin(v, b->command, buffer + (between ? 2 : 0), scale);
            raster_erase(v, b->command, d->erase[i].push, scale);
        }
        if (shapes && d->target == buffer) {
            const uint32_t (*w)[SATURN_VDP1_SHAPE_WORDS] = (const void *)(b->bytes + BATCH_BETWEEN_AT + (between ? RASTER_LIST : 0));
            const uint32_t push[4] = { list / 4, (lists + RASTER_RESULT_AT) / 4, scale | v->margin << 8 | v->filter << 16 | (uint32_t)r->veils << 17, 0 };
            if (!begun++) raster_begin(v, b->command, buffer + (between ? 2 : 0), scale);
            vkCmdPushConstants(b->command, v->layout, PUSH_STAGES, 0, sizeof push, push);
            int bound = -1;
            for (unsigned i = 0, next; i < shapes; i = next) {   /* the shapes in a row that are drawn alike */
                const int blend = raster_blend(w[i], r->veils);
                const uint32_t folded = w[i][14] & RASTER_FOLDED;
                for (next = i + 1; next < shapes && raster_blend(w[next], r->veils) == blend && (w[next][14] & RASTER_FOLDED) == folded;) next++;
                if (blend != bound) vkCmdBindPipeline(b->command, VK_PIPELINE_BIND_POINT_GRAPHICS, r->shapes[blend]);
                bound = blend;
                vkCmdDraw(b->command, folded ? RASTER_MESH : RASTER_OUTLINE, next - i, 0, i);
            }
        }
        if (begun) vkCmdEndRenderPass(b->command);
    }
}

/* For saturn_vulkan_enlarged(): the dots of a picture as they come from the GPU, then as words of the VDP1. */
static void raster_download(SaturnVulkan *v, unsigned picture, unsigned scale, VkBuffer buffer, VkDeviceSize at)
{
    const VkBufferImageCopy copy = {
        .bufferOffset = at, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, picture, 1 }, .imageExtent = { 512 * scale, 256 * scale, 1 } };
    raster_layout(v, v->command, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkCmdCopyImageToBuffer(v->command, v->raster.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
    raster_layout(v, v->command, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

static void raster_words(const uint8_t *dots, size_t count, uint8_t *words)
{
    for (size_t i = 0; i < count; i++, dots += 4) {
        const unsigned word = dots[3] >= 64 ? 0x8000u | dots[0] >> 3 | (unsigned)(dots[1] >> 3) << 5 | (unsigned)(dots[2] >> 3) << 10
                                            : dots[0] | (unsigned)dots[1] << 8 | (dots[3] ? 0x8000u : 0);
        words[i * 2] = (uint8_t)(word >> 8);
        words[i * 2 + 1] = (uint8_t)word;
    }
}

#endif
