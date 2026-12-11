// The BIOS is shunted, not executed: the state it leaves at the disc IP entry.
#ifndef SATURN_BIOS_HLE_H
#define SATURN_BIOS_HLE_H

#include "saturn.h"
#include "saturn_image.h"

typedef enum {
    SATURN_BIOS_DEFAULT,
    SATURN_BIOS_JP_100,
    SATURN_BIOS_US_100A,
} SaturnBiosProfile;

// Seeds the BIOS work area of the post-BIOS state through write32.
void saturn_hle_seed(void *context, void (*write32)(void *context, uint32_t address, uint32_t value));
// The state a given BIOS revision leaves; 0 when the image is not a disc.
int saturn_hle_seed_profile(Saturn *runtime, const SaturnImage *image, SaturnBiosProfile profile);

#endif
