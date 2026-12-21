#include "saturn_hle_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Declarative revision registry.  These records are observations of the
 * hand-off surface (markers, helper entry slots, a few latch values), not
 * BIOS code or tables copied from an image.
 */
static const SaturnHleProfileDesc k_profiles[] = {
    {
        .id = SATURN_BIOS_US_100A, .name = "us-1.00a", .area = 'U', .area_mask = 0x1,
        .version_marker = { 0x4254525fu, 0x312e3030u, 0x30553934u, 0x31313135u },
        .hash = { 0x5bd0b4b9u, 0xb8e87d3du, 0x1d82b750u },
        .helper_slots = { 0x30dcu, 0x3174u, 0x1c90u, 0x31f4u, 0x2f48u, 0x3126u, 0x2650u,
                          0x186cu, 0x1874u, 0x18a8u, 0x18feu, 0x1904u },
        .scu_latch08 = 0x8fcu,
        .vector_masks = { 0x00010002u, 0x00040008u, 0x00100020u, 0x00400080u,
                          0x01000200u, 0x04000800u, 0x10002000u, 0x40008000u, 0x00000000u },
        .region_default = 0x04u, .mpeg_present = 0, .boot_skips_trivial = 1,
        .boot_dark_frames = 104, .boot_intro_frames = 456, .boot_security_frames = 128,
        .evidence = "local observations and tests/test_saturn_hle.c",
    },
    {
        .id = SATURN_BIOS_JP_100, .name = "jp-1.00", .area = 'J', .area_mask = 0x2,
        .version_marker = { 0x4254525fu, 0x312e3030u, 0x44313934u, 0x30393231u },
        .hash = { 0x17f2a801u, 0x1d1b6dadu, 0x9db5c655u },
        .helper_slots = { 0x2806u, 0x2898u, 0x1c40u, 0x2924u, 0x26a8u, 0x284au, 0x1da0u,
                          0x186cu, 0x1874u, 0x18a8u, 0x18feu, 0x1904u },
        .scu_latch08 = 0xa58u,
        .vector_masks = { 0x00000000u, 0x00010002u, 0x00040008u, 0x00100020u,
                          0x00400080u, 0x01000200u, 0x04000800u, 0x10002000u, 0x40008000u },
        .region_default = 0x01u, .mpeg_present = 0, .boot_skips_trivial = 1,
        .boot_dark_frames = 104, .boot_intro_frames = 456, .boot_security_frames = 128,
        .evidence = "local observations and tests/test_saturn_hle.c",
    },
    {
        .id = SATURN_BIOS_JP_101, .name = "jp-1.01", .area = 'J', .area_mask = 0x2,
        .version_marker = { 0x4254525fu, 0x312e3031u, 0x44313934u, 0x30393231u },
        .hash = { 0x17f2a801u, 0x1d1b6dadu, 0x9db5c655u },
        .helper_slots = { 0x2806u, 0x2898u, 0x1c40u, 0x2924u, 0x26a8u, 0x284au, 0x1da0u,
                          0x186cu, 0x1874u, 0x18a8u, 0x18feu, 0x1904u },
        .scu_latch08 = 0xa58u,
        .vector_masks = { 0x00000000u, 0x00010002u, 0x00040008u, 0x00100020u,
                          0x00400080u, 0x01000200u, 0x04000800u, 0x10002000u, 0x40008000u },
        .region_default = 0x01u, .mpeg_present = 0, .boot_skips_trivial = 1,
        .boot_dark_frames = 104, .boot_intro_frames = 456, .boot_security_frames = 128,
        .evidence = "family profile jp-1.00; revision marker variants to validate",
    },
    {
        .id = SATURN_BIOS_US_100, .name = "us-1.00", .area = 'U', .area_mask = 0x1,
        .version_marker = { 0x4254525fu, 0x312e3030u, 0x30553934u, 0x31313135u },
        .hash = { 0x5bd0b4b9u, 0xb8e87d3du, 0x1d82b750u },
        .helper_slots = { 0x30dcu, 0x3174u, 0x1c90u, 0x31f4u, 0x2f48u, 0x3126u, 0x2650u,
                          0x186cu, 0x1874u, 0x18a8u, 0x18feu, 0x1904u },
        .scu_latch08 = 0x8fcu,
        .vector_masks = { 0x00010002u, 0x00040008u, 0x00100020u, 0x00400080u,
                          0x01000200u, 0x04000800u, 0x10002000u, 0x40008000u, 0x00000000u },
        .region_default = 0x04u, .mpeg_present = 0, .boot_skips_trivial = 1,
        .boot_dark_frames = 104, .boot_intro_frames = 456, .boot_security_frames = 128,
        .evidence = "family profile us-1.00a; revision marker variants to validate",
    },
    {
        .id = SATURN_BIOS_US_101, .name = "us-1.01", .area = 'U', .area_mask = 0x1,
        .version_marker = { 0x4254525fu, 0x312e3031u, 0x30553934u, 0x31313135u },
        .hash = { 0x5bd0b4b9u, 0xb8e87d3du, 0x1d82b750u },
        .helper_slots = { 0x30dcu, 0x3174u, 0x1c90u, 0x31f4u, 0x2f48u, 0x3126u, 0x2650u,
                          0x186cu, 0x1874u, 0x18a8u, 0x18feu, 0x1904u },
        .scu_latch08 = 0x8fcu,
        .vector_masks = { 0x00010002u, 0x00040008u, 0x00100020u, 0x00400080u,
                          0x01000200u, 0x04000800u, 0x10002000u, 0x40008000u, 0x00000000u },
        .region_default = 0x04u, .mpeg_present = 0, .boot_skips_trivial = 1,
        .boot_dark_frames = 104, .boot_intro_frames = 456, .boot_security_frames = 128,
        .evidence = "family profile us-1.00a; revision marker variants to validate",
    },
    {
        .id = SATURN_BIOS_EU_100, .name = "eu-1.00", .area = 'E', .area_mask = 0x4,
        .version_marker = { 0x4254525fu, 0x312e3030u, 0x30553934u, 0x31313135u },
        .hash = { 0x5bd0b4b9u, 0xb8e87d3du, 0x1d82b750u },
        .helper_slots = { 0x30dcu, 0x3174u, 0x1c90u, 0x31f4u, 0x2f48u, 0x3126u, 0x2650u,
                          0x186cu, 0x1874u, 0x18a8u, 0x18feu, 0x1904u },
        .scu_latch08 = 0x8fcu,
        .vector_masks = { 0x00010002u, 0x00040008u, 0x00100020u, 0x00400080u,
                          0x01000200u, 0x04000800u, 0x10002000u, 0x40008000u, 0x00000000u },
        .region_default = 0x0cu, .mpeg_present = 0, .boot_skips_trivial = 1,
        .boot_dark_frames = 104, .boot_intro_frames = 456, .boot_security_frames = 128,
        .evidence = "PAL/Europe family descriptor; fields to validate against captures",
    },
    {
        .id = SATURN_BIOS_EU_101, .name = "eu-1.01", .area = 'E', .area_mask = 0x4,
        .version_marker = { 0x4254525fu, 0x312e3031u, 0x30553934u, 0x31313135u },
        .hash = { 0x5bd0b4b9u, 0xb8e87d3du, 0x1d82b750u },
        .helper_slots = { 0x30dcu, 0x3174u, 0x1c90u, 0x31f4u, 0x2f48u, 0x3126u, 0x2650u,
                          0x186cu, 0x1874u, 0x18a8u, 0x18feu, 0x1904u },
        .scu_latch08 = 0x8fcu,
        .vector_masks = { 0x00010002u, 0x00040008u, 0x00100020u, 0x00400080u,
                          0x01000200u, 0x04000800u, 0x10002000u, 0x40008000u, 0x00000000u },
        .region_default = 0x0cu, .mpeg_present = 0, .boot_skips_trivial = 1,
        .boot_dark_frames = 104, .boot_intro_frames = 456, .boot_security_frames = 128,
        .evidence = "family profile eu-1.00; revision marker variants to validate",
    },
};

