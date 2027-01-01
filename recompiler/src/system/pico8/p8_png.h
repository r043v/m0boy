#ifndef P8_PNG_H
#define P8_PNG_H
#include <stddef.h>

enum { P8_PNG_BYTES = 0x8020, P8_PNG_LIMIT = 1024 * 1024 };

/* Decode a non-interlaced RGBA8 cartridge. Returns 1 on success. */
int p8_png_decode(const unsigned char *png, size_t size, unsigned char out[P8_PNG_BYTES]);
#endif
