#ifndef M0_VCAPTURE_H
#define M0_VCAPTURE_H

/* What a GPU compositor needs to draw one frame of a line-based video chip, made cheaply by the CPU:
 *  - for every visible line, a fixed number of register words, laid out by the platform;
 *  - a flat "video memory" (VRAM, palette, sprite table... at offsets the platform chooses) of which only the
 *    blocks changed since the line before are copied, as patches that apply from their line on.
 * The compositor keeps the video memory from one frame to the next, so every captured frame has to reach it, or
 * the capture has to be invalidated (m0_vc_invalidate): the next frame then carries the whole memory.
 * No division, no allocation once the arrays have grown to what the game needs. */
#include <stdint.h>

#define M0_VC_BLOCK_SHIFT 8
#define M0_VC_BLOCK (1u << M0_VC_BLOCK_SHIFT)

typedef struct { uint32_t line, dst, src, size; } M0VcPatch;    /* memory[dst..] = data[src..] from `line` on */

enum { M0_VC_UNFILTERED, M0_VC_SHADOW, M0_VC_OFFSETS };

typedef struct M0VCapture {
    uint32_t lines, reg_words, memory_size;
    uint32_t *regs;             /* lines x reg_words */
    uint8_t *shadow;            /* what the compositor holds, for the regions that are compared */
    M0VcPatch *patch;
    uint32_t patches, patch_capacity;
    uint8_t *data;
    uint32_t used, capacity;
    uint32_t first, end;        /* the captured lines: first <= line < end; end 0: none */
    int filter_first_region; /* opt in after invalidation, until the next reset */
    int full;                   /* the next line carries every region whole */
    int failed;                 /* out of memory: draw this frame some other way */
} M0VCapture;

int m0_vc_init(M0VCapture *c, uint32_t lines, uint32_t reg_words, uint32_t memory_size);
void m0_vc_close(M0VCapture *c);
/* The frame has been handed to the compositor. */
void m0_vc_reset(M0VCapture *c);
/* The compositor's memory is not to be trusted (new device, state loaded, frame dropped). */
void m0_vc_invalidate(M0VCapture *c);
/* The registers of `line` to fill.  Lines come in order; an earlier line than the last one starts over, and drops
 * what was not consumed. */
uint32_t *m0_vc_line(M0VCapture *c, uint32_t line);
/* A region whose writers mark dirty[offset >> M0_VC_BLOCK_SHIFT]; the marks are cleared.  size: whole blocks. */
void m0_vc_dirty(M0VCapture *c, uint32_t line, uint32_t dst, const uint8_t *src, uint32_t size, uint8_t *dirty);
/* A small region without marks, compared with its last copy. */
void m0_vc_compare(M0VCapture *c, uint32_t line, uint32_t dst, const uint8_t *src, uint32_t size);
void m0_vc_line_done(M0VCapture *c);

#endif
