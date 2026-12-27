#include "m0_vcapture.h"

#include <stdlib.h>
#include <string.h>

int m0_vc_init(M0VCapture *c, uint32_t lines, uint32_t reg_words, uint32_t memory_size)
{
    memset(c, 0, sizeof *c);
    c->lines = lines;
    c->reg_words = reg_words;
    c->memory_size = memory_size;
    c->regs = calloc((size_t)lines * reg_words, sizeof *c->regs);
    c->shadow = calloc(memory_size, 1);
    c->full = 1;
    if (c->regs && c->shadow) return 1;
    m0_vc_close(c);
    return 0;
}

void m0_vc_close(M0VCapture *c)
{
    free(c->regs);
    free(c->shadow);
    free(c->patch);
    free(c->data);
    memset(c, 0, sizeof *c);
}

void m0_vc_reset(M0VCapture *c)
{
    c->patches = c->used = 0;
    c->filter_first_region = 0;
    c->first = c->end = 0;
    c->failed = 0;
}

void m0_vc_invalidate(M0VCapture *c)
{
    m0_vc_reset(c);
    c->full = 1;
}

uint32_t *m0_vc_line(M0VCapture *c, uint32_t line)
{
    if (c->end && line < c->end) m0_vc_invalidate(c);   /* the frame before was never consumed */
    if (line >= c->lines) line = c->lines - 1;
    if (!c->end) c->first = line;
    c->end = line + 1;
    return c->regs + (size_t)line * c->reg_words;
}

static void add_patch(M0VCapture *c, uint32_t line, uint32_t dst, const uint8_t *src, uint32_t size)
{
    if (c->used + size > c->capacity) {
        uint32_t capacity = c->capacity ? c->capacity : 64u * 1024u;
        while (capacity < c->used + size) capacity *= 2;
        uint8_t *data = realloc(c->data, capacity);
        if (!data) { c->failed = 1; c->full = 1; return; }
        c->data = data;
        c->capacity = capacity;
    }
    M0VcPatch *last = c->patches ? &c->patch[c->patches - 1] : NULL;
    if (last && last->line == line && last->dst + last->size == dst && last->src + last->size == c->used) {
        last->size += size;     /* blocks side by side make one copy */
    } else {
        if (c->patches == c->patch_capacity) {
            const uint32_t capacity = c->patch_capacity ? 2 * c->patch_capacity : 256u;
            M0VcPatch *patch = realloc(c->patch, capacity * sizeof *patch);
            if (!patch) { c->failed = 1; c->full = 1; return; }
            c->patch = patch;
            c->patch_capacity = capacity;
        }
        c->patch[c->patches++] = (M0VcPatch){ line, dst, c->used, size };
    }
    memcpy(c->data + c->used, src, size);
    c->used += size;
}

void m0_vc_dirty(M0VCapture *c, uint32_t line, uint32_t dst, const uint8_t *src, uint32_t size, uint8_t *dirty)
{
    const uint32_t blocks = size >> M0_VC_BLOCK_SHIFT;
    if (c->full) {
        memset(dirty, 0, blocks);
        if (!dst && c->filter_first_region == M0_VC_OFFSETS) {
            /* Reuse the first region's shadow for byte offsets, never pointers
             * into data: appending a patch may move the entire buffer. */
            for (uint32_t j = 0; j < blocks; ++j) {
                uint32_t pos = c->used + j * M0_VC_BLOCK;
                memcpy(c->shadow + j * sizeof pos, &pos, sizeof pos);
            }
        } else if (!dst && c->filter_first_region == M0_VC_SHADOW) {
            memcpy(c->shadow, src, size);
        }
        add_patch(c, line, dst, src, size);
        return;
    }
    for (uint32_t i = 0; i < blocks; i += 8) {
        /* most lines write nothing: skip 32 clean marks at once */
        while (blocks - i >= 32) {
            uint64_t clean[4];
            memcpy(clean, dirty + i, sizeof clean);
            if (clean[0] | clean[1] | clean[2] | clean[3]) break;
            i += 32;
        }
        if (i >= blocks) break;
        uint64_t marks = 0;
        const uint32_t n = blocks - i < 8 ? blocks - i : 8;
        if (n == 8) memcpy(&marks, dirty + i, 8);
        else memcpy(&marks, dirty + i, n);
        if (!marks) continue;
        for (uint32_t j = i; j < i + n; ++j)
            if (dirty[j]) {
                dirty[j] = 0;
                if (c->filter_first_region && !dst) {
                    unsigned offset = j * M0_VC_BLOCK;
                    if (c->filter_first_region == M0_VC_OFFSETS) {
                        uint32_t pos;
                        uint8_t *slot = c->shadow + j * sizeof pos;
                        memcpy(&pos, slot, sizeof pos);
                        if (!memcmp(c->data + pos, src + offset, M0_VC_BLOCK)) continue;
                        pos = c->used;
                        add_patch(c, line, offset, src + offset, M0_VC_BLOCK);
                        if (!c->failed) memcpy(slot, &pos, sizeof pos);
                    } else {
                        m0_vc_compare(c, line, offset, src + offset, M0_VC_BLOCK);
                    }
                    continue;
                }
                add_patch(c, line, dst + (j << M0_VC_BLOCK_SHIFT), src + (j << M0_VC_BLOCK_SHIFT), M0_VC_BLOCK);
            }
    }
}

void m0_vc_compare(M0VCapture *c, uint32_t line, uint32_t dst, const uint8_t *src, uint32_t size)
{
    if (!c->full && !memcmp(c->shadow + dst, src, size)) return;
    memcpy(c->shadow + dst, src, size);
    add_patch(c, line, dst, src, size);
}

void m0_vc_line_done(M0VCapture *c)
{
    if (!c->failed) c->full = 0;
}
