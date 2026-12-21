#include "saturn_hle_internal.h"

/* Generated ROM window: default vector table, public BIOS function table and
 * a few short return stubs.  No byte is taken from a BIOS image. */
int saturn_hle_rom_init(Saturn *s, SaturnHle *h)
{
    (void)s;
    (void)h;
    return 0;
}

static uint8_t public_word_byte(const SaturnHle *h, uint32_t offset)
{
    static const uint32_t entries[10] = {
        0x00000360u, 0x00000364u, 0x00000368u, 0x0000036cu, 0x00000370u,
        0x00000374u, 0x00000360u, 0x00000364u, 0x00000368u, 0x0000036cu,
    };
    const uint32_t word = offset / 4u, byte = offset % 4u;
    return (uint8_t)(entries[word < 10 ? word : 0] >> (24 - 8 * byte));
}

int saturn_hle_rom_read_byte(const Saturn *s, uint32_t physical, uint8_t *out)
{
    if (!s || !s->hle) return 0;
    if (physical >= HLE_ROM_DEFAULT_VECTORS && physical < HLE_ROM_DEFAULT_VECTORS + 0x200u) {
        const uint32_t off = physical - HLE_ROM_DEFAULT_VECTORS;
        const uint32_t vector = off / 4u, byte = off % 4u;
        const uint32_t entry = saturn_hle_default_vector_entry(s->hle->profile->id, vector);
        if (out) *out = (uint8_t)(entry >> (24 - 8 * byte));
        return 1;
    }
    if (physical >= HLE_ROM_PUBLIC_TABLE && physical < HLE_ROM_PUBLIC_TABLE + 40u) {
        if (out) *out = public_word_byte(s->hle, physical - HLE_ROM_PUBLIC_TABLE);
        return 1;
    }
    if (physical >= 0x420u && physical < 0x424u) {
        static const uint8_t rte_nop[4] = { 0x00, 0x2b, 0x00, 0x09 };
        if (out) *out = rte_nop[physical - 0x420u];
        return 1;
    }
    if (physical < 0x40000000u) {
        const uint32_t p = saturn_physical(physical);
        if (p < 0x600u && s->hle->active && !s->bios) {
            if (out) *out = 0;
            return 0;
        }
    }
    (void)s;
    return 0;
}
