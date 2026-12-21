#include "saturn_hle_internal.h"

#include <string.h>

static void write32_be(Saturn *s, uint32_t address, uint32_t value)
{
    for (unsigned byte = 0; byte < 4; ++byte)
        saturn_poke(s, address + byte, (uint8_t)(value >> (24 - byte * 8)));
}

static void store_word(uint8_t *registers, unsigned offset, uint32_t value)
{
    for (unsigned byte = 0; byte < 4; ++byte)
        registers[offset + byte] = (uint8_t)(value >> (24 - byte * 8));
}

/* Device latches and registers observed at the BIOS hand-off.  Values are
 * scalar state descriptors, generated here and never copied from a ROM. */
int saturn_hle_devices_boot(Saturn *s, SaturnHle *h)
{
    static const struct { uint32_t address, value; } registers[] = {
        { 0x05f80000, 0x80000000 }, { 0x05f80010, 0x0f44ffff },
        { 0x05f80014, 0xffffffff }, { 0x05f80018, 0xffffffff },
        { 0x05f8001c, 0xffffffff }, { 0x05f80020, 0x00010000 },
        { 0x05f80030, 0x80000000 }, { 0x05f80040, 0x03030303 },
        { 0x05f80078, 0x00010000 }, { 0x05f8007c, 0x00010000 },
        { 0x05f80088, 0x00010000 }, { 0x05f8008c, 0x00010000 },
        { 0x05f800ac, 0x00004000 }, { 0x05f800e0, 0x00200000 },
        { 0x05f800f8, 0x00070000 }, { 0x05f80110, 0x00010000 },
        { 0x05f80114, 0x02000200 }, { 0x05f80118, 0x02000000 },
        { 0x05fe0014, 7 }, { 0x05fe0034, 7 }, { 0x05fe0054, 7 },
        { 0x05fe0090, 0x3ff }, { 0x05fe0094, 0x1ff },
        { 0x05fe00a8, 1 }, { 0x05fe00b0, 0x1ff01ff0 },
        { 0x05fe00b4, 0x1ff01ff0 }, { 0x05fe00b8, 0x1f },
        { 0x05fe00c4, 1 }, { 0xffffff00, 0x40 },
        { 0xffffff08, 1 }, { 0xffffff0c, 0x6e },
        { 0xffffff10, 4 }, { 0xffffff18, 4 },
    };
    for (unsigned i = 0; i < sizeof registers / sizeof registers[0]; ++i)
        write32_be(s, registers[i].address, registers[i].value);
    static const struct { uint8_t offset; uint32_t value; } scu_latches[] = {
        { 0x00, 0x260fc000 }, { 0x04, 0x25c0c000 }, { 0x0c, 0x101 },
        { 0x10, 0x100 }, { 0x80, 0x8000 }, { 0x84, 0xf0000000 },
        { 0x8c, 0x2ab }, { 0xa0, 0xffffffff }, { 0xa4, 0x2006 },
    };
    for (unsigned i = 0; i < sizeof scu_latches / sizeof scu_latches[0]; ++i)
        store_word(s->state.scu, scu_latches[i].offset, scu_latches[i].value);
    store_word(s->state.scu, 0x08, h->profile->scu_latch08);
    static const struct { uint32_t address, value; } master_intc[] = {
        { 0xfffffe60u, 0x0f006061u }, { 0xfffffe64u, 0x62636465u },
        { 0xfffffe68u, 0x66000000u }, { 0xfffffee0u, 0x00010000u },
        { 0xfffffee4u, 0x68690000u },
    };
    for (unsigned i = 0; i < sizeof master_intc / sizeof master_intc[0]; ++i)
        write32_be(s, master_intc[i].address, master_intc[i].value);
    saturn_poke(s, SATURN_SMPC + 0x1f, 0x10);
    return 1;
}
