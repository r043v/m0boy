#ifndef M0BOY_M0_POP_H
#define M0BOY_M0_POP_H
/* A Pokitto loader .pop: records {tag, size, data}, then the flash image.  The
 * image starts with its vector table, whose first word (the initial stack
 * pointer, in the LPC11U68 SRAM) cannot be taken for a tag. */
#include <stddef.h>
#include <stdint.h>

static inline uint32_t m0_pop_word(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
/* Offset of the flash image in the file; 0 for a raw .bin and for anything
 * that is not a well formed container. */
static inline size_t m0_pop_offset(const uint8_t *data, size_t len) {
    size_t at = 0;
    while (len - at >= 8) {
        const uint32_t tag = m0_pop_word(data + at), size = m0_pop_word(data + at + 4);
        if (tag > 0x10000000u) return tag <= 0x10010000u ? at : 0;
        if (size > len - at - 8) return 0;
        at += 8 + size;
    }
    return 0;
}
#endif
