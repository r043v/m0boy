/* The VDP1 thread's drawing device (SaturnVdp1Device, saturn_vdp.h), inside saturn_vulkan.c.
 *
 * Shapes gather in a batch: the shapes, the list of shapes of every block of 64 x 8 pixels, the pages of VDP1 memory that changed.  A
 * batch is one command buffer: copy the pages, erase, draw one frame buffer.  Several batches can wait on the GPU, so
 * nobody waits for a list to be drawn: the composition and the next batches come after it on the same queue.
 * The shader reads its own copy of the VDP1 memory and of the lists, so a batch keeps the bytes it was made with.
 * A page that changes after a shape of the batch read it closes the batch first.
 *
 * With `scale` above 1 every batch is also drawn into an enlarged picture of the same frame buffer, for the eyes only: the
 * machine reads and writes the VDP1's own.  What the bus writes there lands in the enlarged one dot by dot.
 *
 * With `smooth`, a second enlarged picture of each frame buffer shows the frame halfway from the one before (saturn_smooth.h):
 * the lists of the batch, made again with other corners. */

#ifdef SATURN_VULKAN_VDP1_TYPES
#include "saturn_smooth.h"

enum {
    STAMPS = 8,                                     /* DEEPEEL_SAT_VAUDIT: the times read in a batch */
    BATCHES = 4, BATCH_SHAPES = 2048, BATCH_ENTRIES = 1 << 17, BATCH_ERASES = 4,
    BATCH_CHUNKS = 4096, CHUNK = 16,                /* the rows of the quads, by chunks of one shape */
    BATCH_PAGE = 1024, BATCH_PAGES = VDP1_BYTES / BATCH_PAGE,
    BATCH_BLOCKS_AT = BATCH_SHAPES * SATURN_VDP1_SHAPE_WORDS * 4,
    BATCH_ENTRIES_AT = BATCH_BLOCKS_AT + 257 * 4,
    BATCH_CHUNKS_AT = BATCH_ENTRIES_AT + BATCH_ENTRIES * 4,
    BATCH_MEMORY_AT = BATCH_CHUNKS_AT + BATCH_CHUNKS * 4,
    BATCH_PIXELS_AT = BATCH_MEMORY_AT + VDP1_BYTES,
    LOCAL_LISTS = VDP1_BYTES, LOCAL_QUADS = LOCAL_LISTS + BATCH_MEMORY_AT,   /* the device's copy: memory, lists */
    LOCAL_BYTES = LOCAL_QUADS + BATCH_CHUNKS * CHUNK * 16,
    BATCH_BETWEEN_AT = BATCH_PIXELS_AT + SPRITE_BYTES,                       /* the lists of the frame between */
    BATCH_BYTES = (BATCH_BETWEEN_AT + BATCH_MEMORY_AT + 255) & ~255,
};

typedef struct { uint8_t x0, x1, y0, y1; } Blocks;

typedef struct {
    VkCommandPool pool;
    VkCommandBuffer command;
    VkFence fence;
    int in_flight, stamped;
    uint8_t *bytes;
} Batch;

typedef struct {
    int attached;
    VkBuffer buffer, local;
    VkDeviceMemory memory, local_memory;
    Batch batches[BATCHES];
    unsigned current;                               /* the batch being filled */
    unsigned shapes, entries, chunks, target, erases;
    unsigned between_entries, between_chunks;
    Blocks between_blocks[BATCH_SHAPES];
    atomic_int between[2];                          /* the frame between is whole, by frame buffer */
    Smooth smooth;
    struct { uint32_t push[4]; unsigned rows; } erase[BATCH_ERASES];
    Blocks blocks[BATCH_SHAPES];   /* the blocks each shape may touch */
    uint64_t changed[BATCH_PAGES / 64], used[BATCH_PAGES / 64];
    int changes;
    unsigned composed[2];                           /* `drawn` of each frame buffer at the last composition */
    atomic_uint drawn[2];
    unsigned followed, rescaled;
    /* followed: the last frame buffer drawn to; rescaled: 1 + the one to scale again, or 0; rescaled_from: the scale it had */
    unsigned rescaled_from;
    unsigned groups;                                /* rows of textures with end codes, by 16 (saturn_vulkan_raster.h) */
    uint32_t large_cost;                            /* large_cost() of its shapes */
    int failed;
    VkQueryPool stamps;                             /* DEEPEEL_SAT_VAUDIT: GPU time of each part of the batches */
    float stamp_ns;
    uint64_t spent[STAMPS], total_shapes, total_entries, total_batches;
    SaturnVdp1Device device;
} Shapes;

#else

/* After the rows of the enlarged quads. */
#define LOCAL_BETWEEN(v) (LOCAL_BYTES + ((v)->raster.on ? 0 : (v)->scale * (unsigned)(BATCH_CHUNKS * CHUNK * 16)))

