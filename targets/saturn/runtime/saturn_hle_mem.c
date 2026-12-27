#include "saturn_hle_internal.h"

#include <string.h>

static uint16_t e16(uint16_t v) { return v; }

static void put8(Saturn *s, uint32_t addr, uint8_t v)
{
    saturn_poke(s, addr, v);
}

static void put16(Saturn *s, uint32_t addr, uint16_t v)
{
    put8(s, addr, (uint8_t)(v >> 8));
    put8(s, addr + 1, (uint8_t)v);
}

static void put32(Saturn *s, uint32_t addr, uint32_t v)
{
    put8(s, addr, (uint8_t)(v >> 24));
    put8(s, addr + 1, (uint8_t)(v >> 16));
    put8(s, addr + 2, (uint8_t)(v >> 8));
    put8(s, addr + 3, (uint8_t)v);
}

/* Address of the generated six-byte SCU trampoline for one of vectors 64..95. */
uint32_t saturn_hle_scu_vector_address(unsigned vector)
{
    if (vector == 66) return 0x060008f0u;
    if (vector == 78 || vector == 79) return HLE_VECTOR_RTE;
    uint32_t at = 0x840u;
    for (unsigned v = 64; v < 96; v++) {
        if (v == 66 || v == 78 || v == 79) continue;
        if (v == vector) return 0x06000000u + at;
        at += 6u;
    }
    return HLE_VECTOR_RTE;
}

uint32_t saturn_hle_default_vector_entry(SaturnBiosProfile profile, unsigned vector)
{
    (void)profile;
    if (vector == 0x94u) return HLE_SLAVE_IDLE;
    if (vector == 11u) return 0x00000420u;                 /* NMI return path */
    if (vector == 4u || vector == 6u || vector == 9u || vector == 10u)
        return HLE_FATAL_LOOP;                             /* fatal exceptions halt */
    if (vector >= 64u && vector <= 95u)
        return saturn_hle_scu_vector_address(vector);
    return HLE_VECTOR_RTE;
}

static void gen_vector_table(Saturn *s, uint32_t dest, const SaturnHleProfileDesc *p)
{
    for (unsigned v = 0; v < 128; v++) {
        /* on the slave, vectors 65 and 67 are its own HBlank and VBlank requests, not the SCU's */
        const int slave_blank = dest == HLE_SLAVE_VBR && (v == 65u || v == 67u);
        put32(s, dest + v * 4u, slave_blank ? HLE_VECTOR_RTE : saturn_hle_default_vector_entry(p->id, v));
    }
}

static void gen_stub(Saturn *s, uint32_t addr, uint16_t word)
{
    put16(s, addr, word);
}

/* Emit a BRA to an absolute target from the instruction at `at` (delay slot follows). */
static uint16_t bra_word(uint32_t at, uint32_t target)
{
    const int32_t disp = (int32_t)((target - (at + 4u)) / 2u);
    return (uint16_t)(0xa000u | (disp & 0xfffu));
}

static void gen_handler_table(Saturn *s, const SaturnHleProfileDesc *p)
{
    for (unsigned i = 0; i < 32; i++) {
        uint32_t handler = HLE_DEFAULT_HANDLER;
        if (i == 0) handler = saturn_hle_vblank_handler(p);   /* default SCU VBlank helper */
        put32(s, HLE_HANDLER_TABLE + i * 4u, handler);
    }
    /* What a source lets through while it is served, {SR, SCU mask}: its own level, and every source from its own on
       masked.  The timer 1 (8) shares the level and the mask of the DSP (7), what follows is all of level 7. */
    for (unsigned i = 0; i < 32; i++) {
        const unsigned rank = i > 8 ? 9u : i == 8 ? 7u : i;
        put32(s, HLE_MASK_TABLE + i * 4u, (rank > 8 ? 7u : 15u - rank) << 20 | (0xffffu & ~((1u << rank) - 1u)));
    }
}

