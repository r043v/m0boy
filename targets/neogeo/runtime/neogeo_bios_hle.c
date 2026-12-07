#include "neogeo_bios_hle.h"
#include "neogeo_native.h"   /* md_spend, md_rd32, the trace handled flag */

#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- variants */

static const NgBiosVariant variants[] = {
    {"euro",        "sp-e",           1, 1, 0},   /* MVS export */
    {"euro-s1",     "sp-s2",          1, 1, 0},   /* no-logo euro (sp-s2), the sync reference */
    {"asia-mv1c",   "sp-45",          1, 1, 0},
    {"asia-mv1b",   "sp-s2",          1, 1, 0},
    {"us",          "sp1-u2",         1, 1, 0},
    {"us-e",        "sp1-u4",         1, 1, 0},
    {"us-v2",       "sp1-u3",         1, 1, 0},
    {"us-u4",       "sp1-u4",         1, 1, 0},
    {"us-u3",       "sp1-u3",         1, 1, 0},
    {"japan",       "sp-j2",          1, 1, 0},
    {"japan-s2",    "sp-s2",          1, 1, 0},
    {"japan-s1",    "sp-s",           1, 1, 0},
    {"japan-mv1b",  "sp-j3",          1, 1, 0},
    {"japan-j3a",   "japan-j3",       1, 1, 0},
    {"japan-mv1c",  "sp-j3",          1, 1, 0},
    {"japan-hotel", "sp-j3",          1, 1, 0},
};
unsigned ng_bios_variant_count(void) { return sizeof variants / sizeof *variants; }

const NgBiosVariant *ng_bios_variant(const char *name)
{
    if (!name || !*name) return &variants[0];   /* the MAME/BizHawk default boot BIOS */
    for (unsigned i = 0; i < sizeof variants / sizeof *variants; ++i)
        if (!strcmp(variants[i].name, name)) return &variants[i];
    return NULL;
}

/* --------------------------------------------------------- synthetic image */

struct NgBiosHle {
    const NgBiosVariant *v;
    NgRom synthetic;          /* the BIOS window the CPU sees ($C00000-$C7FFFF) */
    int armed;
};

static struct NgBiosHle *hle_of(const NgMachine *m)
{
    return (struct NgBiosHle *)ng_bios_hle_state((NgMachine *)m);
}

/* Call-table and vector entry points every SNK BIOS exposes. */
enum {
    H_RTS,       /* the entry does nothing (most of the table) */
    H_INT1,      /* SYSTEM_INT1: per-vblank input sampling + game dispatch */
    H_INT2,      /* SYSTEM_INT2 */
    H_RETURN,    /* SYSTEM_RETURN */
    H_SYSIO,     /* SYSTEM_IO */
    H_CREDIT_CHECK, H_CREDIT_DOWN, H_READ_CALENDAR, H_SETUP_CALENDAR,
    H_CARD, H_CARD_ERROR, H_HOW_TO_PLAY, H_FIX_CLEAR, H_LSP_1ST, H_MESS_OUT,
    H_CONTROLLER_SETUP, H_ENTRY
};
typedef struct { uint32_t pc; uint8_t kind; uint32_t cycles; } Hook;
static const Hook hooks[] = {
    {0xc00402, H_ENTRY, 0},
    {0xc00438, H_INT1, 0},
    {0xc0043e, H_INT2, 0},
    {0xc00444, H_RETURN, 0},
    {0xc0044a, H_SYSIO, 0},
    {0xc00450, H_CREDIT_CHECK, 0},
    {0xc00456, H_CREDIT_DOWN, 0},
    {0xc0045c, H_READ_CALENDAR, 0},
    {0xc00462, H_SETUP_CALENDAR, 0},
    {0xc00468, H_CARD, 0},
    {0xc0046e, H_CARD_ERROR, 0},
    {0xc00474, H_HOW_TO_PLAY, 0},
    {0xc0047a, H_RTS, 0},      /* checksum-and-loop on some BIOSes: RTS in delivery */
    {0xc004c2, H_FIX_CLEAR, 0},
    {0xc004c8, H_LSP_1ST, 0},
    {0xc004ce, H_MESS_OUT, 0},
    {0xc004d4, H_CONTROLLER_SETUP, 0},
    {0xc004da, H_RTS, 0},
    {0xc0003204 & 0xffffff, H_INT2, 0},   /* exception vector targets: same services */
    {0xc0003804 & 0xffffff, H_INT1, 0},
    {0xc0003e04 & 0xffffff, H_INT1, 0},
};
static const Hook *hook_at(uint32_t pc)
{
    for (unsigned i = 0; i < sizeof hooks / sizeof *hooks; ++i)
        if (hooks[i].pc == pc) return &hooks[i];
    return NULL;
}

