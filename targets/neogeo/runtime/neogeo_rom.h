#ifndef M0BOY_NEOGEO_ROM_H
#define M0BOY_NEOGEO_ROM_H
#include "neogeo.h"

/* Load any MVS cartridge and the requested MVS BIOS into generic regions:
 * chips are recognised from their MAME suffix (p1/sp2../pN, mN, sN, cN pairs,
 * vN; sm1/sfix/lo and the security chip come from the BIOS zip). Region sizes
 * follow the cartridge, and ownership transfers to the caller on success.
 * bios_key is the MAME BIOS short name (default us-v2); bios_entry names the
 * security chip when no BIOS of that set is in the zip. */
int ng_cart_load(NgRoms *out, const char *cart, const char *bios,
                 const char *bios_key, const char *bios_entry, char *error,
                 size_t error_size);
int ng_cart_verify(const char *cart);
int ng_tophuntr_verify(const char *cart);
/* Apply a post-BIOS profile to a fresh Top Hunter machine using sp1-u2. */
int ng_boot_profile(NgMachine *machine, const char *path, uint32_t *frame);
void ng_roms_free(NgRoms *rom);
#endif
