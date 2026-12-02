#ifndef M0BOY_DOS_ASSETS_H
#define M0BOY_DOS_ASSETS_H

#include <stdint.h>

// Assets are read from the executable's directory. A null destination queries size.
int32_t dos_asset_read(const char *program, const char *name, uint32_t offset,
                       uint8_t *destination, unsigned size);

#endif