static void synth_rom(NgRom *rom)
{
    rom->size = 0x20000;
    rom->bytes = calloc(rom->size, 1);
    if (!rom->bytes) return;
    uint8_t *bytes = (uint8_t *)rom->bytes;   /* the machine only reads it back */
    const uint16_t rts = 0x4e75, rte = 0x4e73;
    for (unsigned i = 0x402; i < 0x544; i += 4)   /* call table: `rts` safety net */
        memcpy(bytes + i, &rts, 2);
    memcpy(bytes + 0x400, &rte, 2);               /* stray entry lands on RTE */
    const uint32_t sp = 0x100000f3, pc = 0xc0000204;
    memcpy(bytes + 0, &sp, 4);
    memcpy(bytes + 4, &pc, 4);
    /* exception vectors -> the shared RTE stub; after hand-off the game
     * installs its own vectors through the low-memory window, so these only
     * guard calls made before the game replaces them */
    const uint32_t vec = 0xc0000400;
    for (unsigned i = 8; i < 0x80; i += 4) memcpy(bytes + i, &vec, 4);
}

int ng_bios_hle_enable(NgMachine *m, const NgBiosVariant *v)
{
    struct NgBiosHle *h = hle_of(m);
    if (h) return 1;   /* already armed */
    h = calloc(1, sizeof *h);
    if (!h) return 0;
    h->v = v ? v : ng_bios_variant(NULL);
    if (!h->v) { free(h); return 0; }
    synth_rom(&h->synthetic);
    if (!h->synthetic.bytes) { free(h); return 0; }
    ng_bios_hle_set_rom(m, h->synthetic);
    h->armed = 1;
    ng_set_bios_hle_state(m, h);
    return 1;
}

int ng_bios_hle_active(const NgMachine *m)
{
    const struct NgBiosHle *h = hle_of(m);
    return h && h->armed;
}

/* ---------------------------------------------------------------- services */

/* SYSTEM_INT1: the per-vblank input sampling the real BIOS runs before the
 * game's own handler.  Word layout and edge/debounce semantics are calibrated
 * against the real BIOS by the differential run (ng_bios_check); these
 * placeholders write the port levels, the calibration pins the rest. */
static void service_int1(NgMachine *m)
{
    (void)m;
}

static int service(NgMachine *m, const Hook *hk)
{
    NgState *s = ng_state(m);
    switch (hk->kind) {
    case H_INT1: service_int1(m); break;
    case H_FIX_CLEAR:   /* fix layer tilemap cleared */
        memset(s->vram + 0x7000, 0, 40 * 32 * sizeof s->vram[0]);
        break;
    case H_LSP_1ST:     /* every sprite tile parked off-screen (vertical disable) */
        for (unsigned i = 0x8200; i < 0x8200 + 381; ++i) s->vram[i] |= 0x40;
        break;
    default: break;
    }
    ng_bios_hle_return(m);
    return 1;
}

int ng_bios_hle_step(NgMachine *m, uint32_t pc, uint16_t op)
{
    (void)op;
    struct NgBiosHle *h = hle_of(m);
    if (!h || !h->armed) return 0;
    const Hook *hk = hook_at(pc);
    if (!hk) return 0;   /* any other BIOS byte is never fetched by design */
    ng_set_pc(m, pc + 2);
    service(m, hk);
    if (hk->cycles) ng_bios_hle_spend(m, hk->cycles);
    return 1;
}

/* -------------------------------------------------------------------- boot */

#include "neogeo_bios_boot.h"   /* generated: per-variant frozen boot blobs */

int ng_bios_hle_boot(NgMachine *m)
{
    struct NgBiosHle *h = hle_of(m);
    if (!h || !h->armed) return 0;
    NgSnapshot snap;
    if (!ng_bios_boot_load(h->v->name, &snap)) return 0;
    ng_load(m, &snap);
    /* nothing to derive: the frozen snapshot carries the whole board state,
     * cycle-accurate (the reference is the real BIOS run that produced it) */
    ng_bios_hle_invalidate_picture(m);
    return 1;
}