static void queue_barrier(VkCommandBuffer command)
{
    const VkMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                         VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT,
    };
    const VkPipelineStageFlags work = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    vkCmdPipelineBarrier(command, work, work | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
}

static void dispatch(SaturnVulkan *v, VkCommandBuffer command, VkPipeline pipeline, const uint32_t push[4], uint32_t x, uint32_t y)
{
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdPushConstants(command, v->layout, PUSH_STAGES, 0, 16, push);
    vkCmdDispatch(command, x, y, 1);
    queue_barrier(command);
}

static void bind_set(SaturnVulkan *v, VkCommandBuffer command, VkDescriptorSet set)
{
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, v->layout, 0, 1, &set, 0, NULL);
}

static int longer(uint32_t a, uint32_t b)
{
    const int x = abs((int16_t)a - (int16_t)b), y = abs(((int32_t)a >> 16) - ((int32_t)b >> 16));
    return x > y ? x : y;
}

#include "saturn_vulkan_raster.h"

/* The dots the bus changed, before the new pixels replace the old ones in the VDP1's own frame buffer; `mode`: LARGE_ALL
 * for all of them. */
enum { LARGE_CHANGED = 0xc0000000u, LARGE_ALL = 0xe0000000u };
static void large_store(SaturnVulkan *v, VkCommandBuffer command, VkBuffer from, VkDeviceSize pixels, unsigned buffer, uint32_t mode)
{
    const VkDeviceSize large = LARGE_SPRITES(v->scale), scratch = LARGE_PIXELS(v);
    const unsigned scale = large_scale(v, buffer);
    const VkBufferCopy copy = { pixels, scratch, SPRITE_BYTES };
    vkCmdCopyBuffer(command, from, v->large, 1, &copy);
    queue_barrier(command);
    if (!v->raster.on) bind_set(v, command, v->large_set);
    for (unsigned picture = buffer; picture < LARGE_PICTURES(v); picture += 2) {
        if (v->raster.on) {
            raster_store(v, command, picture, scale, mode, (uint32_t)(scratch / 4));
            continue;
        }
        const uint32_t push[4] = { (uint32_t)(picture * large / 4), (1u + buffer) * SPRITE_BYTES / 4, mode, (uint32_t)(scratch / 4) };
        dispatch(v, command, v->large_at[scale].vdp1, push, 8 * scale, 1);
    }
}

/* Both pictures of both frame buffers start black, so that large_store() only has to look for changes. */
static int large_clear(SaturnVulkan *v)
{
    if (!wait_commands(v) || !begin_commands(v)) return 0;
    vkCmdFillBuffer(v->command, v->buffer, v->sprite_offset + SPRITE_BYTES, 2 * SPRITE_BYTES, 0);
    if (v->raster.on) raster_clear(v, v->command);
    else vkCmdFillBuffer(v->command, v->large, 0, LARGE_PIXELS(v), 0);
    queue_barrier(v->command);
    return submit_commands(v) && wait_commands(v);
}

/* The erases and the shapes of the batch, again; `between`: its other lists, into the other picture. */
/* 1: the frame buffers are not drawn at their own size, native_derive() gives them. */
static int native_from_gpu(const SaturnVulkan *v) { return v->native_gpu && v->raster.on; }

/* The VDP1's frame buffer `buffer`, read off the enlarged picture drawn at `scale` (vdp1_native.comp). */
static void native_derive(SaturnVulkan *v, VkCommandBuffer command, unsigned buffer, unsigned scale)
{
    const uint32_t push[4] = { (1u + buffer) * SPRITE_BYTES / 4, scale | v->margin << 8 | (uint32_t)v->raster.veils << 16,
                               buffer, LARGE_PICTURES(v) + buffer };
    queue_barrier(command);
    bind_set(v, command, v->set);
    dispatch(v, command, v->native, push, 32, 32);
    queue_barrier(command);
}

/* 1: the frame buffers are not drawn at their own size, native_derive() gives them. */

/* The erase windows in the frame buffer of the machine's size, as eraseRow() (vdp1.comp) does: a fill of the rows' words,
 * which the hardware does itself.  A rotated 8bpp buffer, or a window past a row's end, is left to the shader. */