int saturn_hle_gen_interrupt_stubs(Saturn *s, SaturnHle *h)
{
    const SaturnHleProfileDesc *p = h->profile;
    /* Six-byte trampolines: save R0, branch to dispatcher, load the vector in the delay slot. */
    for (unsigned v = 64; v < 96; v++) {
        if (v == 66 || v == 78 || v == 79) continue;
        const uint32_t at = saturn_hle_scu_vector_address(v);
        if (at < 0x06000840u || at > 0x060008e8u) continue;
        gen_stub(s, at, 0x2f06u);                              /* mov.l r0,@-r15 */
        gen_stub(s, at + 2u, bra_word(at + 2u, HLE_DISPATCH));  /* bra dispatcher */
        gen_stub(s, at + 4u, (uint16_t)(0xe000u | v));          /* mov #vector,r0 */
    }
    /* Vector 66 falls into the common dispatcher: save R0 and load its number. */
    gen_stub(s, 0x060008f0u, 0x2f06u);
    gen_stub(s, 0x060008f2u, (uint16_t)(0xe000u | 66u));

    /* Common dispatcher at $060008F4, R0 = vector: the sources that must wait are masked in the SCU (work-area copy and
       register), SR is lowered to what the table says, the installed handler runs, the masks come back.  A handler may
       then clear SR and let the more urgent sources in without being entered again itself.  It runs into the RTE. */
    static const uint16_t dispatcher[] = {
        0x4f22u, 0x4f13u,                                               /* pr, gbr */
        0x2f76u, 0x2f66u, 0x2f56u, 0x2f46u, 0x2f36u, 0x2f26u, 0x2f16u,  /* r7..r1 */
        0x4008u,            /* shll2 r0 */
        0xd700u, 0x067eu,   /* r6 = handlers[vector] */
        0xd701u, 0x047eu,   /* r4 = {SR, mask} of the vector */
        0xd502u, 0x6352u, 0x2f36u, /* r3 = masks in force, saved */
        0x674fu, 0x4429u,   /* exts.w r4,r7; shlr16 r4 */
        0x273bu,            /* or r3,r7 */
        0x2572u, 0xd503u, 0x2572u, /* work-area copy, then the register */
        0x440eu,            /* ldc r4,sr */
        0x460bu, 0x0009u,   /* jsr @r6 */
        0xe0f0u, 0x400eu,   /* nothing comes in from here on */
        0x63f6u, 0xd502u, 0x2532u, 0xd503u, 0x2532u, /* masks back */
        0x61f6u, 0x62f6u, 0x63f6u, 0x64f6u, 0x65f6u, 0x66f6u, 0x67f6u,
        0x4f17u, 0x4f26u, 0x60f6u,
    };
    enum { DISPATCH_LITERALS = 0x06000958 };
    static const uint32_t literals[4] = { HLE_HANDLER_TABLE - 0x100u, HLE_MASK_TABLE - 0x100u, 0x06000348u, 0x25fe00a0u };
    _Static_assert(HLE_DISPATCH + sizeof dispatcher == HLE_VECTOR_RTE, "the dispatcher runs into the RTE");
    for (unsigned i = 0; i < sizeof dispatcher / sizeof dispatcher[0]; i++) {
        const uint32_t at = HLE_DISPATCH + 2u * i;
        uint16_t word = dispatcher[i];
        if (word >> 12 == 0xdu)   /* mov.l literal,Rn: the low byte is the number of the literal */
            word = (uint16_t)((word & 0xff00u) | (DISPATCH_LITERALS + 4u * (word & 0xffu) - ((at + 4u) & ~3u)) / 4u);
        gen_stub(s, at, word);
    }
    for (unsigned i = 0; i < 4; i++) put32(s, DISPATCH_LITERALS + 4u * i, literals[i]);

    /* Public stubs in the work area. */
    gen_stub(s, HLE_DEFAULT_HANDLER, 0x000bu); gen_stub(s, HLE_DEFAULT_HANDLER + 2u, 0x0009u); /* rts; nop */
    gen_stub(s, HLE_VECTOR_RTE, 0x002bu); gen_stub(s, HLE_VECTOR_RTE + 2u, 0x0009u);            /* rte; nop */
    gen_stub(s, HLE_FATAL_LOOP, 0xe0f0u);       /* mov #0xf0,r0 */
    gen_stub(s, HLE_FATAL_LOOP + 2u, 0x400eu);  /* ldc r0,sr */
    gen_stub(s, HLE_FATAL_LOOP + 4u, 0xaffeu);  /* bra self */
    gen_stub(s, HLE_FATAL_LOOP + 6u, 0x0009u);  /* nop */
    gen_stub(s, HLE_SLAVE_IDLE, 0xaffeu);       /* bra self */
    gen_stub(s, HLE_SLAVE_IDLE + 2u, 0x0009u);

    gen_handler_table(s, p);
    return 0;
}

static void gen_copyright(Saturn *s)
{
    static const char line[] = "COPYRIGHT(C) SEGA ENTERPRISES,LTD. 1994 ALL RIGHTS RESERVED     ";
    const unsigned at = 0x3c0u;
    for (unsigned i = 0; i < 64; i++)
        put8(s, HLE_WORK_BASE + at + i, i < sizeof line - 1 ? (uint8_t)line[i] : ' ');
}

