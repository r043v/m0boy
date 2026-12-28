#ifndef M0_SATURN_IMAGE_H
#define M0_SATURN_IMAGE_H

#include "saturn.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t addr, size;
    uint64_t file_offset;
} SaturnSegment;

typedef struct {
    uint8_t *bytes;          // WRAM image starting at base, with zero-filled gaps.
    size_t size;
    uint32_t base, entry, stack;
    SaturnSegment segments[2];
    unsigned count, sector_size, sector_header;
    const uint8_t *disc;     // the whole disc image, mapped read-only (NULL for a flat binary): the CD block's data
    size_t disc_size;
    char *data_path;         // first track path if opened through a CUE
    SaturnToc toc;
    uint8_t cart_ram_enabled;
    uint8_t *cart_rom;       /* optional A-bus CS0 data cartridge image, owned and freed by close */
    size_t cart_rom_size;
} SaturnImage;

// Flat binaries use explicit load and entry addresses. ISO images use their boot header.
int saturn_image_open(SaturnImage *image, const char *path, uint32_t load,
                      uint32_t entry, char *error, size_t error_size);
void saturn_image_close(SaturnImage *image);
int saturn_image_set_cart_rom(SaturnImage *image, const char *path, char *error, size_t error_size);
int saturn_boot(Saturn *s, const SaturnImage *image);
/* Another disc while the lid is open (saturn_cd_open_lid): `image`, the one `s` reads, is replaced in place.  0: the new
 * one does not open, `image` is left as it was. */
int saturn_change_disc(Saturn *s, SaturnImage *image, const char *path, char *error, size_t error_size);

#ifdef __cplusplus
}
#endif

#endif