static void native_erase(SaturnVulkan *v, VkCommandBuffer command)
{
    Shapes *d = &v->shapes;
    int filling = -1;   /* what was recorded last: 1 a fill, 0 the shader; each waits for the other */
    for (unsigned i = 0; i < d->erases; i++) {
        const uint32_t *push = d->erase[i].push;
        const unsigned y0 = push[1] & 0x1ffu, y1 = push[1] >> 9 & 0x1ffu, x0 = push[2] & 0x3ffu, x1 = push[2] >> 10 & 0x3ffu;
        const int fill = !(push[1] & 0x40000u) && x1 <= 512 && !(x1 & 1u) && y1 < 256;   /* whole 16-bit pixels inside the plane */
        queue_barrier(command);   /* erases may overlap */
        if (!fill) {
            if (filling != 0) bind_set(v, command, v->set);
            dispatch(v, command, v->vdp1, push, (d->erase[i].rows + 31u) / 32u, 1);
        } else if (x1 > x0 && y1 >= y0) {
            const uint32_t big = (push[3] & 0xffu) << 8 | (push[3] >> 8 & 0xffu);
            const VkDeviceSize start = v->sprite_offset + (VkDeviceSize)push[0] * 4;
            const VkDeviceSize from = x0 / 2 * 4, size = (x1 + 1) / 2 * 4 - from;
            const int whole = size == 1024 && y1 < 256;   /* whole rows: one fill */
            for (unsigned y = y0; y <= y1; y += whole ? y1 - y0 + 1 : 1)
                vkCmdFillBuffer(command, v->buffer, start + (y & 0xffu) * 1024 + from, whole ? (y1 - y0 + 1) * 1024 : size, big | big << 16);
        }
        filling = fill;
    }
    queue_barrier(command);
}

static void large_draw(SaturnVulkan *v, Batch *b, int between)
{
    if (v->raster.on) { raster_draw(v, b, between); return; }
    Shapes *d = &v->shapes;
    const uint32_t words = LARGE_SPRITES(v->scale) / 4, picture = between ? 2 : 0;
    const uint32_t lists = between ? LOCAL_BETWEEN(v) : LOCAL_LISTS, chunks = between ? d->between_chunks : d->chunks;
    bind_set(v, b->command, v->large_set);
    for (unsigned i = 0; i < d->erases; i++) {
        uint32_t push[4];
        memcpy(push, d->erase[i].push, sizeof push);
        const unsigned buffer = push[0] / (SPRITE_BYTES / 4) - 1, scale = large_scale(v, buffer);
        push[0] = (picture + buffer) * words;
        dispatch(v, b->command, v->large_at[scale].vdp1, push, (d->erase[i].rows * scale + 31u) / 32u, 1);
    }
    if (!d->shapes || (between && !atomic_load(&d->between[d->target]))) return;
    const uint32_t quads = LOCAL_BYTES / 4;
    const uint32_t rows[4] = { lists / 4, (lists + BATCH_CHUNKS_AT) / 4, quads, chunks };
    const uint32_t push[4] = { (picture + d->target) * words, lists / 4, (lists + BATCH_BLOCKS_AT) / 4, quads };
    const unsigned scale = large_scale(v, d->target);
    if (chunks) dispatch(v, b->command, v->large_at[scale].rows, rows, (chunks * CHUNK * scale + 63) / 64, 1);
    dispatch(v, b->command, v->large_at[scale].shapes, push, 8 * scale, 32 * scale);
}

