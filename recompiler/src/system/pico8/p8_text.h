#ifndef M0_P8_TEXT_H
#define M0_P8_TEXT_H
#include <stdint.h>
#include <stddef.h>

/* Zero on success. The source capacity includes the terminating NUL. */
int p8_read_text(const char *path, uint8_t image[0x4300], char *source, size_t capacity);
#endif
