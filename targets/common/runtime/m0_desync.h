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

#endif