static int batch_wait(SaturnVulkan *v, Batch *b)
{
    if (!b->in_flight) return 1;
    b->in_flight = 0;
    if (vkWaitForFences(v->device, 1, &b->fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) return 0;
    if (b->stamped) {
        Shapes *d = &v->shapes;
        uint64_t at[STAMPS];
        b->stamped = 0;
        if (vkGetQueryPoolResults(v->device, d->stamps, (uint32_t)(b - d->batches) * STAMPS, STAMPS, sizeof at, at, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
            {
            for (unsigned i = 0; i + 1 < STAMPS; i++) d->spent[i] += (uint64_t)((float)(at[i + 1] - at[i]) * d->stamp_ns);
            atomic_fetch_add(&v->load.busy, (uint64_t)((double)(at[STAMPS - 1] - at[0]) * d->stamp_ns));
        }
    }
    return 1;
}

/* Files every shape under its blocks, in order. */
static void batch_blocks(const Blocks *of, unsigned shapes, uint8_t *bytes)
{
    uint32_t *blocks = (uint32_t *)(bytes + BATCH_BLOCKS_AT), *entries = (uint32_t *)(bytes + BATCH_ENTRIES_AT);
    uint32_t next[257] = {0};
    for (unsigned i = 0; i < shapes; i++)
        for (unsigned y = of[i].y0; y <= of[i].y1; y++)
            for (unsigned x = of[i].x0; x <= of[i].x1; x++) next[y * 8 + x + 1]++;
    for (unsigned b = 0; b < 256; b++) next[b + 1] += next[b];
    memcpy(blocks, next, sizeof next);
    for (unsigned i = 0; i < shapes; i++)
        for (unsigned y = of[i].y0; y <= of[i].y1; y++)
            for (unsigned x = of[i].x0; x <= of[i].x1; x++) entries[next[y * 8 + x]++] = i;
}

/* The blocks a shape may touch, in both pictures, and its chunks of rows; 0: it is not on screen. */
static int shape_blocks(const SaturnVulkan *v, const uint32_t w[SATURN_VDP1_SHAPE_WORDS], Blocks *blocks, unsigned *entries, unsigned *chunks)
{
    int y0 = (int32_t)w[13] >> 16, y1 = (int32_t)w[14] >> 16, bottom = (int)(w[10] >> 16);
    if ((w[4] >> 16 & 0x600) == 0x400) {            /* drawn inside the user clip only */
        if (y0 < (int)(w[11] >> 16)) y0 = (int)(w[11] >> 16);
        if (bottom > (int)(w[12] >> 16)) bottom = (int)(w[12] >> 16);
    }
    if (y0 < 0) y0 = 0;
    if (y1 > bottom) y1 = bottom;
    if (y1 > 255) y1 = 255;
    int x0 = (int16_t)w[13], x1 = (int16_t)w[14] + (int)v->margin;
    if (x0 < 0) x0 = 0;
    if (x1 > 511) x1 = 511;
    if (y0 > y1 || x0 > x1) return 0;
    *blocks = (Blocks){ (uint8_t)(x0 / 64), (uint8_t)(x1 / 64), (uint8_t)(y0 / 8), (uint8_t)(y1 / 8) };
    *entries = (unsigned)((blocks->x1 - blocks->x0 + 1) * (blocks->y1 - blocks->y0 + 1));
    *chunks = 0;
    if (w[5] >> 16 != SATURN_VDP1_LINE) {           /* one row per pace of the longer edge */
        const int left = longer(w[0], w[3]), right = longer(w[1], w[2]);
        *chunks = (unsigned)(left > right ? left : right) / CHUNK + 1;
    }
    return 1;
}

/* A driver resets a device that stays too long on one submission: the enlarged picture gets shorter ones, some 50 ms at
 * the very most on an integrated GPU.  The lists of a game stay in one or two. */
enum { LARGE_COST = 120000 };

/* What a shape costs there.  A tile finds the rows that cross it at once in a convex quad (nearRows(), vdp1_draw.glsl):
 * the price is its dots.  In a folded one it looks at all the rows. */
static uint32_t large_cost(const uint32_t w[SATURN_VDP1_SHAPE_WORDS], unsigned entries, unsigned chunks, unsigned scale)
{
    const uint32_t dots = entries * scale * scale;
    if (!chunks) return dots * 3;
    int64_t x[4], y[4];
    for (unsigned i = 0; i < 4; i++) { x[i] = (int16_t)w[i]; y[i] = (int32_t)w[i] >> 16; }
    int left = 0, right = 0;
    for (unsigned i = 0; i < 4; i++) {
        const unsigned j = (i + 1) & 3, k = (i + 2) & 3;
        const int64_t turn = (x[j] - x[i]) * (y[k] - y[j]) - (y[j] - y[i]) * (x[k] - x[j]);
        left |= turn < 0; right |= turn > 0;
    }
    const uint64_t folded = (uint64_t)dots * chunks * scale * scale;
    return left != right || folded < dots * 3u ? dots * 3 : folded > UINT32_MAX / 4 ? UINT32_MAX / 4 : (uint32_t)folded;
}

/* The lists of the frame between.  When they do not fit, this frame has none. */
static void batch_between(SaturnVulkan *v, uint8_t *bytes)
{
    Shapes *d = &v->shapes;
    uint8_t *lists = bytes + BATCH_BETWEEN_AT;
    uint32_t (*shapes)[SATURN_VDP1_SHAPE_WORDS] = (void *)lists, *chunks = (uint32_t *)(lists + BATCH_CHUNKS_AT);
    uint32_t cost = 0;
    if (d->smooth.buffer != (int)d->target) atomic_store(&d->between[d->target], 1);
    smooth_begin(&d->smooth, d->target);
    d->between_entries = d->between_chunks = 0;
    memcpy(shapes, bytes, d->shapes * sizeof *shapes);
    smooth_shapes(&d->smooth, shapes, d->shapes);
    unsigned kept = 0;
    for (unsigned i = 0; i < d->shapes; i++) {
        unsigned entries, count;
        if (!shape_blocks(v, shapes[i], &d->between_blocks[kept], &entries, &count)) continue;
        cost += large_cost(shapes[i], entries, count, large_scale(v, d->target));
        if (d->between_entries + entries > BATCH_ENTRIES || d->between_chunks + count > BATCH_CHUNKS || cost > 2 * LARGE_COST) {
            atomic_store(&d->between[d->target], 0);
            d->between_entries = d->between_chunks = 0;
            return;
        }
        if (kept != i) memcpy(shapes[kept], shapes[i], sizeof *shapes);
        shapes[kept][SATURN_VDP1_SHAPE_WORDS - 1] = d->between_chunks * CHUNK;
        for (unsigned c = 0; c < count; c++) chunks[d->between_chunks++] = kept;
        d->between_entries += entries;
        kept++;
    }
    batch_blocks(d->between_blocks, kept, lists);
}

static void batch_stamp(Shapes *d, Batch *b, uint32_t n)
{
    if (d->stamps) vkCmdWriteTimestamp(b->command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, d->stamps, (uint32_t)(b - d->batches) * STAMPS + n);
}

enum { PIXELS_NONE, PIXELS_STORE, PIXELS_LOAD };

/* Sends the current batch and opens the next one.  `pixels`: also copy the pixel area of the batch to frame buffer
 * `buffer` (store) or the other way round (load). */
static int batch_send(SaturnVulkan *v, int pixels, unsigned buffer)
{
    Shapes *d = &v->shapes;
    if (!d->shapes && !d->erases && !d->changes && !pixels) return 1;
    Batch *b = &d->batches[d->current];
    const VkDeviceSize base = (VkDeviceSize)d->current * BATCH_BYTES;
    const VkCommandBufferBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (vkResetCommandPool(v->device, b->pool, 0) != VK_SUCCESS || vkResetFences(v->device, 1, &b->fence) != VK_SUCCESS ||
        vkBeginCommandBuffer(b->command, &begin) != VK_SUCCESS) return 0;
    queue_barrier(b->command);
    if (d->stamps) vkCmdResetQueryPool(b->command, d->stamps, d->current * STAMPS, STAMPS);
    b->stamped = d->stamps != VK_NULL_HANDLE;
    d->total_batches++; d->total_shapes += d->shapes; d->total_entries += d->entries;
    batch_stamp(d, b, 0);
    VkBufferCopy copies[BATCH_PAGES / 2 + 8];
    uint32_t count = 0;
    if (d->shapes) {
        if (!native_from_gpu(v)) batch_blocks(d->blocks, d->shapes, b->bytes);
        copies[count++] = (VkBufferCopy){ base, LOCAL_LISTS, d->shapes * SATURN_VDP1_SHAPE_WORDS * 4 };
        /* the tiles' lists and rows are for the compute rasteriser only */
        if (!native_from_gpu(v)) copies[count++] = (VkBufferCopy){ base + BATCH_BLOCKS_AT, LOCAL_LISTS + BATCH_BLOCKS_AT, 257 * 4 + d->entries * 4 };
        if (d->chunks && !native_from_gpu(v)) copies[count++] = (VkBufferCopy){ base + BATCH_CHUNKS_AT, LOCAL_LISTS + BATCH_CHUNKS_AT, d->chunks * 4 };
        if (v->raster.on) count += raster_lists(v, b->bytes, base, copies + count);
        else if (v->smooth) batch_between(v, b->bytes);
        if (!v->raster.on && v->smooth && atomic_load(&d->between[d->target])) {
            const VkDeviceSize from = base + BATCH_BETWEEN_AT, to = LOCAL_BETWEEN(v);
            copies[count++] = (VkBufferCopy){ from, to, d->shapes * SATURN_VDP1_SHAPE_WORDS * 4 };
            copies[count++] = (VkBufferCopy){ from + BATCH_BLOCKS_AT, to + BATCH_BLOCKS_AT, 257 * 4 + d->between_entries * 4 };
            if (d->between_chunks) copies[count++] = (VkBufferCopy){ from + BATCH_CHUNKS_AT, to + BATCH_CHUNKS_AT, d->between_chunks * 4 };
        }
    }
    if (d->changes) {
        const uint32_t first = count;
        for (unsigned page = 0; page < BATCH_PAGES; page++) {
            if (!(d->changed[page / 64] >> page % 64 & 1)) continue;
            const unsigned at = page * BATCH_PAGE;
            if (count > first && copies[count - 1].dstOffset + copies[count - 1].size == at) copies[count - 1].size += BATCH_PAGE;
            else copies[count++] = (VkBufferCopy){ base + BATCH_MEMORY_AT + at, at, BATCH_PAGE };
        }
    }
    if (count) vkCmdCopyBuffer(b->command, d->buffer, d->local, count, copies);
    const VkDeviceSize slot = v->sprite_offset + (1u + buffer) * SPRITE_BYTES;
    if (pixels == PIXELS_STORE) {
        if (native_from_gpu(v)) native_derive(v, b->command, buffer, large_scale(v, buffer));   /* what large_store compares with */
        if (is_large(v)) large_store(v, b->command, d->buffer, base + BATCH_PIXELS_AT, buffer, LARGE_CHANGED);
        const VkBufferCopy copy = { base + BATCH_PIXELS_AT, slot, SPRITE_BYTES };
        vkCmdCopyBuffer(b->command, d->buffer, v->buffer, 1, &copy);
    }
    if (count || pixels == PIXELS_STORE) queue_barrier(b->command);
    if (d->rescaled) {
        const unsigned again = d->rescaled - 1;
        d->rescaled = 0;
        if (native_from_gpu(v)) native_derive(v, b->command, again, d->rescaled_from);
        large_store(v, b->command, v->buffer, v->sprite_offset + (1u + again) * SPRITE_BYTES, again, LARGE_ALL);
    }
    batch_stamp(d, b, 1);
    const int drawn_here = !native_from_gpu(v);
    if (d->erases || d->shapes)
        bind_set(v, b->command, v->set);
    if (drawn_here && d->erases) native_erase(v, b->command);
    batch_stamp(d, b, 2);
    if (d->shapes && drawn_here) {
        const uint32_t push[4] = { (1u + d->target) * SPRITE_BYTES / 4, LOCAL_LISTS / 4, (LOCAL_LISTS + BATCH_BLOCKS_AT) / 4, LOCAL_QUADS / 4 };
        const uint32_t rows[4] = { LOCAL_LISTS / 4, (LOCAL_LISTS + BATCH_CHUNKS_AT) / 4, LOCAL_QUADS / 4, d->chunks };
        if (d->chunks) dispatch(v, b->command, v->vdp1_rows, rows, (d->chunks * CHUNK + 63) / 64, 1);
        batch_stamp(d, b, 3);
        dispatch(v, b->command, v->vdp1_shapes, push, 8, 32);
    } else batch_stamp(d, b, 3);
    batch_stamp(d, b, 4);
    if (is_large(v) && (d->erases || d->shapes)) large_draw(v, b, 0);
    batch_stamp(d, b, 5);
    if (v->smooth && (d->erases || d->shapes)) large_draw(v, b, 1);
    batch_stamp(d, b, 6);
    if (pixels == PIXELS_LOAD) {
        if (native_from_gpu(v)) native_derive(v, b->command, buffer, large_scale(v, buffer));
        const VkBufferCopy copy = { slot, base + BATCH_PIXELS_AT, SPRITE_BYTES };
        vkCmdCopyBuffer(b->command, v->buffer, d->buffer, 1, &copy);
        queue_barrier(b->command);
    }
    batch_stamp(d, b, 7);
    const VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &b->command };
    if (vkEndCommandBuffer(b->command) != VK_SUCCESS || !queue_submit(v, &submit, b->fence)) return 0;
    b->in_flight = 1;
    v->audit.draw_vdp1 += d->shapes != 0;
    v->audit.erase += d->erases;
    if (d->shapes) atomic_fetch_add(&d->drawn[d->target], 1);
    for (unsigned i = 0; i < d->erases; i++) atomic_fetch_add(&d->drawn[d->erase[i].push[0] / (SPRITE_BYTES / 4) - 1], 1);
    if (pixels == PIXELS_STORE) atomic_fetch_add(&d->drawn[buffer], 1);
    d->shapes = d->entries = d->chunks = d->erases = d->groups = d->large_cost = 0;
    d->changes = 0;
    memset(d->changed, 0, sizeof d->changed);
    memset(d->used, 0, sizeof d->used);
    d->current = (d->current + 1) % BATCHES;
    return batch_wait(v, &d->batches[d->current]);
}

static void batch_close(SaturnVulkan *v)
{
    if (batch_send(v, PIXELS_NONE, 0) || v->shapes.failed++) return;
    fprintf(stderr, "Saturn VDP1: a Vulkan batch failed\n");
}

static void device_memory(void *user, uint32_t at, const uint8_t *bytes, uint32_t count)
{
    SaturnVulkan *v = user;
    Shapes *d = &v->shapes;
    for (unsigned page = at / BATCH_PAGE; page <= (at + count - 1) / BATCH_PAGE; page++)
        if (d->used[page / 64] >> page % 64 & 1) { batch_close(v); break; }
    for (unsigned page = at / BATCH_PAGE; page <= (at + count - 1) / BATCH_PAGE; page++) d->changed[page / 64] |= UINT64_C(1) << page % 64;
    d->changes = 1;
    upload_bytes(d->batches[d->current].bytes + BATCH_MEMORY_AT + at, bytes, count);
}

static void batch_uses(Shapes *d, uint32_t at, uint32_t count)
{
    if (count > VDP1_BYTES) count = VDP1_BYTES;
    for (unsigned page = at / BATCH_PAGE; count && page <= (at + count - 1) / BATCH_PAGE; page++)
        d->used[page % BATCH_PAGES / 64] |= UINT64_C(1) << page % 64;
}

/* The first erase or shape of a frame: its picture may change scale, what it held coming from the VDP1's own. */
static void large_follow(SaturnVulkan *v, unsigned buffer)
{
    Shapes *d = &v->shapes;
    if (d->followed == buffer) return;
    d->followed = buffer;
    const unsigned goal = atomic_load(&v->load.goal);
    if (!is_large(v) || goal == large_scale(v, buffer)) return;
    batch_close(v);
    d->rescaled_from = large_scale(v, buffer);
    atomic_store(&v->load.of[buffer], goal);
    d->rescaled = 1u + buffer;
}

static void device_shape(void *user, unsigned buffer, const uint32_t w[SATURN_VDP1_SHAPE_WORDS])
{
    SaturnVulkan *v = user;
    Shapes *d = &v->shapes;
    const unsigned pmod = w[4] >> 16;
    Blocks blocks;
    unsigned entries, chunks;
    if (!shape_blocks(v, w, &blocks, &entries, &chunks)) return;
    large_follow(v, buffer);
    const unsigned groups = v->raster.on ? raster_groups(w) : 0;
    const uint32_t cost = is_large(v) && !v->raster.on ? large_cost(w, entries, chunks, large_scale(v, buffer)) : 0;
    if (d->shapes && (d->target != buffer || d->shapes == BATCH_SHAPES || d->entries + entries > BATCH_ENTRIES ||
                      d->chunks + chunks > BATCH_CHUNKS || d->groups + groups > RASTER_STOPS ||
                      d->large_cost + cost > (uint32_t)LARGE_COST >> v->smooth)) batch_close(v);
    d->large_cost += cost;
    d->groups += groups;
    d->target = buffer;
    d->blocks[d->shapes] = blocks;
    uint8_t *bytes = d->batches[d->current].bytes;
    uint32_t *to = (uint32_t *)bytes + d->shapes * SATURN_VDP1_SHAPE_WORDS;
    memcpy(to, w, (SATURN_VDP1_SHAPE_WORDS - 1) * 4);
    to[SATURN_VDP1_SHAPE_WORDS - 1] = d->chunks * CHUNK;
    for (unsigned i = 0; i < chunks; i++) ((uint32_t *)(bytes + BATCH_CHUNKS_AT))[d->chunks++] = d->shapes;
    d->shapes++; d->entries += entries;
    if (w[5] >> 16 == SATURN_VDP1_TEXTURED) {
        const unsigned mode = pmod >> 3 & 7, texels = (w[7] & 0xffff) * (w[7] >> 16);
        batch_uses(d, w[6] & 0x7ffffu, mode <= 1 ? texels / 2 : mode <= 4 ? texels : texels * 2);
        if (mode == 1) batch_uses(d, (w[5] & 0xffff) << 3 & 0x7ffffu, 32);
    }
}

static void device_erase(void *user, unsigned buffer, unsigned y0, unsigned y1, unsigned x0, unsigned x1, unsigned rot8, unsigned fill)
{
    SaturnVulkan *v = user;
    Shapes *d = &v->shapes;
    large_follow(v, buffer);
    if (d->shapes || d->erases == BATCH_ERASES) batch_close(v);
    if (d->smooth.buffer == (int)buffer) d->smooth.buffer = -1;   /* what comes now is another frame */
    const unsigned i = d->erases++;
    d->erase[i].rows = y1 - y0 + 1;
    d->erase[i].push[0] = (1u + buffer) * SPRITE_BYTES / 4;
    d->erase[i].push[1] = y0 | y1 << 9 | (rot8 & 7u) << 18;
    d->erase[i].push[2] = 0x80000000u | x0 | x1 << 10;
    d->erase[i].push[3] = fill & 0xffffu;
}

static void device_flush(void *user) { batch_close(user); }

static void device_read(void *user, unsigned buffer, uint8_t *framebuffer)
{
    SaturnVulkan *v = user;
    Batch *b = &v->shapes.batches[v->shapes.current];
    if (batch_send(v, PIXELS_LOAD, buffer) && batch_wait(v, b)) upload_bytes(framebuffer, b->bytes + BATCH_PIXELS_AT, SPRITE_BYTES);
    else fprintf(stderr, "Saturn VDP1: Vulkan framebuffer readback failed\n");
    v->audit.access_read++;
}

static void device_write(void *user, unsigned buffer, const uint8_t *framebuffer)
{
    SaturnVulkan *v = user;
    batch_close(v);
    upload_bytes(v->shapes.batches[v->shapes.current].bytes + BATCH_PIXELS_AT, framebuffer, SPRITE_BYTES);
    if (!batch_send(v, PIXELS_STORE, buffer)) fprintf(stderr, "Saturn VDP1: Vulkan framebuffer upload failed\n");
    v->audit.access_write++;
}

static int open_batches(SaturnVulkan *v, uint32_t family)
{
    Shapes *d = &v->shapes;
    for (unsigned i = 0; i < BATCHES; i++) {
        Batch *b = &d->batches[i];
        const VkCommandPoolCreateInfo pool = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        };
        if (vkCreateCommandPool(v->device, &pool, NULL, &b->pool) != VK_SUCCESS) return 0;
        const VkCommandBufferAllocateInfo command = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = b->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
        };
        const VkFenceCreateInfo fence = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        if (vkAllocateCommandBuffers(v->device, &command, &b->command) != VK_SUCCESS ||
            vkCreateFence(v->device, &fence, NULL, &b->fence) != VK_SUCCESS) return 0;
    }
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(v->physical, &properties);
    d->stamp_ns = properties.limits.timestampPeriod;
    const VkQueryPoolCreateInfo stamps = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = BATCHES * STAMPS };
    if ((v->load.on || getenv("DEEPEEL_SAT_VAUDIT")) && properties.limits.timestampComputeAndGraphics) vkCreateQueryPool(v->device, &stamps, NULL, &d->stamps);
    if ((v->load.on || getenv("DEEPEEL_SAT_VAUDIT")) && properties.limits.timestampComputeAndGraphics) vkCreateQueryPool(v->device, &stamps, NULL, &v->load.stamps);
    return 1;
}