int saturn_hle_mem_seed(Saturn *s, SaturnHle *h)
{
    const SaturnHleProfileDesc *p = h->profile;
    static const uint32_t handler = HLE_DEFAULT_HANDLER;

    if (s->bios) return 0;

    /* Master and slave exception vector tables. */
    gen_vector_table(s, HLE_MASTER_VBR, p);
    gen_vector_table(s, HLE_SLAVE_VBR, p);
    /* ROM default vector table (the same 128 entries, read by SYS_SETSINT on NULL). */
    for (unsigned v = 0; v < 128; v++)
        saturn_hle_write32(s, HLE_ROM_DEFAULT_VECTORS + v * 4u,
                           saturn_hle_default_vector_entry(p->id, v));

    /* Revision/header block. */
    for (unsigned i = 0; i < 4; i++) put32(s, HLE_WORK_BASE + 0x200u + 4 * i, p->version_marker[i]);
    put32(s, HLE_WORK_BASE + 0x21cu, 4);
    for (unsigned i = 0; i < 3; i++) put32(s, HLE_WORK_BASE + 0x220u + 4 * i, p->hash[i]);

    /* BiOS helper and service slots. */
    static const struct { uint16_t off; uint32_t value; } slots[] = {
        { 0x234, 0x000002acu }, { 0x238, 0x000002bcu }, { 0x23c, 0x00000350u },
        { 0x250, HLE_SLAVE_IDLE }, { 0x254, 0x00001a18u },
        { 0x258, HLE_DEFAULT_HANDLER }, { 0x25c, HLE_DEFAULT_HANDLER },
        { 0x260, 0x06000c00u },
        { 0x268, 0x00001a18u }, { 0x26c, 0x0000186cu },
        { 0x280, 0x06000810u }, { 0x288, 0x000018a8u }, { 0x28c, 0x00001874u },
        { 0x29c, 0x00001904u }, { 0x2a0, 0x00001000u },
        { 0x2b0, 0x06010000u }, { 0x2c4, 0x06001120u }, { 0x2c8, 0x00001a3cu },
        { 0x2cc, 0x00001912u }, { 0x2d4, 0x000018feu },
        { 0x300, 0x06000794u }, { 0x304, 0x0600077cu },
        { 0x308, handler }, { 0x30c, handler },
        { 0x310, 0x06000784u }, { 0x314, 0x06000774u },
        { 0x318, handler }, { 0x31c, handler },
        { 0x320, 0x060006b0u },
        { 0x328, 0x000004c8u }, { 0x32c, 0x00001800u },
        { 0x330, 0x060007f0u }, { 0x334, 0x060007feu },
        { 0x340, 0x060007b0u }, { 0x344, 0x060007c0u },
        { 0x348, 0xfffffffeu }, { 0x34c, HLE_IST_CLEAR },
        { 0x358, 0x0007d600u }, { 0x35c, 0x0007d660u },
    };
    for (unsigned i = 0; i < sizeof slots / sizeof slots[0]; i++)
        put32(s, HLE_WORK_BASE + slots[i].off, slots[i].value);
    for (unsigned off = 0x360; off <= 0x37c; off += 4) put32(s, HLE_WORK_BASE + off, handler);
    put32(s, HLE_WORK_BASE + 0x338u, handler);
    put32(s, HLE_WORK_BASE + 0x33cu, handler);
    /* Scalar work-area fields observed from a real US 1.00a handoff. */
    put32(s, HLE_WORK_BASE + 0x240u, 0x32524459u); /* "2RDY" */
    put32(s, HLE_WORK_BASE + 0x248u, 0x00002000u);
    put32(s, HLE_WORK_BASE + 0x260u, 0x06000d00u);
    put32(s, HLE_WORK_BASE + 0x290u, 0);

    /* Profile helper entry addresses. */
    static const uint16_t helper_offsets[7] = { 0x270, 0x274, 0x284, 0x298, 0x2d0, 0x2d8, 0x2dc };
    for (unsigned i = 0; i < 7; i++) put32(s, HLE_WORK_BASE + helper_offsets[i], p->helper_slots[i]);

    for (unsigned i = 0; i < 9; i++) put32(s, HLE_WORK_BASE + 0x380u + 4u * i, p->vector_masks[i]);
    put32(s, HLE_WORK_BASE + 0x324u, 0);
    gen_copyright(s);

    /* Default vectors and work-area jump tables. */
    saturn_hle_gen_interrupt_stubs(s, h);
    put32(s, HLE_WORK_BASE + 0x3a8u, 0x01000000u);
    put32(s, HLE_WORK_BASE + 0x3acu, 0x80410101u);
    put32(s, HLE_WORK_BASE + 0x3b0u, 0x00000096u);

    h->seeded = 1;
    return 1;
}
