#include "saturn_hle_internal.h"
#include <stdio.h>

/* Generated ROM window: default vector table, public BIOS function table and
 * a few short return stubs.  No byte is taken from a BIOS image. */
int saturn_hle_rom_init(Saturn *s, SaturnHle *h)
{
    (void)s;
    (void)h;
    return 0;
}

/* The published table: hardware initialisation, licence font, licence text,
 * restart and LZSS sit at slots 0, 3, 4, 5 and 8; the other words are not
 * entry points. The security code of a disc calls slots 3 and 4. */
static uint8_t public_word_byte(uint32_t offset)
{
    static const uint32_t entries[10] = {
        0x00000360u, 0, 0, 0x00000364u, 0x00000368u, 0x0000036cu, 0, 0, 0x00000370u, 0,
    };
    const uint32_t word = offset / 4u, byte = offset % 4u;
    return (uint8_t)(entries[word < 10 ? word : 1] >> (24 - 8 * byte));
}

static void unknown_read(const Saturn *s, uint32_t at)
{
    SaturnHle *h = s->hle;
    const uint32_t word = at & ~3u, pc = s->sh->cpu.pc;
    /* an observer reads the 16 bytes at the PC it records, services served here (PER, BUP) included: no code to miss */
    if (pc >= 0x0007d600u && pc < 0x0007d730u && word - (pc & ~3u) <= 16u) return;
    h->unknown_reads++;
    for (unsigned i = 0; i < h->unknown_words; i++) if (h->unknown_at[i] == word) return;
    if (h->unknown_words == sizeof h->unknown_at / sizeof *h->unknown_at) return;
    h->unknown_at[h->unknown_words++] = word;
    fprintf(stderr, "Saturn HLE: nothing at BIOS address %05x, read near pc=%08x in frame %u\n", word, s->sh->cpu.pc, (unsigned)s->state.frame);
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
        if (out) *out = public_word_byte(physical - HLE_ROM_PUBLIC_TABLE);
        return 1;
    }
    if (physical >= 0x420u && physical < 0x424u) {
        static const uint8_t rte_nop[4] = { 0x00, 0x2b, 0x00, 0x09 };
        if (out) *out = rte_nop[physical - 0x420u];
        return 1;
    }
    if (physical < 0x40000000u) {
        const uint32_t p = saturn_physical(physical);
        if (s->hle->active && !s->bios) {   /* nothing is published there: the game wants a byte of the real BIOS */
            unknown_read(s, p);
            if (p < 0x600u && out) *out = 0;
        }
    }
    (void)s;
    return 0;
}
