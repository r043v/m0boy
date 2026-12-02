#ifndef M0BOY_DOS_LE_H
#define M0BOY_DOS_LE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t entry, stack, first_object, object_end;
    uint32_t fixups;
} DosLeEntry;

typedef enum {
    DOS_LE_OK,
    DOS_LE_INVALID,
    DOS_LE_UNSUPPORTED,
    DOS_LE_NO_MEMORY
} DosLeResult;

// Flat DOS/4GW LE image. File-backed bytes retain their original file offsets
// in source, if supplied. Zero-fill has UINT32_MAX provenance.
DosLeResult dos_le_load(const uint8_t *file, size_t size, uint8_t *ram,
                        uint32_t *source, size_t capacity, DosLeEntry *entry);

#endif