static int open_batch_memory(SaturnVulkan *v)
{
    Shapes *d = &v->shapes;
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    const VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    void *mapped;
    if ((!allocate_buffer(v, BATCHES * BATCH_BYTES, usage, coherent | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, &d->buffer, &d->memory) &&
         !allocate_buffer(v, BATCHES * BATCH_BYTES, usage, coherent, &d->buffer, &d->memory)) ||
        !allocate_buffer(v, (is_large(v) ? LOCAL_BETWEEN(v) : LOCAL_BYTES) + (v->smooth || v->raster.on ? BATCH_MEMORY_AT : 0), usage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &d->local, &d->local_memory) ||
        vkMapMemory(v->device, d->memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) return 0;
    for (unsigned i = 0; i < BATCHES; i++) d->batches[i].bytes = (uint8_t *)mapped + i * BATCH_BYTES;
    return 1;
}

static void close_batches(SaturnVulkan *v)
{
    Shapes *d = &v->shapes;
    if (d->stamps && getenv("DEEPEEL_SAT_VAUDIT"))
        fprintf(stderr, "audit vulkan vdp1: batches=%llu shapes=%llu entries=%llu gpu copy=%.1fms erase=%.1fms rows=%.1fms draw=%.1fms enlarged=%.1fms between=%.1fms readback=%.1fms; layers=%.1fms last=%.1fms copy=%.1fms\n",
                (unsigned long long)d->total_batches, (unsigned long long)d->total_shapes, (unsigned long long)d->total_entries,
                (double)d->spent[0] / 1e6, (double)d->spent[1] / 1e6, (double)d->spent[2] / 1e6, (double)d->spent[3] / 1e6,
                (double)d->spent[4] / 1e6, (double)d->spent[5] / 1e6, (double)d->spent[6] / 1e6, (double)v->load.composed[0] / 1e6, (double)v->load.composed[1] / 1e6, (double)v->load.composed[2] / 1e6);
    vkDestroyQueryPool(v->device, d->stamps, NULL);
    for (unsigned i = 0; i < BATCHES; i++) {
        vkDestroyFence(v->device, d->batches[i].fence, NULL);
        vkDestroyCommandPool(v->device, d->batches[i].pool, NULL);
    }
    if (d->batches[0].bytes) vkUnmapMemory(v->device, d->memory);
    vkDestroyBuffer(v->device, d->buffer, NULL);
    vkFreeMemory(v->device, d->memory, NULL);
    vkDestroyBuffer(v->device, d->local, NULL);
    vkFreeMemory(v->device, d->local_memory, NULL);
}

int saturn_vulkan_attach_vdp1(SaturnVulkan *v, Saturn *s)
{
    if (is_large(v) && !large_clear(v)) return 0;
    smooth_open(&v->shapes.smooth);
    v->shapes.device = (SaturnVdp1Device){ v, device_memory, device_shape, device_erase, device_flush, device_read, device_write, (int)v->margin };
    return v->shapes.attached = saturn_vdp1_device(s, &v->shapes.device);
}

void saturn_vulkan_detach_vdp1(SaturnVulkan *v, Saturn *s)
{
    if (v->shapes.attached) saturn_vdp1_thread(s, 0);   /* reads both frame buffers back */
    v->shapes.attached = 0;
}

#endif