unsigned saturn_hle_profile_count(void)
{
    return (unsigned)(sizeof k_profiles / sizeof k_profiles[0]);
}

const SaturnHleProfileDesc *saturn_hle_profile_at(unsigned index)
{
    return index < saturn_hle_profile_count() ? &k_profiles[index] : NULL;
}

SaturnBiosProfile saturn_hle_profile_desc_id(const SaturnHleProfileDesc *desc)
{
    return desc ? desc->id : SATURN_BIOS_DEFAULT;
}

const char *saturn_hle_profile_desc_name(const SaturnHleProfileDesc *desc)
{
    return desc ? desc->name : NULL;
}

const SaturnHleProfileDesc *saturn_hle_profile_descriptor(SaturnBiosProfile profile)
{
    for (unsigned i = 0; i < saturn_hle_profile_count(); i++)
        if (k_profiles[i].id == profile) return &k_profiles[i];
    return NULL;
}

const SaturnHleProfileDesc *saturn_hle_profile_for(SaturnBiosProfile profile)
{
    const SaturnHleProfileDesc *p = saturn_hle_profile_descriptor(profile);
    return p ? p : &k_profiles[0];
}

const char *saturn_hle_profile_name(SaturnBiosProfile profile)
{
    const SaturnHleProfileDesc *p = saturn_hle_profile_descriptor(profile);
    return p ? p->name : "unknown";
}

