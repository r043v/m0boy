#ifndef M0BOY_NEOGEO_ROM_H
#define M0BOY_NEOGEO_ROM_H
#include "neogeo.h"

/* Load the unencrypted Top Hunter MVS cartridge and the requested MVS BIOS.
 * Ownership of all decoded regions transfers to the caller on success. */
int ng_tophuntr_load(NgRoms *out, const char *cart, const char *bios,
                    const char *bios_entry, char *error, size_t error_size);
int ng_tophuntr_verify(const char *cart);
void ng_roms_free(NgRoms *rom);
#endif
