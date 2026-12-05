#ifndef M0BOY_NEOGEO_ROM_H
#define M0BOY_NEOGEO_ROM_H
#include "neogeo.h"

/* Load the unencrypted Top Hunter MVS cartridge and the requested MVS BIOS.
 * Ownership of all decoded regions transfers to the caller on success. */
int ng_tophuntr_load(NgRoms *out, const char *cart, const char *bios,
                    const char *bios_entry, char *error, size_t error_size);
int ng_tophuntr_verify(const char *cart);
/* Apply a post-BIOS profile to a fresh Top Hunter machine using sp1-u2. */
int ng_boot_profile(NgMachine *machine, const char *path, uint32_t *frame);
void ng_roms_free(NgRoms *rom);
#endif
