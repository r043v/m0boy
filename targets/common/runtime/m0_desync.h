/* A built game as a producer of `deepeel desync ingest` (stream "DRP1"): with
 * DEEPEEL_REF_PIPE set (a pipe or a plain file), one record per frame of the
 * blocks the platform names, under the explorer's domain names. */
#ifndef M0_DESYNC_H
#define M0_DESYNC_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { const char *name; const void *data; uint32_t size; } m0_block;

static inline void m0_desync_u32(FILE *f, uint32_t v) {
    const uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    fwrite(b, 4, 1, f);
}

static inline void m0_desync_frame(uint32_t frame, const m0_block *blocks, unsigned count) {
    static FILE *out;
    static int state = -1;
    if (state < 0) {
        const char *path = getenv("DEEPEEL_REF_PIPE");
        out = path && *path ? fopen(path, "wb") : NULL;
        state = out != NULL;
        if (out) fwrite("DRP1", 4, 1, out);
    }
    if (!state) return;
    uint32_t size = 2;
    for (unsigned i = 0; i < count; i++) size += 5 + (uint32_t)strlen(blocks[i].name) + blocks[i].size;
    m0_desync_u32(out, frame);
    m0_desync_u32(out, size);
    fputc((int)count, out);
    fputc(0, out);
    for (unsigned i = 0; i < count; i++) {
        fputc((int)strlen(blocks[i].name), out);
        fputs(blocks[i].name, out);
        m0_desync_u32(out, blocks[i].size);
        fwrite(blocks[i].data, blocks[i].size, 1, out);
    }
    if (fflush(out)) state = 0; /* the reader left */
}

/* Whether a capture was asked for: a host may skip what only the capture needs. */
static inline int m0_desync_on(void) {
    const char *path = getenv("DEEPEEL_REF_PIPE");
    return path && *path;
}

/* Register files as blocks, little endian, in the layouts deepeel captures
 * ("m68k_regs" and "z80_regs" of its Neo Geo machine), so that a native run
 * compares with its own --interp run or with a deepeel capture. */
static inline uint8_t *m0_desync_le(uint8_t *p, uint64_t v, unsigned n) {
    while (n--) { *p++ = (uint8_t)v; v >>= 8; }
    return p;
}
enum { M0_DESYNC_M68K = 78, M0_DESYNC_Z80 = 37 };
/* `c` has d[8], a[8], pc, usp, sr, stopped and fault; `opcode` is 0 where the build does not keep the last one. */
#define M0_DESYNC_M68K_REGS(out, c, opcode) do { \
        uint8_t *p_ = (out); \
        for (unsigned i_ = 0; i_ < 8; i_++) p_ = m0_desync_le(p_, (c)->d[i_], 4); \
        for (unsigned i_ = 0; i_ < 8; i_++) p_ = m0_desync_le(p_, (c)->a[i_], 4); \
        p_ = m0_desync_le(p_, (c)->pc, 4); p_ = m0_desync_le(p_, (c)->usp, 4); \
        p_ = m0_desync_le(p_, (c)->sr, 2); p_ = m0_desync_le(p_, (opcode), 2); \
        *p_++ = (uint8_t)(c)->stopped; *p_ = (uint8_t)(c)->fault; \
    } while (0)
#define M0_DESYNC_Z80_REGS(out, z) do { \
        uint8_t *p_ = (out); \
        *p_++ = (z)->a; *p_++ = (z)->f; \
        p_ = m0_desync_le(p_, (z)->bc, 2); p_ = m0_desync_le(p_, (z)->de, 2); p_ = m0_desync_le(p_, (z)->hl, 2); \
        p_ = m0_desync_le(p_, (z)->af2, 2); p_ = m0_desync_le(p_, (z)->bc2, 2); p_ = m0_desync_le(p_, (z)->de2, 2); \
        p_ = m0_desync_le(p_, (z)->hl2, 2); p_ = m0_desync_le(p_, (z)->ix, 2); p_ = m0_desync_le(p_, (z)->iy, 2); \
        p_ = m0_desync_le(p_, (z)->sp, 2); p_ = m0_desync_le(p_, (z)->pc, 2); \
        *p_++ = (z)->i; *p_++ = (uint8_t)(((z)->r & 127) | (z)->r7); *p_++ = (z)->im; *p_++ = (z)->iff1; *p_++ = (z)->iff2; \
        *p_++ = (z)->halted; *p_++ = (z)->ei_delay; *p_++ = (z)->irq; *p_++ = (z)->nmi; *p_++ = (z)->irq_vector; *p_ = (z)->fault; \
    } while (0)

#endif