static int name_equal(const char *a, const char *b)
{
    return a && b && strcmp(a, b) == 0;
}

SaturnBiosProfile saturn_hle_profile_parse(const char *name)
{
    if (!name || !*name) return SATURN_BIOS_DEFAULT;
    for (unsigned i = 0; i < saturn_hle_profile_count(); i++)
        if (name_equal(name, k_profiles[i].name)) return k_profiles[i].id;
    if (!strcmp(name, "auto") || !strcmp(name, "default")) return SATURN_BIOS_DEFAULT;
    return SATURN_BIOS_DEFAULT;
}

int saturn_hle_profile_exists(const char *name)
{
    if (!name) return 0;
    for (unsigned i = 0; i < saturn_hle_profile_count(); i++)
        if (name_equal(name, k_profiles[i].name)) return 1;
    return 0;
}

static char disc_area(const SaturnImage *image)
{
    if (!image || !image->disc || !image->sector_size || image->disc_size < (size_t)image->sector_header + 0x50)
        return 'U';
    const uint8_t *disk_id = image->disc + image->sector_header;
    static const char zones[] = "JTUBKAEL";
    /* Multi-region discs prefer the first U/J/K/E symbol as the BIOS does. */
    static const char priority[] = "UJKEBTAL";
    for (const char *w = priority; *w; w++)
        for (const uint8_t *p = disk_id + 0x40; p < disk_id + 0x50; p++)
            if (*p == (uint8_t)*w) return *w;
    (void)zones;
    return 'U';
}

SaturnBiosProfile saturn_hle_select_profile(const SaturnImage *image, const char *name,
                                            const char **chosen_name, int *warning)
{
    if (warning) *warning = 0;
    if (name && *name && strcmp(name, "auto") && strcmp(name, "default")) {
        for (unsigned i = 0; i < saturn_hle_profile_count(); i++)
            if (name_equal(name, k_profiles[i].name)) {
                if (chosen_name) *chosen_name = k_profiles[i].name;
                return k_profiles[i].id;
            }
        if (chosen_name) *chosen_name = k_profiles[0].name;
        if (warning) *warning = 1; /* unknown explicit profile: named family fallback + warning */
        return k_profiles[0].id;
    }
    if (name && (!strcmp(name, "auto") || !strcmp(name, "default"))) {
        if (chosen_name) *chosen_name = k_profiles[0].name;
        return k_profiles[0].id;
    }
    const char area = disc_area(image);
    for (unsigned i = 0; i < saturn_hle_profile_count(); i++)
        if (k_profiles[i].area == area) {
            if (chosen_name) *chosen_name = k_profiles[i].name;
            return k_profiles[i].id;
        }
    if (chosen_name) *chosen_name = k_profiles[0].name;
    if (warning) *warning = 1;
    return k_profiles[0].id;
}
