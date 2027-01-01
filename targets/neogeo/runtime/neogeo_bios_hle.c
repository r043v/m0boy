#include "neogeo_bios_hle.h"
#include "neogeo_m68k.h"   /* the 68000 and its times */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

/* ---------------------------------------------------------------- variants */

/* The 13 bytes each BIOS ROM keeps at $C1F000 (or $C1F800) and copies into
 * the battery RAM at $3A: per-slot cabinet configuration.  Read from the
 * BIOS images; only four distinct tables exist across the 16 variants. */
static const uint8_t cfg_euro[13]  = {1,1,1,2,1,1,1,3,0,0,0x30,0x3b,0};
static const uint8_t cfg_us[13]    = {1,1,1,1,1,1,1,1,1,1,0x30,0x3b,0};
static const uint8_t cfg_japan[13] = {1,1,1,2,1,1,1,2,0,0,0x30,0x3b,0};
static const uint8_t cfg_hotel[13] = {1,1,1,2,1,1,1,2,0,1,0x30,0x3b,0};

static const NgBiosVariant variants[] = {
    /* `entry` is the BIOS program member actually selected by the CRC table in
     * neogeo_rom.c (the MAME zip names).  The old table was shifted by one
     * slot: `euro` is sp-s2, `euro-s1` is sp-s. */
    {"euro",        "sp-s2.sp1",      1, 1, 0, 2, 2, cfg_euro},   /* CRC 9036d879, the verified reference */
    {"euro-s1",     "sp-s.sp1",       1, 1, 0, 2, 4, cfg_euro},   /* CRC c7f2fa45, no-logo euro */
    {"asia-mv1c",   "sp-45.sp1",      1, 1, 0, 2, 2, cfg_euro},
    {"asia-mv1b",   "sp-s3.sp1",      1, 1, 0, 2, 2, cfg_euro},
    {"us",          "sp-u2.sp1",      1, 1, 0, 1, 2, cfg_us},
    {"us-e",        "sp-e.sp1",       1, 1, 0, 1, 2, cfg_euro},
    {"us-v2",       "sp1-u2",         1, 1, 0, 1, 4, cfg_us},
    {"us-u4",       "sp1-u4.bin",     1, 1, 0, 1, 4, cfg_euro},
    {"us-u3",       "sp1-u3.bin",     1, 1, 0, 1, 4, cfg_euro},
    {"japan",       "vs-bios.rom",    1, 1, 0, 0, 2, cfg_japan},
    {"japan-s2",    "sp-j2.sp1",      1, 1, 0, 0, 2, cfg_japan},
    {"japan-s1",    "sp1.jipan.1024", 1, 1, 0, 0, 4, cfg_japan},
    /* japan-mv1b: with the chip-selection bug fixed (the BIOS actually booted
     * used to be a different security chip than the key asked), this variant
     * boots and freezes like the others; the "never reaches the game" report
     * was an artifact of that bug. */
    {"japan-mv1b",  "japan-j3.bin",   1, 1, 0, 0, 2, cfg_japan},
    {"japan-j3a",   "sp1-j3.bin",     1, 1, 0, 0, 4, cfg_japan},
    {"japan-mv1c",  "sp-j3.sp1",      1, 1, 0, 0, 2, cfg_japan},
    {"japan-hotel", "sp-1v1_3db8c.bin", 1, 1, 0, 0, 2, cfg_hotel},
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
    int keep_rom;             /* real BIOS kept: boot/entry code must run */
    int attract_jsr;          /* SYSTEM_IO tail executed jsr $C1183C */
    int sysio_direct;         /* SYSTEM_IO came from the game, not from INT1 */
    uint32_t sysio_a7;        /* a7 at that direct SYSTEM_IO entry */
    int pending_credit_call;  /* $C1174E jsr $128.w handed to the CPU */
    int credit_pending;       /* $128 credit callback in flight */
    int credit_guarded;       /* inside the callback: do not recurse */
    uint32_t credit_a7;       /* outer SYSTEM_IO frame to return to */
    int tail_12be6;           /* SYSTEM_IO tail called $C12BE6 (credit counter) */
    /* Movie/menu handshake: the real BIOS sits at the game-title "PUSH P1 OR
     * P2 START" screen and only launches the cartridge when a start button
     * arrives (Metal Slug: frame 578, two coins inserted at 564/567).  The
     * default HLE delivery skips that menu and launches at boot; a TAS replay
     * must keep the machine parked on the title until the movie's start, or
     * the game begins hundreds of frames early and consumes the menu inputs
     * as empty in-game attract.  Parked = a synthetic `bra.s *` at
     * $C1FF00; the input tick credits coins and launches like the menu. */
    int menu_wait, menu_active, menu_started, menu_countdown, menu_launched;
    uint64_t menu_launch_frame;   /* end of the BIOS's logo animation */
    /* Service Mode, reduced to what changes the machine: which screen, the
     * cursor of each, and the pad of the previous frame (edge detection). */
    int service_screen;           /* 0 closed, 1 top, 2 soft-DIP list, 3 game settings */
    int service_cursor[4];
    uint8_t service_pad;
    uint8_t launch_trim;          /* INT1s left before the one that ends the BIOS phase */
    uint64_t menu_last_frame;
    uint64_t credit_last_frame;
    int credit_fresh;         /* a coin was credited this frame (frame hook) */
};

static struct NgBiosHle *hle_of(const NgMachine *m)
{
    return (struct NgBiosHle *)ng_bios_hle_state((NgMachine *)m);
}

#define NG_HLE_MENU_PC 0xc1ff00u  /* synthetic BIOS offset $1FF00, addressed as the CPU sees it */
static unsigned bcd_add(unsigned a, unsigned b);   /* defined with the credit services below */

/* Publish the launch state the real menu leaves at frame 580 and run the
 * BIOS hand-off ($C11286): $10FD80=$82 (game bit + two credits), $10FD81=3,
 * $10FDAE=3, $10FDAF=2, the credit record at $10FDB0..$10FDB7 and the
 * cleared coin counters.  The synthetic $C11286 then jumps to the cartridge
 * entry at $122. */
static void wram_wr32(NgState *s, unsigned off, uint32_t v);

/* The battery-RAM time chains SYSTEM_IO runs once a frame: the real BIOS has
 * run them 16 frames further than the parked HLE when it relaunches (the
 * 60-frame chain $D0005D/5C), and one frame further for the seconds divider
 * $D0004C and the output timer $D00038.  Their carries change the cost of
 * SYSTEM_IO, hence the cycle the game resumes on. */
static void hle_advance_clocks(uint8_t *k)
{
    for (unsigned i = 0; i < 16; ++i) {
        if (--k[0x5D]) continue;
        k[0x5D] = 0x3C;
        if (++k[0x5C] >= 0x3C) { k[0x5C] = 0; ++k[0x5B]; }
    }
    k[0x4C] = k[0x4C] ? (uint8_t)(k[0x4C] - 1) : 0x3B;
    if (k[0x38]) --k[0x38];
}

static void hle_menu_launch(NgMachine *m)
{
    NgState *s = ng_state(m);
    struct NgBiosHle *h = hle_of(m);
    uint8_t *k = s->sram;
    uint32_t d[8], a[8];
    ng_bios_hle_regs(m, d, a);
    int separate = h->v->slotcfg == cfg_us;
    uint32_t d0 = !k[0x43] && (k[0x34] | k[0x35]) ? 3u : 2u;
    d[0] = d0;
    d[1] = 2;
    ng_bios_hle_set_regs(m, d, a);
    ng_bios_hle_set_a5(m, 0x10f300);   /* the hand-off code addresses BIOS RAM through a5 */
    h->menu_active = 0;
    s->wram[0xFD81] = 2;
    /* The hand-off clears $FDB6..$FDBD and publishes D0 at $C112B2. */
    s->wram[0xFDAF] = 1;
    s->wram[0xFDB0] = 0; s->wram[0xFDB1] = 0;
    s->wram[0xFDB2] = 0; s->wram[0xFDB3] = 0;
    s->wram[0xFDB4] = 0;
    s->wram[0xFDB5] = 0;
    /* The parked Euro menu skips the coin service's countdown reload. */
    int euro = !strcmp(h->v->name, "euro");
    s->wram[0xFDDA] = euro ? k[0x44] : 0;
    s->wram[0xFDDB] = euro ? k[0x45] : 0;
    s->wram[0xFD94] = 0; s->wram[0xFD9A] = 0;
    /* The BIOS timers as the relaunch leaves them: SYSTEM_IO ignores credits
     * while $10FEE1 counts down, its frame counter ($10FE88) has just been
     * restarted, and the two controller records are mid-period. */
    /* Euro SP-S2 and separate-credit BIOSes enter after four VBlanks. */
    unsigned elapsed = (separate || euro) ? 4 : 3;
    s->wram[0xFEE1] = 14 - elapsed; s->wram[0xFEE2] = 1;
    wram_wr32(s, 0xFE88, elapsed);
    /* US v2 has polled both controllers four times at hand-off. */
    s->wram[0xFD99] = s->wram[0xFD9F] = !strcmp(h->v->name, "us-v2") ? 5 : 6;
    hle_advance_clocks(k);
    h->menu_launched = 1;
    h->launch_trim = 2;           /* the hand-off waits for two VBlanks */
    ng_set_pc(m, 0xc11286);
}

/* The coin counter is BCD at $D00024/$D00025 against the pulses-per-coin
 * byte at $D0003A/$D0003C; the credits-per-coin byte follows it. */
static int hle_coin_tick(NgMachine *m)
{
    NgState *s = ng_state(m);
    struct NgBiosHle *h = hle_of(m);
    /* The parked menu needs its own poll. Once the US v2 game runs,
     * SYSTEM_IO debounces pulses and credits each balance itself. */
    if ((!h->menu_wait || h->menu_launched) && !strcmp(h->v->name, "us-v2")) return 0;
    if (s->frame == h->credit_last_frame) return 0;
    h->credit_last_frame = s->frame;
    uint8_t *k = s->sram;
    int credited = 0;
    unsigned coins = s->input.coins;
    for (unsigned slot = 0; slot < 2; ++slot) {
        if (!(coins & (1u << slot))) continue;
        unsigned count = k[0x24 + slot];
        unsigned threshold = k[0x3A + 2 * slot];
        if (!threshold) continue;
        count++;
        if (count >= threshold) {
            count -= threshold;
            unsigned paid = bcd_add(1, k[0x34 + slot]);
            k[0x34 + slot] = (uint8_t)(paid & 0x100 ? 0x99 : paid);
            credited = 1;
        }
        k[0x24 + slot] = (uint8_t)count;
    }
    return credited;
}

void ng_bios_hle_frame(NgMachine *m)
{
    struct NgBiosHle *h = hle_of(m);
    if (h && h->armed && hle_coin_tick(m)) h->credit_fresh = 1;
}

/* What the BIOS saves to battery RAM when the cartridge returns from its first
 * (initialisation) entry: the soft-DIP bytes ($C122D8: $10FD84..93 into
 * $D00220 + 16*index) and the game's own backup block ($C12322: the area the
 * header names at $10E, length at $112, into $D00320 + $1000*index).  The index
 * is the per-slot word at $D00124 + 4*slot + 2; slot is $D00108. */
static void hle_save_game_backup(NgMachine *m)
{
    uint8_t *k = ng_state(m)->sram;
    unsigned slot = k[0x108];
    if (slot >= 8) return;
    unsigned index = (unsigned)k[0x124 + slot * 4 + 2] << 8 | k[0x124 + slot * 4 + 3];
    if (index >= 8) return;
    for (unsigned i = 0; i < 16; ++i)
        k[0x220 + index * 16 + i] = ng_state(m)->wram[0xFD84 + i];
    uint32_t from = (uint32_t)ng_peek16(m, 0x10e) << 16 | ng_peek16(m, 0x110);
    unsigned len = ng_peek16(m, 0x112);
    uint32_t to = 0x320 + (index << 12);
    if (from < 0x100000 || from + len > 0x110000 || len > 0x1000 || to + len > 0x10000) return;
    memcpy(k + to, ng_state(m)->wram + (from - 0x100000), len);
}

/* The BIOS's logo animation: frames between the cartridge's first
 * SYSTEM_RETURN (or the exit from Service Mode) and the next `jmp $122`
 * (observed with the euro BIOS on Metal Slug). */
#define NG_HLE_LOGO_FRAMES 243u
#define NG_HLE_LAUNCH_TRIM 54u
#define NG_HLE_SERVICE_ITEMS 7       /* top menu; the third is SOFT DIP, the last EXIT */

/* The rows of a game's settings screen, from its title record (already decoded
 * into the work page): two time options (word, FFFF absent), two count options
 * (byte, FF absent), then the enumerated options (low nibble of the record byte
 * = number of choices, 0 absent).  Returns the work-RAM offset of row `row` and
 * its number of choices, or 0 when there is no such row. */
static unsigned service_row(NgMachine *m, const uint8_t *rec, int row, unsigned *choices)
{
    const uint8_t *w = ng_state(m)->wram;
    *choices = 0;
    for (unsigned t = 0; t < 2; ++t)
        if (rec[2 * t] != 0xff || rec[2 * t + 1] != 0xff)
            if (!row--) return 0xFD84 + 2 * t;
    for (unsigned c = 0; c < 2; ++c)
        if (rec[4 + c] != 0xff)
            if (!row--) { *choices = 100; return 0xFD88 + c; }
    for (unsigned o = 0; o < 10; ++o)
        if (rec[6 + o] & 15)
            if (!row--) { *choices = rec[6 + o] & 15; return 0xFD8A + o; }
    (void)w;
    return 0;
}

/* The cartridge's soft-DIP record: 16 bytes after its title (region pointer at $116). */
static int service_record(NgMachine *m, uint8_t rec[16])
{
    uint32_t at = 0x116 + 4 * hle_of(m)->v->region;
    uint32_t title = (uint32_t)ng_peek16(m, at) << 16 | ng_peek16(m, at + 2);
    if (!title) return 0;
    for (unsigned i = 0; i < 16; i += 2) {
        uint16_t v = ng_peek16(m, title + 16 + i);
        rec[i] = (uint8_t)(v >> 8);
        rec[i + 1] = (uint8_t)v;
    }
    return 1;
}

static void hle_save_game_backup(NgMachine *m);

/* One frame of Service Mode: up/down move, A enters or steps the value, B steps
 * it back, C returns.  Leaving by EXIT saves the settings and starts the logo. */
static void hle_service_tick(NgMachine *m)
{
    NgState *s = ng_state(m);
    struct NgBiosHle *h = hle_of(m);
    uint8_t pad = s->input.p1, hit = (uint8_t)(pad & ~h->service_pad);
    h->service_pad = pad;
    int *cur = &h->service_cursor[h->service_screen];
    uint8_t rec[16];
    int items = NG_HLE_SERVICE_ITEMS;
    unsigned choices = 0;
    if (h->service_screen == 2) items = 2;                    /* system, the one cartridge */
    if (h->service_screen == 3) {
        if (!service_record(m, rec)) { h->service_screen = 2; return; }
        for (items = 0; service_row(m, rec, items, &choices); ++items) {}
        if (!items) items = 1;
    }
    if (hit & 0x01) *cur = (*cur + items - 1) % items;
    if (hit & 0x02) *cur = (*cur + 1) % items;
    if (h->service_screen == 3) {
        unsigned off = service_row(m, rec, *cur, &choices);
        if (off && choices && (hit & 0x10)) s->wram[off] = (uint8_t)((s->wram[off] + 1u) % choices);
        if (off && choices && (hit & 0x20)) s->wram[off] = (uint8_t)((s->wram[off] + choices - 1u) % choices);
        if (hit & 0x40) { hle_save_game_backup(m); h->service_screen = 2; }
    } else if (h->service_screen == 2) {
        if ((hit & 0x10) && *cur == 1) { h->service_cursor[3] = 0; h->service_screen = 3; }
        if (hit & 0x40) h->service_screen = 1;
    } else if (hit & 0x10) {
        if (*cur == 2) { h->service_cursor[2] = 0; h->service_screen = 2; }
        if (*cur == NG_HLE_SERVICE_ITEMS - 1) {
            h->service_screen = 0;
            h->menu_launch_frame = s->frame + NG_HLE_LOGO_FRAMES;
        }
    }
}

static void hle_menu_tick(NgMachine *m)
{
    NgState *s = ng_state(m);
    struct NgBiosHle *h = hle_of(m);
    if (s->frame == h->menu_last_frame) return;
    h->menu_last_frame = s->frame;
    hle_coin_tick(m);
    h->credit_fresh = 0;
    if (!h->service_screen && s->input.test && !h->menu_launched) {
        h->service_screen = 1;
        h->service_cursor[1] = 0;
        h->service_pad = s->input.p1;
    } else if (h->service_screen) {
        hle_service_tick(m);
    }
    if (!h->service_screen && s->frame >= h->menu_launch_frame && !h->menu_launched)
        hle_menu_launch(m);
    else
        s->watchdog_at = s->cycle + NG_WATCHDOG_CYCLES;   /* the parked BIOS still refreshes the watchdog */
}

static void hle_warm_reset(NgMachine *m);

/* Call-table and vector entry points every SNK BIOS exposes. */
enum {
    H_RTS,       /* the entry does nothing (most of the table) */
    H_INT1,      /* SYSTEM_INT1: per-vblank input sampling + game dispatch */
    H_INT2,      /* SYSTEM_INT2 */
    H_RETURN,    /* SYSTEM_RETURN */
    H_SYSIO,     /* SYSTEM_IO */
    H_CREDIT_CHECK, H_CREDIT_DOWN, H_READ_CALENDAR, H_SETUP_CALENDAR,
    H_CARD, H_CARD_ERROR, H_HOW_TO_PLAY, H_FIX_CLEAR, H_LSP_1ST, H_MESS_OUT,
    H_CONTROLLER_SETUP, H_ENTRY, H_RESET
};
typedef struct { uint32_t pc; uint8_t kind; uint32_t cycles; } Hook;
static const Hook hooks[] = {
    {0xc00204, H_RESET, 0},    /* reset vector target of the synthetic image */
    {0xc00402, H_ENTRY, 0},
    {0xc00438, H_INT1, 0},     /* SYSTEM_INT1 (IRQ level 1 vector target) */
    {0xc0043e, H_INT2, 0},     /* SYSTEM_INT2 */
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
};
static const Hook *hook_at(uint32_t pc)
{
    for (unsigned i = 0; i < sizeof hooks / sizeof *hooks; ++i)
        if (hooks[i].pc == pc) return &hooks[i];
    return NULL;
}

/* Build two MESS_OUT lists for the synthetic BIOS. The logo uses three
 * rows of FIX tiles and two groups of 18 sprites driven by work RAM. */
static void menu_word(uint8_t **out, unsigned word)
{
    *(*out)++ = (uint8_t)(word >> 8);
    *(*out)++ = (uint8_t)word;
}

static void build_menu_messages(uint8_t *bytes)
{
    uint8_t *out = bytes + 0x17ef0;
    menu_word(&out, 0x0102); /* increment by one word */
    menu_word(&out, 0x0301); /* fixed-length word transfers */
    menu_word(&out, 36);
    for (unsigned group = 0; group < 3; ++group) {
        menu_word(&out, 3);
        menu_word(&out, 0x8401 - group * 0x200);
        /* The three contiguous arrays share one advancing source. */
        menu_word(&out, group ? 6 : 4);
        if (!group) {
            menu_word(&out, 0x10);
            menu_word(&out, 0xfc00);
        }
    }
    menu_word(&out, 0);

    out = bytes + 0x1f30e;
    menu_word(&out, 0x2002); /* FIX columns are 32 words apart */
    menu_word(&out, 0x0101);
    menu_word(&out, 0xf20a); /* palette 15, page 2, ten tiles */
    uint8_t *tiles = bytes + 0x1f400;
    for (unsigned row = 0; row < 3; ++row) {
        menu_word(&out, row ? 5 : 3);
        menu_word(&out, row ? 1 : 0x7000 + 15 * 32 + 22);
        menu_word(&out, row ? 6 : 4);
        if (!row) {
            menu_word(&out, 0xc1);
            menu_word(&out, 0xf400);
        }
        for (unsigned col = 0; col < 10; ++col) {
            unsigned tile = row * 10 + col;
            if (tile >= 16) tile += 4;
            if (row == 2 && col >= 8) tile = col == 8 ? 0x40 : 0x5e;
            *tiles++ = (uint8_t)tile;
        }
    }
    menu_word(&out, 0);

    /* The reveal uses word-sized FIX entries, separate from the byte list. */
    out = bytes + 0x1f34a;
    for (unsigned i = 0; i < 64; ++i) {
        unsigned tile;
        if (i < 23) tile = 5 + i + (i >= 11 ? 4 : 0);
        else if (i == 23) tile = 0x40;
        else if (i < 27) tile = 0x5e + i - 24;
        else if (i < 31) tile = 0x7c + i - 27;
        else if (i < 38) tile = 0x99 + i - 31;
        else if (i == 38) tile = 0xff;
        else if (i < 45) tile = 0xba + i - 39;
        else if (i < 52) tile = 0xd9 + i - 45;
        else if (i < 56) tile = 0xfa + i - 52;
        else tile = 0x100 + i - 56;
        menu_word(&out, 0xf000 | tile);
    }
}

/* Direct launch fallback. The waiting menu intercepts this PC for request 1. */
static const uint8_t launch_jmp[] = { 0x4e,0xf9,0x00,0x00,0x01,0x22 };

/* $C04200: the permutation the cartridges read for their random numbers (the cartridge supplies the index and owns
 * the RNG state). SNK's table is BIOS data and is not shipped: ours is a permutation of the same 256 values, drawn
 * from a fixed seed. A game then plays with other random numbers than on the console, so a TAS movie or a comparison
 * with the BIOS needs the real table: it is taken from the BIOS image whenever one is loaded (see arm()). */
static void fill_random_table(uint8_t *table)
{
    uint32_t x = 0x6d30626fu;   /* "m0bo" */
    for (unsigned i = 0; i < 256; ++i) table[i] = (uint8_t)i;
    for (unsigned i = 255; i; --i) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        const unsigned j = x % (i + 1);
        const uint8_t t = table[i]; table[i] = table[j]; table[j] = t;
    }
}

/* 1 when the loaded BIOS holds a permutation at $C04200 (every MVS/AES BIOS here does). */
static int copy_random_table(uint8_t *table, const NgRom *bios)
{
    uint8_t seen[256] = {0};
    if (!bios->bytes || bios->size < 0x4300) return 0;
    for (unsigned i = 0; i < 256; ++i) {
        if (seen[bios->bytes[0x4200 + i]]++) return 0;
    }
    memcpy(table, bios->bytes + 0x4200, 256);
    return 1;
}

/* $C03000: nearest integer distance for two six-bit coordinates.
 * The distance rounds up from r when x*x + y*y exceeds r*r + r. */
static void fill_distance_table(uint8_t *bytes)
{
    for (unsigned y = 0; y < 64; ++y) {
        unsigned r = y;
        for (unsigned x = 0; x < 64; ++x) {
            while (r * (r + 1) < x * x + y * y) ++r;
            bytes[0x3000 + 64 * y + x] = (uint8_t)r;
        }
    }
}

/* $C04000: unsigned sine magnitudes, with the sign supplied by the
 * cartridge. Rotate a Q30 unit vector by pi/128 per sample and round
 * to Q16. The cartridge swaps the halves of 1 to recover 0x10000. */
static void fill_sine_table(uint8_t *bytes)
{
    const int64_t c = 1073418433, s = 26350943, half = 1LL << 29;
    int64_t x = 1LL << 30, y = 0;
    for (unsigned i = 0; i < 128; ++i) {
        unsigned value = (unsigned)((y + 8192) >> 14);
        if (i == 64) value = 1;
        /* Two non-mathematical entries repeated in both half-turns. */
        if (i == 94) value = 48634;
        if (i == 110) value = 26580;
        for (unsigned j = i; j < 256; j += 128) {
            bytes[0x4000 + 2 * j] = (uint8_t)(value >> 8);
            bytes[0x4001 + 2 * j] = (uint8_t)value;
        }
        int64_t next_x = (x * c - y * s + half) >> 30;
        y = (x * s + y * c + half) >> 30;
        x = next_x;
    }
}

/* $C02000: the BIOS arctangent table, 64x64 bytes.  Entry (row, col) is
 * round(64 * atan2(row, col) / (pi/2)): the angle of the vector in units of
 * 1/64 of a quadrant, with (0,0) defined as a full quadrant.  Games use it
 * to aim objects at each other.  It is mathematical data, so the HLE
 * generates it (integer CORDIC) instead of shipping bytes from an SNK ROM;
 * this reproduces every entry of the sp-s2/sp-e/us BIOS copies exactly. */
static void fill_atan_table(uint8_t *bytes)
{
    static const int32_t atan_step[24] = {
        32768, 19344, 10221, 5188, 2604, 1303, 652, 326, 163, 81, 41, 20,
        10, 5, 3, 1, 1, 0, 0, 0, 0, 0, 0, 0
    };
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) {
            unsigned v;
            if (!x && !y) v = 0x40;
            else if (!y) v = 0;
            else {
                int64_t X = (int64_t)x << 16, Y = (int64_t)y << 16, A = 0;
                for (unsigned i = 0; i < sizeof atan_step / sizeof atan_step[0]; ++i) {
                    int64_t Xo = X, Yo = Y;
                    if (Yo > 0) {
                        X = Xo + (Yo >> i); Y = Yo - (Xo >> i); A += atan_step[i];
                    } else {
                        X = Xo - (Yo >> i); Y = Yo + (Xo >> i); A -= atan_step[i];
                    }
                }
                v = (unsigned)((A * 64 + 32768) >> 16) & 0xff;
            }
            bytes[0x2000 + y * 64 + x] = (uint8_t)v;
        }
}

static void synth_rom(NgRom *rom)
{
    rom->size = 0x20000;
    rom->bytes = calloc(rom->size, 1);
    if (!rom->bytes) return;
    uint8_t *bytes = (uint8_t *)rom->bytes;   /* the machine only reads it back */
    /* 68000 big-endian: write these as bytes, never memcpy a host integer */
    static const uint8_t rts[2] = {0x4e, 0x75}, rte[2] = {0x4e, 0x73};
    for (unsigned i = 0x402; i < 0x544; i += 4)   /* call table: `rts` safety net */
        memcpy(bytes + i, rts, 2);
    /* shared exception stub, clear of the call table ($402-$543) and of the
     * revision byte at $401 that the call table reports */
    memcpy(bytes + 0x600, rte, 2);
    fill_distance_table(bytes);
    fill_sine_table(bytes);
    fill_random_table(bytes + 0x4200);
    fill_atan_table(bytes);                 /* $C02000: arctangent table */
    bytes[0x401] = 2;                       /* BIOS revision the call table reports */
    /* 68000 vectors are 32-bit: the BIOS lives at $00C00000, so a vector is
     * 00 C0 xx xx.  Writing C0 00 xx xx yields $C000_xxxx, whose low 24 bits
     * are $000438: the CPU would leave the BIOS and execute cartridge data. */
    static const uint8_t reset[8] = {0x00, 0x10, 0xf3, 0x00, 0x00, 0xc0, 0x02, 0x04};
    memcpy(bytes + 0, reset, sizeof reset); /* sp=$0010F300, pc=$00C00204 */
    /* exception vectors -> the shared RTE stub; after hand-off the game
     * installs its own vectors through the low-memory window, so these only
     * guard calls made before the game replaces them */
    static const uint8_t vec[4] = {0x00, 0xc0, 0x06, 0x00};
    for (unsigned i = 8; i < 0x60; i += 4) memcpy(bytes + i, vec, 4);
    /* interrupt vectors must hit the HLE entries, not the shared RTE stub:
     * 0x64 IRQ1 (SYSTEM_INT1), 0x68 IRQ2 (SYSTEM_INT2).  The spare vector 0x60
     * and IRQ3..7 go to the RTE stub like every other exception: the image holds
     * no code at the BIOS's own targets. */
    static const uint8_t irqv[8][4] = {
        {0x00, 0xc0, 0x06, 0x00}, {0x00, 0xc0, 0x04, 0x38},
        {0x00, 0xc0, 0x04, 0x3e}, {0x00, 0xc0, 0x06, 0x00},
        {0x00, 0xc0, 0x06, 0x00}, {0x00, 0xc0, 0x06, 0x00},
        {0x00, 0xc0, 0x06, 0x00}, {0x00, 0xc0, 0x06, 0x00},
    };
    for (unsigned i = 0; i < 8; ++i) memcpy(bytes + 0x60 + i * 4, irqv[i], 4);
    memcpy(bytes + 0x17e66, launch_jmp, sizeof launch_jmp);
    build_menu_messages(bytes);
    /* parked title-screen loop (movie sync): bra.s * */
    bytes[0x1ff00] = 0x60; bytes[0x1ff01] = 0xfe;
}

static int arm(NgMachine *m, const NgBiosVariant *v, int replace_rom)
{
    struct NgBiosHle *h = hle_of(m);
    if (h) return 1;   /* already armed */
    h = calloc(1, sizeof *h);
    if (!h) return 0;
    h->v = v ? v : ng_bios_variant(NULL);
    if (!h->v) { free(h); return 0; }
    h->keep_rom = !replace_rom;
    if (replace_rom) {
        synth_rom(&h->synthetic);
        if (!h->synthetic.bytes) { free(h); return 0; }
        const NgRom loaded = ng_bios_hle_current_rom(m);
        copy_random_table((uint8_t *)h->synthetic.bytes + 0x4200, &loaded);
        ng_bios_hle_set_rom(m, h->synthetic);
    }
    h->armed = 1;
    ng_set_bios_hle_state(m, h);
    return 1;
}

int ng_bios_hle_enable(NgMachine *m, const NgBiosVariant *v)
{
    return arm(m, v, 1);
}

/* Arm the service hooks but keep the real BIOS image: the original ROM runs
 * every non-service instruction (boot, menu, hand-off), so a differential run
 * against the same real BIOS isolates the C ports exactly, on every cartridge
 * and every BIOS variant. */
int ng_bios_hle_arm(NgMachine *m, const NgBiosVariant *v)
{
    return arm(m, v, 0);
}

int ng_bios_hle_active(const NgMachine *m)
{
    const struct NgBiosHle *h = hle_of(m);
    return h && h->armed;
}

/* ---------------------------------------------------------------- services */

/* The services below are ports of the real BIOS (sp-s2 family, confirmed the
 * image the loader selects for the "euro" key) at the observable-state level:
 * every machine-visible write is reproduced, and every replaced instruction is
 * charged what the interpreter would have charged it (cycles and executed-
 * instruction count), because the differential check (ng_bios_check) compares
 * whole snapshots including the clocks.  Instruction costs come from the
 * machine's own timing table (m68k_time.h) with the machine's opcodes; the
 * differential run is the ground truth. */

/* Charge one emulated instruction exactly like m68k_execute would. */
static int o_trace(void) { static int f = -1; if (f < 0) f = getenv("NG_HLE_OPS") != NULL; return f; }
#define O(op) do { cycles += m68k_cycles(op); instructions += 1; \
    if (o_trace()) fprintf(stderr, "NGHLEO cyc+%u total=%u op=%04x\n", m68k_cycles(op), cycles, (unsigned)(op)); } while (0)
#define BR(n) do { cycles += (n); instructions += 1; \
    if (o_trace()) fprintf(stderr, "NGHLEO cyc+%u total=%u op=br\n", (unsigned)(n), cycles); } while (0)
#define MOVEM(op, n) do { O(op); cycles += (n) * 8u; } while (0)

/* A BIOS-visible byte write through the board bus (latches, io board).
 * The observer is silenced: the snapshot carries no events. */
static void hle_poke(NgMachine *m, uint32_t address, uint8_t value)
{
    ng_poke(m, address, value);
}

static uint32_t wram_rd32(const NgState *s, unsigned off)
{
    const uint8_t *w = s->wram;
    return (uint32_t)w[off & 0xffff] << 24 | (uint32_t)w[(off + 1) & 0xffff] << 16 |
           (uint32_t)w[(off + 2) & 0xffff] << 8 | w[(off + 3) & 0xffff];
}

static void wram_wr32(NgState *s, unsigned off, uint32_t v)
{
    uint8_t *w = s->wram;
    w[off & 0xffff] = (uint8_t)(v >> 24), w[(off + 1) & 0xffff] = (uint8_t)(v >> 16);
    w[(off + 2) & 0xffff] = (uint8_t)(v >> 8), w[(off + 3) & 0xffff] = (uint8_t)v;
}

/* BCD byte add (abcd with a clear X flag); returns 0x100 on carry. */
static unsigned bcd_add(unsigned a, unsigned b)
{
    unsigned lo = (a & 15) + (b & 15), carry = 0;
    if (lo > 9) { lo += 6; carry = 1; }
    unsigned hi = ((a >> 4) & 15) + ((b >> 4) & 15) + carry;
    carry = 0;
    if (hi > 9) { hi += 6; carry = 1; }
    return (carry ? 0x100u : 0u) | ((hi & 15) << 4) | (lo & 15);
}

static int hle_trace(void)
{
    static int f = -1;
    if (f < 0) f = getenv("NG_HLE_TRACE") != NULL;
    return f;
}

#define TRACE_UNPORTED(...) do { if (hle_trace()) fprintf(stderr, "NGHLE f=%llu: " __VA_ARGS__, \
        (unsigned long long)s->frame); } while (0)

/* MESS_OUT command blocks can live in the cartridge ROM as well as in work
 * RAM (a game queues a pointer to its own fix-layer script), so every byte the
 * drainer reads goes through the machine's memory map, never a raw WRAM
 * index. */
static uint8_t mess_rd8(NgMachine *m, uint32_t a)
{
    a &= 0xffffff;
    uint16_t v = ng_peek16(m, a & ~1u);
    return (a & 1) ? (uint8_t)v : (uint8_t)(v >> 8);
}
static uint16_t mess_rd16(NgMachine *m, uint32_t a)
{
    uint32_t b = a & 0xffffff;
    return (uint16_t)(mess_rd8(m, b) << 8 | mess_rd8(m, b + 1));
}
static uint32_t mess_rd32(NgMachine *m, uint32_t a)
{
    return (uint32_t)mess_rd16(m, a) << 16 | mess_rd16(m, a + 2);
}

/* MESS_OUT ($C1871E): drain the message list rooted at $10FDBE into the fix
 * layer.  The queue holds pointers to command streams (WRAM or cartridge ROM)
 * and the drainer walks them exactly like the real routine. */
static void bios_mess_out(NgMachine *m, unsigned *cp, unsigned *ip)
{
    NgState *s = ng_state(m);
    unsigned cycles = *cp, instructions = *ip;
    uint8_t *w = s->wram;
    O(0x4A39);                          /* tst.b $10FDC2 */
    if (w[0xFDC2]) { BR(10); O(0x4E75); *cp = cycles; *ip = instructions; return; }
    BR(8);     /* bne.s not taken */
    O(0x5239); w[0xFDC2] = 1;           /* addq.b #1,$10FDC2 */
    O(0x23FC); wram_wr32(s, 0xFEC6, 0x0010FECA);   /* move.l #$10FECA,$10FEC6 */
    O(0x41F9);                          /* lea $10FF00,a0 */
    O(0x4DF9);                          /* lea $3C0000,a6 */
    O(0x49EE);                          /* lea 2(a6),a4 */
    uint32_t a0 = 0x10FF00;
    uint32_t d5 = 0, d6 = 0;
    for (;;) {                          /* c18746: cmpa $10FDBE,a0; bcs */
        O(0xB1F9);
        uint32_t cursor = wram_rd32(s, 0xFDBE);
        if (a0 < cursor) BR(10);
        else { BR(8); break; }
        uint32_t a2 = 0, d2 = 0, d4 = 0, d7 = 0;
        int d3 = 0;
        O(0x2258);                      /* movea.l (a0)+,a1 */
        uint32_t a1 = wram_rd32(s, a0 & 0xffff);
        a0 = (a0 + 4) & 0xffffff;
        O(0x2809); d4 = a1;             /* move.l a1,d4 */
        if (d4) { BR(10); }
        else { BR(8); O(0x2248); a1 = a0; }
        for (;;) {
            O(0x1219);                  /* move.b (a1)+,d1 */
            unsigned d1 = mess_rd8(m, a1); a1 = (a1 + 1) & 0xffffff;
            O(0x7000);                  /* moveq #0,d0 */
            O(0x1019);                  /* move.b (a1)+,d0 */
            unsigned d0 = mess_rd8(m, a1); a1 = (a1 + 1) & 0xffffff;
            O(0x0C00);                  /* cmpi.b #$E,d0 */
            if (d0 >= 0xE) { BR(10); goto mess_reset; }
            BR(8);
            O(0xE548); O(0x267B); O(0x4E93);   /* lsl / movea table / jsr (a3) */
            switch (d0) {
            case 0: {                   /* end of block: hijack the return */
                O(0x8884);              /* or.l d4,d4 */
                if (d4) { BR(10); }
                else { BR(8); O(0x2049); a0 = a1; }
                O(0x2EBC);              /* move.l #$C18746,(a7) */
                O(0x4E75);
                goto block_done;
            }
            case 1:                     /* VRAM address high + low */
                O(0x4841); O(0x2A01);
                d5 = (d1 << 16) & 0xffff0000;
                O(0x3A19);
                d5 |= mess_rd16(m, a1);
                a1 = (a1 + 2) & 0xffffff;
                O(0x4E75);
                break;
            case 2:                     /* VRAM address increment (ext.w d1 -> $3C0004) */
                O(0x4881);
                O(0x3941); ng_bios_hle_video_write(m, 4, (uint16_t)(int16_t)(int8_t)(d1 & 0xff));
                O(0x4E75);
                break;
            case 3:                     /* VRAM address = word */
                O(0x3C19);
                d6 = mess_rd16(m, a1);
                a1 = (a1 + 2) & 0xffffff;
                O(0x3C86); ng_bios_hle_video_write(m, 0, (uint16_t)d6);
                O(0x4E75);
                break;
            case 5:                     /* VRAM address += word */
                O(0xDC59);
                d6 = (d6 + mess_rd16(m, a1)) & 0xffff;
                a1 = (a1 + 2) & 0xffffff;
                O(0x3C86); ng_bios_hle_video_write(m, 0, (uint16_t)d6);
                O(0x4E75);
                break;
            case 12:                    /* repeat one word d1 times */
                O(0x3019);
                d0 = mess_rd16(m, a1);
                a1 = (a1 + 2) & 0xffffff;
                do {
                    O(0x3880); ng_bios_hle_video_write(m, 2, (uint16_t)d0);
                    O(0x5301); d1 = (d1 - 1) & 0xff;
                    if (d1) BR(10); else BR(8);
                } while (d1);
                O(0x4E75);
                break;
            case 13:                    /* incrementing word fill */
                O(0x3019);
                d0 = mess_rd16(m, a1);
                a1 = (a1 + 2) & 0xffffff;
                do {
                    O(0x3880); ng_bios_hle_video_write(m, 2, (uint16_t)d0);
                    O(0x5200); d0 = (d0 & 0xff00) | ((d0 + 1) & 0xff);
                    O(0x5301); d1 = (d1 - 1) & 0xff;
                    if (d1) BR(10); else BR(8);
                } while (d1);
                O(0x4E75);
                break;
            case 10:                    /* push block pointer */
                O(0x2019); d0 = mess_rd32(m, a1); a1 = (a1 + 4) & 0xffffff;
                O(0x2679);
                { uint32_t a3 = wram_rd32(s, 0xFEC6);
                  O(0x26C9); wram_wr32(s, a3 & 0xffff, a1); a3 = (a3 + 4) & 0xffffff;
                  O(0x23CB); wram_wr32(s, 0xFEC6, a3); }
                O(0x2240); a1 = d0;
                O(0x4E75);
                break;
            case 11:                    /* pop block pointer */
                O(0x2679);
                { uint32_t a3 = wram_rd32(s, 0xFEC6);
                  O(0x2263); a1 = wram_rd32(s, (a3 - 4) & 0xffffff);
                  O(0x23CB); wram_wr32(s, 0xFEC6, a3); }
                O(0x4E75);
                break;
            case 4:  case 7:
            case 6: {                   /* fill from pointer/inline/current a2 */
                if (d0 == 4) {
                    O(0x2459); a2 = mess_rd32(m, a1); a1 = (a1 + 4) & 0xffffff;
                    O(0x7601); d3 = 1;
                } else if (d0 == 7) {
                    O(0x2449); a2 = a1;
                    O(0x7600); d3 = 0;
                }
                if (d0 == 7) O(0x6004);     /* bra into the fill body */
                if (d0 != 6) O(0x6100);     /* bsr into the fill body */
                do {
                    O(0x0805);              /* btst #$11,d5 */
                    if (d5 & 0x20000) {
                        BR(10); O(0x3E05); d7 = d5 & 0xffff;  /* move.w d5,d7 */
                        O(0x0805);
                        if (d5 & 0x10000) {
                            BR(10);
                            do {
                                O(0x389A);
                                unsigned v = mess_rd16(m, a2);
                                a2 = (a2 + 2) & 0xffffff;
                                ng_bios_hle_video_write(m, 2, (uint16_t)v);
                                O(0x5347); d7 = (d7 - 1) & 0xffff;
                                if (d7) BR(10); else BR(8);
                            } while (d7);
                        } else {
                            BR(8);
                            for (;;) {
                                O(0x341A);
                                unsigned v = mess_rd16(m, a2);
                                a2 = (a2 + 2) & 0xffffff;
                                O(0xBA42);
                                if (v == (d5 & 0xffff)) { BR(10); break; }
                                BR(8); O(0x3882); ng_bios_hle_video_write(m, 2, (uint16_t)v);
                                O(0x60F6); BR(10);
                            }
                        }
                    } else {
                        BR(8); O(0x3405); d2 = d5 & 0xffff;
                        O(0x1E05); d7 = d5 & 0xff;
                        O(0x0805);
                        if (d5 & 0x10000) {
                            BR(10);
                            do {
                                O(0x141A);
                                unsigned v = mess_rd8(m, a2); a2 = (a2 + 1) & 0xffffff;
                                /* move.b (a2)+,d2 keeps d2's upper bits (68k MOVE.B):
                                 * the word written is (d5&0xff00)|byte, not the byte */
                                O(0x3882); ng_bios_hle_video_write(m, 2, (uint16_t)((d5 & 0xff00) | v));
                                O(0x5307); d7 = (d7 - 1) & 0xff;
                                if (d7) BR(10); else BR(8);
                            } while (d7);
                        } else {
                            BR(8);
                            for (;;) {
                                O(0x141A);
                                unsigned v = mess_rd8(m, a2); a2 = (a2 + 1) & 0xffffff;
                                O(0xBE02);
                                if (v == (d7 & 0xff)) { BR(10); break; }
                                BR(8); O(0x3882); ng_bios_hle_video_write(m, 2, (uint16_t)((d5 & 0xff00) | v));
                                O(0x60F6); BR(10);
                            }
                        }
                    }
                    O(0x4E75);
                } while (0);
                if (d0 == 6) break;
                O(0x8603);              /* or.b d3,d3 */
                if (d3) { BR(10); }
                else { BR(8); O(0x200A); O(0x5280); O(0x0240); a1 = (a2 + 1) & 0xfffffe; }
                O(0x4E75);
                break;
            }
            default:
                TRACE_UNPORTED("MESS_OUT command %u not emulated\n", d0);
                break;
            }
            O(0x60EA);                  /* bra back to the command loop */
        }
    block_done:
        ;                               /* end-of-block rts lands on c18746 */
    }
mess_reset:
    O(0x23FC); wram_wr32(s, 0xFDBE, 0x0010FF00);
    O(0x4239); w[0xFDC2] = 0;
    O(0x4E75);
    *cp = cycles; *ip = instructions;
}

static uint16_t hle_peek16_at(NgMachine *m, uint32_t a, uint64_t cycle)
{
    NgState *s = ng_state(m);
    uint64_t save = s->cycle;
    s->cycle = cycle;
    uint16_t v = ng_peek16(m, a);
    s->cycle = save;
    return v;
}

/* Input reader ($C126B4).  The BIOS's backup-RAM block lives at $D00000
 * (s->sram); writes are only committed while the board latch $3A001D has set
 * sys bit 0x40, exactly like the real write path. */
static void bios_input_read(NgMachine *m, unsigned *cp, unsigned *ip)
{
    NgState *s = ng_state(m);
    unsigned cycles = *cp, instructions = *ip;
    uint8_t *w = s->wram, *k = s->sram;
    unsigned request = w[0xFD81];
    if (hle_trace()) fprintf(stderr, "NGHLEC f=%llu input enter bcd=%02x thr38=%02x thr39=%02x fd82=%02x\n", (unsigned long long)s->frame, k[0x1C], k[0x38], k[0x39], w[0xFD82]);
    O(0x4A2D);                          /* tst.b $10FD82 */
    if (!w[0xFD82]) {
        BR(8); O(0x4E75);
        *cp = cycles; *ip = instructions;
        return;
    }
    BR(10);    /* bne.s taken */
    O(0x0C2D);                          /* cmpi.b #1,$10FD81 (dead) */
    O(0x6026);                          /* bra.s $126EA */
    O(0x4A2D);                          /* tst.b $10FEBB */
    if (w[0xFEBB]) { BR(10); }
    else {
        BR(8);
        O(0x13FC); hle_poke(m, 0x380031, 0xff);   /* move.b #$FF,$380031 */
    }
    O(0x4A2D);                          /* tst.b $10FD81 */
    if (!request) { BR(10); }   /* beq.s $12732 */
    else {
        BR(8);
        O(0x0839);                      /* btst #4,$D00038 */
        if (!(k[0x38] & 0x10)) {
            BR(8);
            /* $C12A18: card/start check, called when the start bit is clear */
            O(0x4EBA);                  /* jsr $12A18 */
            O(0x0C2D);                  /* cmpi.b #1,$10FD81 */
            if (request == 1) { BR(10); }
            else {
                BR(8);
                O(0x0C2D);              /* cmpi.b #1,$10FDAF */
                if (w[0xFDAF] == 1) { BR(8); }   /* bne.s $C12A34 not taken */
                else { BR(10); goto input_12a34; }
            }
            O(0x1039);                  /* move.b $380000,d0 */
            unsigned sys = ng_peek16(m, 0x380000) & 0xff;
            O(0x0200);                  /* andi.b #$30,d0 */
            if (!(sys & 0x30)) {
                BR(10);
                /* $C12A36: btst #1,$10FDDD; beq back to rts */
                O(0x082D);
                if (!(w[0xFDDD] & 0x02)) { BR(10); }
                else { BR(8); TRACE_UNPORTED("card boot $C12A18 tail\n"); }
            } else BR(8);
        input_12a34:
            O(0x4E75);                  /* rts */
            /* $C1270C: sample the DIP byte and skip the SR wait when bit 7
             * is already set (the deterministic boot case) */
            O(0x1039);                  /* move.b $300001,d0 */
            unsigned dip = ng_peek16(m, 0x300001) & 0xff;
            O(0x0200);                  /* andi.b #$80,d0 */
            if (dip & 0x80) { BR(10); }
            else { BR(8); TRACE_UNPORTED("DIP bit 7 wait loop $C12718\n"); }
        } else BR(10);
    }
    O(0x13C0); hle_poke(m, 0x3A001D, 0);   /* move.b d0,$3A001D: SRAM window on */
    O(0x49F9);                          /* lea $D08000,a4 */
    O(0x1039);                          /* move.b $300081,d0 */
    unsigned p2 = ~(uint8_t)ng_peek16(m, 0x300081) & 0xff;
    O(0x4600);                          /* not.b d0 */
    O(0x122D);                          /* move.b $10FEDE,d1 */
    unsigned prev = w[0xFEDE];
    O(0x1B40); w[0xFEDE] = (uint8_t)p2; /* move.b d0,$10FEDE */
    unsigned p2_change = ((prev ^ p2) & p2) & 0xff;
    O(0xB101);                          /* eor.b d0,d1 */
    O(0xC200);                          /* and.b d0,d1 */
    O(0x1B41); w[0xFEDF] = (uint8_t)p2_change;   /* move.b d1,$10FEDF */
    O(0x4A2D);                          /* tst.b $10FD81 */
    if (!request) { BR(10); }   /* beq.s $12768 */
    else {
        BR(8); /* beq.s not taken */
        O(0x0801);                      /* btst #7,d1 */
        if (!(p2_change & 0x80)) {
            BR(10);                     /* beq.s $12768 taken */
        } else {
            BR(8);
            TRACE_UNPORTED("P2 change hook $C18F74\n");
        }
    }
    /* The coin/RTC port reads a free-running pulse level; the real CPU
     * samples it at the start of `move.b $320001,d0`.  The whole service is
     * charged at once, so shift the clock to this instruction's offset. */
    unsigned coin = ~(uint8_t)hle_peek16_at(m, 0x320001, s->cycle + cycles) & 0xff;
    if (hle_trace()) fprintf(stderr, "NGHLEC f=%llu coin=%02x req=%u p2=%02x credits=%02x\n", (unsigned long long)s->frame, coin, request, p2, k[0x34]);
    O(0x1039);                          /* move.b $320001,d0 */
    O(0x4600);                          /* not.b d0 */
    O(0x142C); unsigned cur2 = k[0x20]; /* move.b $D00020,d2 */
    O(0x122C); unsigned cur1 = k[0x21]; /* move.b $D00021,d1 */
    O(0x1941); k[0x20] = (uint8_t)cur1; /* move.b d1,$D00020 */
    O(0x1940); k[0x21] = (uint8_t)coin; /* move.b d0,$D00021 */
    unsigned d2 = (uint8_t)(cur2 | cur1);
    O(0x8401);                          /* or.b d1,d2 */
    O(0x4602); d2 = (uint8_t)~d2;       /* not.b d2 */
    unsigned d1 = (uint8_t)((cur1 ^ coin) & coin);
    O(0xB101);                          /* eor.b d0,d1 */
    O(0xC200);                          /* and.b d0,d1 */
    O(0x1941); k[0x22] = (uint8_t)d1;   /* move.b d1,$D00022 */
    O(0xC400); d2 = (uint8_t)(coin & d2);   /* and.b d0,d2 */
    O(0x7E00);                          /* moveq #0,d7 */
    /* US v2 walks the two status and balance bytes independently. */
    int us_v2 = !strcmp(hle_of(m)->v->name, "us-v2");
    unsigned any_button = 0;
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (!pass) {
            O(0x7601);                  /* moveq #1,d3 */
            O(0x7800);                  /* moveq #0,d4 */
            if (us_v2) O(0x7C00);
            O(0x3A3C);
            if (us_v2) {
                O(0x41ED);              /* lea $10FDBA,a0 */
                O(0x43EC);              /* lea $D00034,a1 */
            } else {
                O(0x246C);
                O(0x226C);
            }
            O(0x4DEC);
            O(0x47EC);
        } else {
            if (us_v2) { O(0x5289); O(0x5288); }
            O(0x7801);
            if (us_v2) O(0x7C01);
            O(0x7A08);
            O(0x7602);
            if (us_v2) O(0x47EC);
            else O(0x548B);
        }
        O(0x4EBA);                      /* jsr $128A6 */
        unsigned mask = d2 & (pass ? 2u : 1u);
        O(0xC602);                      /* and.b d2,d3 */
        if (!mask) {
            BR(10);
            if (us_v2) goto check_balance;
            O(0x4E75);
            continue;
        }
        BR(8); /* beq.s not taken */
        any_button = 1;
        O(0x7E01);                      /* moveq #1,d7 */
        O(0xDF36); (void)0;             /* add.b d7,0(a6,d4.w) */
        k[0x24 + pass]++;
        O(0xDF36);                      /* add.b d7,8(a6,d4.w) */
        k[0x2C + pass]++;
        O(0x4A2D);                      /* tst.b $10FEBC */
        if (!w[0xFEBC]) {
            BR(8);
            unsigned off = pass ? 8u : 4u;
            for (unsigned index = 0; index < 2; ++index) {
                unsigned base = (us_v2 ? 0x112 : 0x12) + 4 * index;
                if (us_v2) O(0x246C);
                uint32_t addr = (uint32_t)k[base] << 24 | (uint32_t)k[base + 1] << 16 |
                                (uint32_t)k[base + 2] << 8 | k[base + 3];
                if (addr) {
                    ng_poke(m, (addr + off) & 0xffffff, 1);
                    ng_poke(m, (addr + off) & 0xffffff, 0);
                }
                O(us_v2 || !index ? 0xDFB2 : 0xDFB1);
            }
        } else BR(10);
    check_balance:
        if (us_v2) {
            /* $C1289C also runs without a pulse. Status 2 selects the
             * alternate tariff, and BRA at $C128C2 retries the remainder. */
            unsigned rate = 0x3A;
            O(0x0C10);
            if (w[0xFDBA + pass] == 2) { BR(8); O(0x588B); rate += 4; }
            else BR(10);
            uint8_t *count = k + 0x24 + pass, *balance = k + 0x34 + pass;
            for (;;) {
                O(0x1036); O(0x9013);
                if (!k[rate] || *count < k[rate]) { BR(10); break; }
                BR(8);
                O(0x1D80); *count -= k[rate];
                O(0x9000); O(0x102B); O(0x1211); O(0xC101);
                unsigned credits = bcd_add(k[rate + 1], *balance);
                if (credits & 0x100) { BR(8); O(0x103C); credits = 0x99; }
                else BR(10);
                O(0x1280); *balance = (uint8_t)credits;
                O(0x60E0);
            }
            O(0x4E75);
            continue;
        }
        unsigned counter = k[0x24 + pass];
        O(0x1036);                      /* move.b 0(a6,d4.w),d0 */
        /* a3 walks $D0003A: (a3)=pulses per coin, 1(a3)=credits per
         * coin in BCD.  The sound-latch countdown reuses $D00038/$D00039,
         * which is why reading those here looked plausible but made every
         * coin wait for the sound timer and add the latch index as credit. */
        unsigned threshold = k[0x3A + 2 * pass];
        O(0x9013);                      /* sub.b (a3),d0 */
        if (counter < threshold) { BR(10); O(0x4E75); continue; }
        BR(8); /* bcs.s not taken */
        O(0x1D80); k[0x24 + pass] = (uint8_t)(counter - threshold);   /* move.b d0,0(a6,d4) */
        O(0x9000);                      /* sub.b d0,d0 */
        O(0x102B);                      /* move.b 1(a3),d0 */
        O(0x122C);                      /* move.b $D0001C,d1 */
        O(0xC101);                      /* abcd d1,d0 */
        unsigned sum = bcd_add(k[0x3B + 2 * pass], k[0x1C]);
        if (hle_trace()) fprintf(stderr, "NGHLEC counter pass=%u thr=%02x bcd_in=%02x sum=%03x\n", pass, k[0x3A + 2 * pass], k[0x1C], sum);
        if (sum & 0x100) { BR(8); O(0x103C); }   /* bcs + move #$99 */
        else { BR(10); }
        k[0x1C] = (uint8_t)(sum & 0x100 ? 0x99 : sum);
        O(0x1940); k[0x1C] = (uint8_t)(sum & 0x100 ? 0x99 : sum);   /* move.b d0,$D0001C */
        O(0x4E75);                      /* rts */
    }
    /* $C128E6: coin inserted (bit 2 of the change byte) */
    O(0x4EBA);                          /* jsr $128E6 */
    O(0x082C);                          /* btst #2,$D00022 */
    if (d1 & 4) {
        BR(8);
        unsigned off = 12;
        uint32_t a2 = (uint32_t)k[0x12] << 24 | k[0x13] << 16 | k[0x14] << 8 | k[0x15];
        uint32_t a1 = (uint32_t)k[0x16] << 24 | k[0x17] << 16 | k[0x18] << 8 | k[0x19];
        if (a2) { ng_poke(m, (a2 + off) & 0xffffff, 1); ng_poke(m, (a2 + off) & 0xffffff, 0); }
        if (a1) { ng_poke(m, (a1 + off) & 0xffffff, 1); ng_poke(m, (a1 + off) & 0xffffff, 0); }
        O(0xDFAA); O(0xDFA9);           /* add.l d7,12(a2) / 12(a1) */
        O(0x9000);                      /* sub.b d0,d0 */
        O(0x102C);                      /* move.b $D0001C,d0 */
        O(0xC107);                      /* abcd d7,d0 */
        unsigned sum = bcd_add(1, k[0x1C]);
        if (sum & 0x100) { BR(8); O(0x103C); }
        else { BR(10); }
        O(0x1940); k[0x1C] = (uint8_t)(sum & 0x100 ? 0x99 : sum);
    } else { BR(10); }
    /* $C12910: shared rts of the coin-inserted check */
    O(0x4E75);
    /* d7 set by the counter passes -> countdown refresh */
    O(0x4A07);                          /* tst.b d7 */
    if (any_button) {
        BR(8); /* beq.s not taken */
        O(0x3B6C);                      /* move.w $D00044,$10FDDA */
        w[0xFDDA] = k[0x44], w[0xFDDB] = k[0x45];
        O(0x522D); w[0xFEE2]++;         /* addq.b #1,$10FEE2 */
    } else BR(10);
    /* $C129D4 demo timeout */
    O(0x4EBA);                          /* jsr $129D4 */
    {
        O(0x4A2D);                      /* tst.b $10FEE1 */
        if (w[0xFEE1]) { BR(10); O(0x4E75); }
        else {
            BR(12);   /* bne.w not taken */
            O(0x0C2D);                  /* cmpi.b #2,$10FD81 */
            if (request < 2) { BR(10); O(0x4E75); }
            else {
                BR(12);   /* bcs.w not taken */
                O(0x4A2D);              /* tst.b $10FEDB */
                if (w[0xFEDB]) { BR(10); O(0x4E75); }
                else {
                    BR(8);
                    O(0x4A2D);          /* tst.b $10FEE2 */
                    if (!w[0xFEE2]) { BR(10); O(0x4E75); }
                    else {
                        BR(8);
                        O(0x532D); w[0xFEE2]--;   /* subq.b #1,$10FEE2 */
                        O(0x4A2D);              /* tst.b $10FE8D */
                        if (!w[0xFE8D]) {
                            BR(10);
                            O(0x4EB8);          /* jsr $134.w: registered callback */
                            /* $000134 holds the cart's callback stub.  It is not
                             * the same stub in every game: Metal Slug jumps to
                             * `move.b #1,$10007A` (demo timeout flag) while Top
                             * Hunter jumps to `addq.w #1,$100076` (demo counter).
                             * Decode the cart's own vector and long target so the
                             * HLE applies the game's effect, never one game's
                             * bytes to another. */
                            uint16_t vec = ng_peek16(m, 0x134);
                            if (vec == 0x4EF9) {    /* jmp abs.l */
                                uint32_t cb = ((uint32_t)ng_peek16(m, 0x136) << 16) |
                                              ng_peek16(m, 0x138);
                                uint16_t cop = ng_peek16(m, cb);
                                O(0x4EF9);
                                if (cop == 0x13FC) {   /* move.b #imm,abs.l */
                                    unsigned imm = ng_peek16(m, cb + 2) & 0xff;
                                    uint32_t a = ((uint32_t)ng_peek16(m, cb + 4) << 16) |
                                                 ng_peek16(m, cb + 6);
                                    O(0x13FC);
                                    if (a >= 0x100000 && a < 0x110000)
                                        w[a & 0xffff] = (uint8_t)imm;
                                    else hle_poke(m, a, (uint8_t)imm);
                                    if (ng_peek16(m, cb + 8) == 0x4E75) O(0x4E75);
                                    else TRACE_UNPORTED("demo stub tail at %06x\n", cb + 8);
                                } else if (cop == 0x5279) { /* addq.w #n,abs.l */
                                    unsigned n = (cop >> 9) & 7u;
                                    if (!n) n = 8;
                                    uint32_t a = ((uint32_t)ng_peek16(m, cb + 2) << 16) |
                                                 ng_peek16(m, cb + 4);
                                    O(0x5279);
                                    if (a >= 0x100000 && a < 0x110000) {
                                        unsigned o = a & 0xffff;
                                        unsigned v = (((unsigned)w[o] << 8) |
                                                      w[(o + 1) & 0xffff]) + n;
                                        w[o] = (uint8_t)(v >> 8);
                                        w[(o + 1) & 0xffff] = (uint8_t)v;
                                    }
                                    if (ng_peek16(m, cb + 6) == 0x4E75) O(0x4E75);
                                    else TRACE_UNPORTED("demo stub tail at %06x\n", cb + 6);
                                } else {
                                    TRACE_UNPORTED("demo stub opcode %04x at %06x\n", cop, cb);
                                }
                            } else {
                                TRACE_UNPORTED("demo callback vector %04x\n", vec);
                            }
                            O(0x49F9);          /* lea $D08000,a4 */
                            O(0x4BF9);          /* lea $10F300,a5 */
                        } else {
                            BR(8);
                            O(0x13FC); hle_poke(m, 0x320000, 0x7f);
                            O(0x6000);          /* bra.s $C12A16 */
                        }
                        O(0x4E75);
                    }
                }
            }
        }
    }
    /* sound-latch countdown block (a4 = $D08000: -$7FC8(a4) = $D00038,
     * -$7FD4(a4) = $D0002C) */
    O(0x4A2D);                          /* tst.b $10FEBC */
    if (w[0xFEBC]) { BR(10); }
    else {
        BR(12);   /* bne.w not taken */
        unsigned timer = k[0x38];
        O(0x102C);                      /* move.b $D00038,d0 */
        if (timer) {
            BR(12);   /* beq.w not taken */
            O(0x41F9);                  /* lea $380061,a0 */
            O(0x7200);                  /* moveq #0,d1 */
            O(0x122C);                  /* move.b $D00039,d1 */
            unsigned idx = k[0x39];
            O(0xD241);                  /* add.w d1,d1 */
            O(0x5300);                  /* subq.b #1,d0 */
            timer = (uint8_t)(timer - 1);
            O(0x1940); k[0x38] = (uint8_t)timer;
            O(0x0200);                  /* andi.b #$10,d0 */
            if (timer & 0x10) { BR(8); O(0x41F9); }   /* beq + lea $3800E1 */
            else BR(10);
            uint32_t addr = (timer & 0x10) ? 0x3800E1u : 0x380061u;
            O(0x1180);                  /* move.b d0,0(a0,d1.w) */
            hle_poke(m, addr + 2u * idx, (uint8_t)(timer & 0x10));
            O(0x6000);                  /* bra.w $1282A */
        } else {
            BR(10);   /* beq.w taken */
            O(0x7E00);                  /* moveq #0,d7 */
            O(0x4DEC);                  /* lea $D0002C,a6 */
            unsigned d7 = 0;
            for (;;) {
                O(0x4A36);              /* tst.b 0(a6,d7.w) */
                if (k[0x2C + d7]) {
                    BR(8);   /* beq.s not taken */
                    O(0x5336);          /* subq.b #1,0(a6,d7.w) */
                    k[0x2C + d7]--;
                    O(0x1947); k[0x39] = (uint8_t)d7;   /* move.b d7,$D00039 */
                    O(0x197C); k[0x38] = 0x1F;          /* move.b #$1F,$D00038 */
                    O(0x6008);          /* bra.s */
                    break;
                }
                BR(10);   /* beq.s taken */
                O(0x5207);              /* addq.b #1,d7 */
                O(0x0C07);              /* cmpi.b #2,d7 */
                if (d7 == 1) { BR(8); break; }   /* bne.s not taken */
                BR(10);   /* bne.s taken */
                d7 = 1;
            }
        }
    }
    /* $C12860: the 60-frame clock chain (a4 = $D08000, -$7FA3(a4) = $D0005D) */
    O(0x4EBA);                          /* jsr $12860 */
    {
        unsigned tick = (uint8_t)(k[0x5D] - 1);
        O(0x532C); k[0x5D] = (uint8_t)tick;   /* subq.b #1,$D0005D */
        if (tick) { BR(10); }   /* bne.w taken */
        else {
            BR(12);
            O(0x197C); k[0x5D] = 0x3C;  /* move.b #$3C,$D0005D */
            O(0x522C); k[0x5C]++;       /* addq.b #1,$D0005C */
            O(0x0C2C);                  /* cmpi.b #$3C,$D0005C */
            if (k[0x5C] < 0x3C) { BR(10); }
            else {
                BR(12);   /* bcs.w not taken */
                O(0x422C); k[0x5C] = 0; /* clr.b */
                O(0x522C); k[0x5B]++;   /* addq.b #1,$D0005B */
                O(0x0C2C);              /* cmpi.b #$3C,$D0005B */
                if (k[0x5B] < 0x3C) { BR(10); }
                else {
                    BR(12);
                    O(0x422C); k[0x5B] = 0;
                    O(0x582C); k[0x5A] = (uint8_t)(k[0x5A] + 4);   /* addq.b #4,$D0005A */
                    O(0x0C2C);          /* cmpi.b #$60,$D0005A */
                    if (k[0x5A] < 0x60) { BR(10); }
                    else {
                        BR(12);
                        O(0x422C); k[0x5A] = 0;
                    }
                }
            }
        }
        O(0x4E75);                      /* rts */
    }
    /* coin-counter output latch */
    O(0x4A2D);                          /* tst.b $10FEBB */
    if (w[0xFEBB]) { BR(10); }
    else {
        BR(8);
        unsigned bcd = k[0x34];
        O(0x102C);                      /* move.b $D00034,d0 (a4=$D08000, -$7FCC(a4)) */
        O(0x123C);                      /* move.b #$EF,d1 */
        unsigned latch = 0xEF;
        if (hle_trace()) fprintf(stderr, "NGHLEC f=%llu latch bcd=%02x d1=%02x d2=%02x k24=%02x k2c=%02x\n",
                                 (unsigned long long)s->frame, bcd, d1, d2, k[0x24], k[0x2C]);
        O(0x082D);                      /* btst #0,$10FE8B */
        if (w[0xFE8B] & 1) {
            BR(8);   /* beq.s not taken */
            O(0x102C);                  /* move.b $D00035,d0 (-$7FCB(a4)) */
            bcd = k[0x35];
            O(0x123C);                  /* move.b #$DF,d1 */
            latch = 0xDF;
        } else { BR(10); }
        O(0x4600);                      /* not.b d0 */
        O(0x13C0); hle_poke(m, 0x380041, (uint8_t)~bcd);
        O(0x4EBA);                      /* jsr $121C6 */
        {
            O(0x4A39);                  /* tst.b $10FEBF */
            if (w[0xFEBF]) { BR(10); }
            else {
                BR(8);
                O(0x13C0); hle_poke(m, 0x3A000D, 0);   /* SRAM window off */
            }
            O(0x4E75);
        }
        O(0x13C1); hle_poke(m, 0x380031, (uint8_t)latch);
    }
    O(0x4E75);                          /* rts */
    *cp = cycles; *ip = instructions;
}

/* Slot-record update ($C1866C): cur = ~raw. */
static void door_record_update(uint8_t *rec, unsigned cur, unsigned *cp, unsigned *ip)
{
    unsigned cycles = *cp, instructions = *ip;
    O(0x4600);                          /* not.b d0 */
    O(0x1228);                          /* move.b 2(a0),d1 */
    unsigned d1 = rec[2];
    O(0xB200);                          /* cmp.b d0,d1 */
    if (d1 != cur) {
        BR(10);   /* bne.s taken */
        O(0x117C); rec[5] = 0x10;       /* move.b #$10,5(a0) */
        O(0x1140); rec[4] = (uint8_t)cur;   /* move.b d0,4(a0) */
        O(0x6004);                      /* bra.s $18694 */
    } else {
        BR(8); /* bne.s not taken */
        O(0x5328);                      /* subq.b #1,5(a0) */
        unsigned t = (uint8_t)(rec[5] - 1);
        if ((int8_t)t >= 0) { BR(10);   /* bpl.s taken */
            O(0x4228); rec[4] = 0;      /* clr.b 4(a0) */
            rec[5] = (uint8_t)t;
        } else { BR(8);   /* bpl.s not taken */
            O(0x117C); rec[5] = 8;      /* move.b #$8,5(a0) */
            O(0x6006);                  /* bra.s $1868A */
            O(0x1140); rec[4] = (uint8_t)cur;
            O(0x6004);                  /* bra.s $18694 */
        }
    }
    O(0x1141); rec[1] = d1;             /* move.b d1,1(a0) */
    O(0x1140); rec[2] = (uint8_t)cur;
    O(0xB101);                          /* eor.b d0,d1 */
    O(0xC200);                          /* and.b d0,d1 */
    O(0x1141); rec[3] = (uint8_t)((d1 ^ cur) & cur);
    O(0x4E75);                          /* rts */
    *cp = cycles; *ip = instructions;
}

/* Coin-door reader ($C1850E): the $380001 mux (write $12, read, write $1B,
 * read), the slot records at $10FD94+ and the $10FEDC/$10FDAD group. */
static void bios_coin_door(NgMachine *m, unsigned *cp, unsigned *ip)
{
    NgState *s = ng_state(m);
    unsigned cycles = *cp, instructions = *ip;
    uint8_t *w = s->wram, *k = s->sram;
    O(0x4BF9);                          /* lea $10F300,a5 */
    O(0x41ED);                          /* lea 2708(a5),a0 */
    O(0x45F9);                          /* lea $380001,a2 */
    O(0x7200);                          /* moveq #0,d1 */
    O(0x14BC); hle_poke(m, 0x380001, 0x12);   /* move.b #$12,(a2) */
    O(0x61CE);                          /* bsr $184F4 */
    {
        O(0x6100);                      /* bsr $18500 */
        O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71);
        O(0x4E75);                      /* rts */
        O(0x6100); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E75);
        O(0x6100); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E75);
        O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E75);   /* rts */
    }
    O(0x1239);                          /* move.b $380000,d1 */
    unsigned b1 = (uint8_t)(ng_peek16(m, 0x380000) >> 8);
    O(0x1A39);                          /* move.b $340000,d5 */
    (void)ng_peek16(m, 0x340000);
    O(0x4845);                          /* swap d5 */
    O(0x1A39);                          /* move.b $300000,d5 */
    unsigned p1a = (uint8_t)(ng_peek16(m, 0x300000) >> 8);
    O(0xE909);                          /* lsl.b #4,d1 */
    b1 = (uint8_t)(b1 << 4);
    O(0x14BC); hle_poke(m, 0x380001, 0x1B);   /* move.b #$1B,(a2) */
    O(0x61B2);                          /* bsr $184F4 */
    {
        O(0x6100);
        O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E75);
        O(0x6100); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E75);
        O(0x6100); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E75);
        O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E71); O(0x4E75);
    }
    O(0x1439);                          /* move.b $380000,d2 */
    unsigned b2 = (uint8_t)(ng_peek16(m, 0x380000) >> 8);
    O(0x1839);                          /* move.b $340000,d4 */
    unsigned p2b = (uint8_t)(ng_peek16(m, 0x340000) >> 8);
    O(0x4844);                          /* swap d4 */
    O(0x1839);                          /* move.b $300000,d4 */
    unsigned p1b = (uint8_t)(ng_peek16(m, 0x300000) >> 8);
    O(0x0202);                          /* andi.b #$F,d2 */
    unsigned d2 = (uint8_t)((b2 & 0x0F) | b1);
    O(0x8401);                          /* or.b d1,d2 */
    O(0x4602);                          /* not.b d2 */
    d2 = (uint8_t)~d2;
    O(0x1639);                          /* move.b $10FEDC,d3 */
    unsigned prev = w[0xFEDC];
    O(0xB503);                          /* eor.b d2,d3 */
    unsigned d3 = (uint8_t)((prev ^ d2) & d2);
    O(0xC602);                          /* and.b d2,d3 */
    /* device-type checks ($186DA adjust: only for record type 3) */
    O(0x0C2D);                          /* cmpi.b #$3,$10FD94 */
    if (w[0xFD94] == 3) {
        BR(10);
        TRACE_UNPORTED("$C186DA device adjust\n");
    } else {
        BR(8);
        O(0x0C2D);                      /* cmpi.b #$3,$10FD9A */
        if (w[0xFD9A] != 3) { BR(10); }   /* bne.s taken */
        else { BR(8);
            TRACE_UNPORTED("$C186DA device adjust\n"); }
    }
    /* $C18656 pass 1: slot $10FD94 with ~p1 (d4 low byte), d7 = $CF */
    O(0x1E3C);                          /* move.b #$CF,d7 */
    O(0x4EBA);                          /* jsr $18656 */
    {
        O(0x0C10);                      /* cmpi.b #3,(a0) */
        if (w[0xFD94] == 3) { BR(10);
            TRACE_UNPORTED("door slot type 3 path\n"); }
        else {
            BR(8);
            O(0x1004);                  /* move.b d4,d0 */
            O(0x4EBA);                  /* jsr $1866C */
            door_record_update(w + 0xFD94, (uint8_t)~p1b, &cycles, &instructions);
            O(0x41E8);                  /* lea 12(a0),a0 */
            O(0x4A10);                  /* tst.b (a0) */
            if (!w[0xFDA0]) {           /* beq.s $186A6 */
                BR(10);
                O(0x4228); w[0xFDA1] = 0;   /* clr.b 1(a0) */
                O(0x42A8); w[0xFDA2] = w[0xFDA3] = w[0xFDA4] = w[0xFDA5] = 0;   /* clr.l 2(a0) */
                O(0xC407); d2 &= 0xCF;  /* and.b d7,d2 */
                O(0xC607); d3 &= 0xCF;  /* and.b d7,d3 */
                O(0x4E75);              /* rts */
            } else {
                BR(8);
                TRACE_UNPORTED("coin-door second record path\n");
                O(0x1005);              /* move.b d5,d0 */
                O(0x4EBA);              /* jsr $1866C */
                door_record_update(w + 0xFDA0, 0xff, &cycles, &instructions);
                O(0x4E75);
            }
        }
    }
    /* swap d4/d5/d6, then pass 2: slot $10FD9A, d7 = $3F */
    O(0x4844); O(0x4845); O(0x4846);    /* swap x3 */
    O(0x41ED);                          /* lea 2714(a5),a0: slot $10FD9A */
    O(0x1E3C);                          /* move.b #$3F,d7 */
    O(0x4EBA);                          /* jsr $18656 */
    {
        O(0x0C10);
        if (w[0xFD9A] == 3) { BR(10);
            TRACE_UNPORTED("door slot type 3 path\n"); }
        else {
            BR(8);
            O(0x1004);                  /* move.b d4,d0 (swapped d4 low byte = P2) */
            O(0x4EBA);                  /* jsr $1866C */
            door_record_update(w + 0xFD9A, (uint8_t)~p2b, &cycles, &instructions);
            O(0x41E8);
            O(0x4A10);
            if (!w[0xFDA6]) {
                BR(10);
                O(0x4228); w[0xFDA7] = 0;
                O(0x42A8); w[0xFDA8] = w[0xFDA9] = w[0xFDAA] = w[0xFDAB] = 0;
                O(0xC407); d2 &= 0x3F;
                O(0xC607); d3 &= 0x3F;
                O(0x4E75);
            } else {
                BR(8);
                TRACE_UNPORTED("coin-door fourth record path\n");
                O(0x1005);
                O(0x4EBA);
                door_record_update(w + 0xFDA6, 0xff, &cycles, &instructions);
                O(0x4E75);
            }
        }
    }
    /* $1862E clears: records are not type 3 */
    O(0x41ED);                          /* lea 2708(a5),a0 */
    O(0x7001);                          /* moveq #1,d0 */
    O(0x4EBA);                          /* jsr $1862E */
    O(0x0C10);                          /* cmpi.b #3,(a0) */
    if (w[0xFD94] != 3) { BR(10); O(0x4E75); }
    else { BR(8); TRACE_UNPORTED("1862E type-3 path\n"); O(0x4E75); }
    O(0x41ED); O(0x7003); O(0x4EBA);    /* second $1862E */
    O(0x0C10);
    if (w[0xFD9A] != 3) { BR(10); O(0x4E75); }
    else { BR(8); TRACE_UNPORTED("1862E type-3 path\n"); O(0x4E75); }
    /* store the group */
    O(0x1B42); w[0xFEDC] = (uint8_t)d2; /* move.b d2,$10FEDC */
    O(0x1B43); w[0xFEDD] = (uint8_t)d3;
    O(0x0202); d2 &= 0x55;              /* andi.b #$55,d2 */
    O(0x0203); d3 &= 0x55;
    O(0x1B42); w[0xFDAC] = (uint8_t)d2; /* move.b d2,$10FDAC */
    O(0x1B43); w[0xFDAD] = (uint8_t)d3;
    O(0x13FC); hle_poke(m, 0x380001, 0x00);   /* move.b #$0,$380001 */
    /* slot record copies to $10FEE8/$10FEEE */
    O(0x41ED);                          /* lea 2708(a5),a0 */
    O(0x43ED);                          /* lea 3048(a5),a1 */
    for (unsigned c = 0; c < 2; ++c) {
        const uint8_t *src = w + (c ? 0xFD9A : 0xFD94);
        uint8_t *dst = w + (c ? 0xFEEE : 0xFEE8);
        /* the first slot is entered with jsr $185DE; the second one falls
         * through the lea pair above (and its rts returns to the caller) */
        if (!c) O(0x4EBA);              /* jsr $185DE */
        O(0x0C10);                      /* cmpi.b #3,(a0) */
        if (*src == 3) {
            BR(10);
            TRACE_UNPORTED("$C185EE device-3 copy\n");
        } else {
            BR(8);
            O(0x2290);                  /* move.l (a0),(a1) */
            memcpy(dst, src, 4);
            O(0x3368);                  /* move.w 4(a0),4(a1) */
            memcpy(dst + 4, src + 4, 2);
            O(0x4E75);                  /* rts */
        }
        if (!c) {
            O(0x41ED);                  /* lea 2714(a5),a0: slot $10FD9A */
            O(0x43ED);                  /* lea 3054(a5),a1 */
        }
    }
    *cp = cycles; *ip = instructions;
}

/* SYSTEM_IO ($C1167A): the whole per-vblank BIOS housekeeping. */
static void bios_system_io(NgMachine *m, unsigned *cp, unsigned *ip)
{
    NgState *s = ng_state(m);
    unsigned cycles = *cp, instructions = *ip;
    uint8_t *w = s->wram, *k = s->sram;
    /* The BIOS input record is a VBlank sample, not a live-port read: a TAS
     * movie changes its switches every frame, and the game's IRQ handler can
     * call SYSTEM_IO a little after the boundary.  Sample the latched VBlank
     * state so the movie's single-frame presses are never missed. */
    NgInputs live = s->input;
    if (!hle_of(m)->menu_launched) s->input = s->input_vblank;
    O(0x4BF9);                          /* lea $10F300,a5 */
    O(0x52AD);                          /* addq.l #1,2952(a5) */
    uint32_t frames = wram_rd32(s, 0xFE88) + 1;
    wram_wr32(s, 0xFE88, frames);
    O(0x4EBA);                          /* jsr $126B4 */
    bios_input_read(m, &cycles, &instructions);
    O(0x4EBA);                          /* jsr $1850E */
    bios_coin_door(m, &cycles, &instructions);
    if (hle_trace()) fprintf(stderr, "NGHLEC after DOOR cycles=%u instructions=%u\n", cycles, instructions);
    O(0x4A79);                          /* tst.w $C116C6 */
    BR(10);    /* bne.w taken (target is the fall-through) */
    O(0x4A2D);                          /* tst.b $10FEE1 */
    int fee1 = (int8_t)w[0xFEE1];
    if (fee1 < 0) { BR(10); }   /* bmi.s taken */
    else {
        BR(8);
        if (fee1 == 0) { BR(10); }   /* beq.s taken */
        else {
            BR(8);
            O(0x532D); w[0xFEE1]--;     /* subq.b #1,$10FEE1 */
            O(0x600E);                  /* bra.s $116B2 */
        }
    }
    if (fee1 == 0) {
        O(0x4A2D);                      /* tst.b $10FD80 */
        if (w[0xFD80] & 0x80) {
            BR(8); /* bpl.s not taken -> attract/credit logic */
            unsigned d0reg = 0;             /* d0 tracked across $C1173A */
            /* $C116C8: demo-credit countdown, ported for the deterministic
             * no-input path (rts exits seen on the game hand-off profile) */
            O(0x4EBA);                  /* jsr $116C8 */
            O(0x4A2D);                  /* tst.b $10FDAF */
            if (!w[0xFDAF]) { BR(10); O(0x4E75); goto sysio_after_attract; }
            BR(12);
            O(0x7000);                  /* moveq #0,d0 */
            O(0x122D);                  /* move.b $10FDAD,d1 */
            unsigned d1a = w[0xFDAD];
            O(0x7E03);                  /* moveq #3,d7 */
            {
                unsigned d0a = 0;
                for (int n = 4; n > 0; --n) {
                    /* add.b d1,d1 twice then addx.b d0,d0: the carry out of
                     * the second add is bit 6 of the current d1, so four
                     * passes collect bits 6,4,2,0 of $10FDAD into d0. */
                    O(0xD201);
                    O(0xD201); unsigned x = (d1a >> 6) & 1; d1a = (d1a << 2) & 0xff;
                    O(0xD100); d0a = ((d0a << 1) + x) & 0xff;
                    if (n > 1) BR(10); else BR(14);   /* dbra taken / last */
                }
                O(0x4A00);                  /* tst.b d0 */
                /* $C1173A stores the rotated $10FDAD value in $10FDB4, not the
                 * credit-mode value; the real trace takes this branch when
                 * $10FDAD has a bit in {6,4,2,0} (start/coin group). */
                if (d0a) { BR(10); d0reg = d0a; goto c1173a; }
                BR(8);
            }
            O(0x0C2D);                  /* cmpi.b #1,$10FDAF */
            if (w[0xFDAF] != 1) { BR(10); O(0x4E75); goto sysio_after_attract; }
            BR(12);
            O(0x4A79);                  /* tst.w $D00034 */
            if (!(k[0x34] | k[0x35])) { BR(10); O(0x4E75); goto sysio_after_attract; }
            BR(12);
            O(0x4A39);                  /* tst.b $D00043 */
            if (k[0x43]) { BR(10); O(0x4E75); goto sysio_after_attract; }
            BR(12);
            O(0x122D);                  /* move.b $10FDDA,d1 */
            unsigned count = w[0xFDDA];
            if (!count) { BR(10); goto c11728; }
            BR(12);
            O(0x532D);                  /* subq.b #1,$10FDDB */
            int8_t t = (int8_t)(uint8_t)(w[0xFDDB] - 1);
            w[0xFDDB] = (uint8_t)t;
            if (t >= 0) { BR(10); O(0x4E75); goto sysio_after_attract; }   /* bpl.w */
            BR(12);
            O(0x1B7C); w[0xFDDB] = 0x3B;
            O(0x9402);                  /* sub.b d2,d2 */
            O(0x7401);                  /* moveq #1,d2 */
            O(0x8302);                  /* sbcd.b d2,d1 */
            {
                unsigned lo = (count & 0xf), hi = (count >> 4) & 0xf;
                if (lo == 0) { lo = 9; hi = (hi - 1) & 0xf; } else lo -= 1;
                count = (hi << 4) | lo;
            }
            O(0x1B41); w[0xFDDA] = (uint8_t)count;
            if (count) { BR(10); O(0x4E75); goto sysio_after_attract; }
            BR(12);
        c11728:
            O(0x1B7C); w[0xFEE0] = 1;
            O(0x7001);                  /* moveq #1,d0 */
            O(0x4A39);                  /* tst.b $D00034 */
            d0reg = 1;
            if (k[0x34]) { BR(10); }
            else { BR(8); O(0x7002); d0reg = 2; }
        c1173a:
            O(0x1B40); w[0xFDB4] = (uint8_t)d0reg;
            O(0x4EBA);                  /* jsr $C1177A */
            {
                static const uint8_t t1[8] = {0x02,0x01,0x01,0x02,0x03,0x01,0x02,0x03};
                static const uint8_t t2[8] = {0x03,0x01,0x02,0x03,0x00,0x00,0x4b,0xf9};
                O(0x4A2D);
                if (!w[0xFD82]) { BR(10); goto c11742; }
                BR(12);
                O(0x0200); d0reg &= 3;
                if (!d0reg) { BR(10); goto c117bc; }
                BR(12);
                /* US $C11794: each Start bit needs its own paid credit. */
                if (hle_of(m)->v->slotcfg == cfg_us) {
                    O(0x1239); O(0x0201);
                    if (!(s->input.dips & 0x40)) { BR(10); goto c117bc; }
                    BR(8); O(0x7200); O(0x41F9);
                    for (unsigned slot = 0; slot < 2; ++slot) {
                        if (slot) O(0x5201);
                        O(0x4EBA); O(0x4A30);
                        if (k[0x34 + slot]) { BR(10); }
                        else { BR(8); O(0x0380); d0reg &= ~(1u << slot); }
                        O(0x4E75);
                    }
                    goto c117bc;
                }
                O(0x0800);
                if (d0reg & 2) {
                    BR(8);
                    O(0x0C2D);
                    if (w[0xFDAF] == 1) { BR(8); d0reg = 0; }
                    else BR(10);
                } else BR(10);
                O(0x1239);
                {
                    unsigned dip1 = ng_peek16(m, 0x300001) & 0xff;
                    O(0x0201);
                    if (!(dip1 & 0x40)) { BR(10); goto c117bc; }
                    BR(12);
                }
                O(0x123B);
                {
                    unsigned d1t = t1[d0reg & 7];
                    O(0x1439);
                    unsigned d2t = k[0x34];
                    O(0xB401);
                    if (d2t >= d1t) { BR(10); }
                    else { BR(8); O(0x5800); d0reg = (d0reg + 4) & 0xff; }
                }
            c117b8:
                O(0x103B); d0reg = t2[d0reg & 7];
            c117bc:
                O(0x1B40); w[0xFDB4] = (uint8_t)d0reg;
                O(0x4E75);
            }
        c11742:
            O(0x4A2D);                  /* tst.b $10FDB4 */
            if (!w[0xFDB4]) { BR(10); goto sysio_after_attract; }
            BR(12);
            MOVEM(0x48E7, 1);           /* movem.l a5,-(a7) */
            O(0x4EBA);                  /* jsr $128.w */
            if (hle_of(m)->sysio_direct && !hle_of(m)->credit_guarded) {
                hle_of(m)->pending_credit_call = 1;
                s->input = live;
                *cp = cycles; *ip = instructions;
                return;
            }
            TRACE_UNPORTED("credit callback $128 (INT1 path, cost only)\n");
            cycles += 596 - 18; instructions += 120;
            O(0x4E75);
        sysio_after_attract:
            /* SYSTEM_IO handles $C116AE and $C1183C inline. After a cartridge
             * callback the $C11752 hook returns straight to the outer frame. */
            O(0x4EBA);                  /* jsr $1183C */
            hle_of(m)->attract_jsr = 1;
            O(0x4A2D);                  /* tst.b $10FEBB */
            if (w[0xFEBB]) { BR(10); }
            else { BR(8); O(0x13FC); hle_poke(m, 0x380031, 0xff); }
            O(0x4A2D);                  /* tst.b $10FEE1 */
            if (w[0xFEE1]) { BR(10); goto sysio_credit_done; }
            BR(12);
            O(0x102D);                  /* move.b $10FDAF,d0 */
            unsigned aaf = w[0xFDAF];
            O(0x0C00);                  /* cmpi.b #1,d0 */
            if (aaf != 1) { BR(10); goto sysio_credit_done; }
            BR(12);
            O(0x4A2D);                  /* tst.b $10FEE0 */
            if (w[0xFEE0]) { BR(10); goto c118ae; }
            BR(12);
            O(0x4A79);                  /* tst.w $D00034 */
            if (!(k[0x34] | k[0x35])) { BR(10); goto c11888; }
            BR(8);
            O(0x4A2D);                  /* tst.b $10FEC5 */
            if (w[0xFEC5]) { BR(10); goto c11888; }
            BR(8);
            O(0x4A39);                  /* tst.b $D00043 */
            if (k[0x43]) { BR(10); goto c11888; }
            BR(8);
            O(0x7206);                  /* moveq #6,d1 */
            O(0x13FC); hle_poke(m, 0x10FEC5, 1);
            O(0x6030);                  /* bra.w $C118B8 */
            goto c118b8;
        c11888:
            O(0x4A79);                  /* tst.w $D00060 */
            if (k[0x60] | k[0x61]) { BR(10); goto c118a2; }
            BR(8);
            O(0x4A39);                  /* tst.b $D00042 */
            if (k[0x42]) { BR(10); goto c118a2; }
            BR(8);
            O(0x4A79);                  /* tst.w $D00034 */
            if (!(k[0x34] | k[0x35])) { BR(10); goto sysio_credit_done; }
            BR(12);
        c118a2:
            O(0x102D);                  /* move.b $10FEDD,d0 */
            unsigned bdd = w[0xFEDD];
            O(0x0200);                  /* andi.b #$A,d0 */
            if (!(bdd & 0x0A)) { BR(10); goto sysio_credit_done; }
            BR(12);
        c118ae:
            O(0x7204);                  /* moveq #4,d1 */
            O(0x0200);                  /* andi.b #8,d0 */
            if (!(bdd & 8)) { BR(10); }
            else { BR(8); O(0x7205); }  /* moveq #5,d1 */
        c118b8:
            O(0x422D); w[0xFEE0] = 0;
            O(0x1B41); w[0xFD81] = 6;   /* move.b d1,$10FD81 */
            O(0x4EB8);                  /* jsr $12E.w */
            O(0x4EFA);                  /* jmp $C112D2 (system restart) */
            TRACE_UNPORTED("credit apply restarts SYSTEM_RETURN\n");
        sysio_credit_done:
            O(0x4E75);                  /* rts of $C1183C */
        } else {
            BR(10); /* bpl.s taken -> $C116B2 */
        }
    }
    O(0x4A2D);                          /* tst.b $10FD82 */
    if (!w[0xFD82]) { BR(10); O(0x4E75); }
    else {
        BR(8);
        O(0x0C2D);                      /* cmpi.b #$2,$10FDAF */
        if (w[0xFDAF] == 2) {
            BR(8);
            if (hle_of(m)->sysio_direct) hle_of(m)->tail_12be6 = 1;
            O(0x4EBA);                  /* jsr $C12BE6 (at $C116C0) */
            /* $C12BE6: second credits counter */
            uint32_t d0v;
            {
                uint32_t dd[8], aa[8];
                ng_bios_hle_regs(m, dd, aa);
                (void)aa;
                d0v = (uint8_t)dd[0];
            }
            O(0x13C0); hle_poke(m, 0x3A001D, (uint8_t)d0v);
            O(0x49F9);                  /* lea $D08000,a4 */
            O(0x4BF9);                  /* lea $10F300,a5 */
            O(0x0C2D);                  /* cmpi.b #1,$10FDBA */
            int dec = 0;
            if (w[0xFDBA] == 1) { BR(10); dec = 1; }
            else {
                BR(8);
                O(0x0C2D);              /* cmpi.b #1,$10FDBB */
                if (w[0xFDBB] == 1) { BR(8); dec = 1; }
                else BR(10);
            }
            if (dec) {
                O(0x532C);              /* subq.b #1,$D0004C */
                k[0x4C] = (uint8_t)(k[0x4C] - 1);
                if ((int8_t)k[0x4C] >= 0) { BR(10); }
                else {
                    BR(8);
                    O(0x197C); k[0x4C] = 0x3B;
                    O(0x52AC);          /* addq.l #1,$D00048 */
                    {
                        uint32_t v = (uint32_t)k[0x48] << 24 | (uint32_t)k[0x49] << 16 |
                                     (uint32_t)k[0x4A] << 8 | k[0x4B];
                        v++;
                        k[0x48] = (uint8_t)(v >> 24); k[0x49] = (uint8_t)(v >> 16);
                        k[0x4A] = (uint8_t)(v >> 8); k[0x4B] = (uint8_t)v;
                    }
                }
            }
            if (!strcmp(hle_of(m)->v->name, "us-v2")) {
                O(0x0C78);              /* $C12C0C: cmpi.w #2,$108.w */
                if (ng_peek16(m, 0x108) != 2) BR(10);
                else { BR(8); TRACE_UNPORTED("US v2 $C12C24 cartridge hook\n"); }
            }
            O(0x2B6D);                  /* move.l $10FDB6,$10FDBA */
            wram_wr32(s, 0xFDBA, wram_rd32(s, 0xFDB6));
            O(0x4EBA);                  /* jsr $C121C6 */
            O(0x4A39);                  /* tst.b $10FEBF */
            if (w[0xFEBF]) { BR(10); }
            else { BR(8); O(0x13C0); hle_poke(m, 0x3A000D, (uint8_t)d0v); }
            O(0x4E75);                  /* rts $C121C6 */
            O(0x4E75);                  /* rts $C12BE6 */
        } else BR(10);
        O(0x4E75);
    }
    s->input = live;                    /* the game's own later port reads stay live */
    *cp = cycles; *ip = instructions;
}

/* SYSTEM_INT1 ($C11646): ack, watchdog, inhibit, MESS_OUT + SYSTEM_IO, the
 * movem residue below the interrupted stack pointer, count, rte. */
static void service_int1(NgMachine *m)
{
    NgState *s = ng_state(m);
    uint32_t d[8], a[8];
    ng_bios_hle_regs(m, d, a);
    if (hle_trace()) fprintf(stderr, "NGHLEI f=%llu cyc=%llu a7=%06x d0=%08x d2=%08x d7=%08x a0=%08x fee3=%02x\n",
        (unsigned long long)s->frame, (unsigned long long)s->cycle, a[7], d[0], d[2], d[7], a[0], s->wram[0xFEE3]);
    unsigned cycles = 0, instructions = 0;
    uint8_t *w = s->wram;
    O(0x4EF9);                          /* jmp abs.l (the jump-table entry) */
    ng_bios_hle_video_write(m, 12, 4);  /* move.w #$4,$3C000C: ack IRQ1 */
    O(0x33FC);
    /* the watchdog poke happens at the start of the next instruction: the
     * entry `jmp abs.l` (12) and the ack (20) are already charged */
    s->watchdog_at = s->cycle + cycles + NG_WATCHDOG_CYCLES;
    O(0x13C0);                          /* move.b d0,$300001: watchdog poke */
    O(0x4A39);                          /* tst.b $10FEE3 */
    if (w[0xFEE3]) {
        BR(10);   /* bne.s taken */
    } else {
        BR(8);
        /* movem.l d0-d7/a0-a6,-(sp): 15 longwords left below the caller stack
         * (mask $FFFE; predecrement: a6 at sp-4, d0 at sp-60) */
        MOVEM(0x48E7, 15);
        for (unsigned i = 0; i < 15; ++i) {
            uint32_t v = i < 7 ? a[6 - i] : d[14 - i];
            uint32_t addr = (a[7] - 4 * (i + 1)) & 0xffffff;
            ng_poke(m, addr, (uint8_t)(v >> 24));
            ng_poke(m, addr + 1, (uint8_t)(v >> 16));
            ng_poke(m, addr + 2, (uint8_t)(v >> 8));
            ng_poke(m, addr + 3, (uint8_t)v);
        }
        O(0x4EBA);                      /* jsr MESS_OUT */
        bios_mess_out(m, &cycles, &instructions);
        if (hle_trace()) fprintf(stderr, "NGHLEC f=%llu after MESS_OUT cycles=%u\n",
                (unsigned long long)s->frame, cycles);
        O(0x4EBA);                      /* jsr SYSTEM_IO */
        hle_of(m)->sysio_direct = 0;
        bios_system_io(m, &cycles, &instructions);
        if (hle_trace()) fprintf(stderr, "NGHLEC f=%llu after SYSTEM_IO cycles=%u\n",
                (unsigned long long)s->frame, cycles);
        /* $C1167A / $C1850E leave their jsr return addresses below the movem
         * frame (the callees are C ports, so write the residues the real
         * pushes would have left: $C11668, $C1168C, $C185D6, $C18662). */
        {
            static const uint32_t residue[4] = {0xc11668, 0xc1168c, 0xc185d6, 0xc18662};
            uint32_t sp = (a[7] - 60) & 0xffffff;
            for (unsigned i = 0; i < 4; ++i) {
                uint32_t addr = (sp - 4 * (i + 1)) & 0xffffff;
                uint32_t v = residue[i];
                ng_poke(m, addr, (uint8_t)(v >> 24));
                ng_poke(m, addr + 1, (uint8_t)(v >> 16));
                ng_poke(m, addr + 2, (uint8_t)(v >> 8));
                ng_poke(m, addr + 3, (uint8_t)v);
            }
        }
        O(0x4239); w[0xFE8C] = 0;       /* clr.b $10FE8C */
        MOVEM(0x4CDF, 15);              /* movem.l (sp)+,d0-d7/a0-a6 (discarded) */
    }
    O(0x5239); w[0xFEE4]++;             /* addq.b #1,$10FEE4 */
    O(0x4E73);                          /* rte */
    if (hle_trace()) {
        NgMainState st;
        ng_main_state(m, &st);
        fprintf(stderr, "NGHLEC f=%llu INT1 board=%llu cpu=%llu cycles=%u instructions=%u\n",
                (unsigned long long)s->frame, (unsigned long long)s->cycle,
                (unsigned long long)st.cycles, cycles, instructions);
    }
    /* The game's frame work can end within a few cycles of a VBlank: the
     * relaunch must reach `jmp $122` on the cycle the real BIOS does. */
    if (hle_of(m)->launch_trim && !--hle_of(m)->launch_trim) {
        cycles -= NG_HLE_LAUNCH_TRIM;
    }
    ng_bios_hle_work(m, cycles, instructions);
    ng_bios_hle_rte(m);
}

/* SYSTEM_INT2 ($C118CA): ack and disable auto-anim, rte. */
static void service_int2(NgMachine *m)
{
    ng_bios_hle_video_write(m, 12, 2);  /* move.w #$2,$3C000C */
    ng_bios_hle_video_write(m, 6, 0x4000);
    ng_bios_hle_work(m,
        m68k_cycles(0x4EF9) + m68k_cycles(0x33FC) + m68k_cycles(0x33FC) +
        m68k_cycles(0x4E73), 4);
    ng_bios_hle_rte(m);
}

/* US $C12930: packed BCD subtraction, clamped on borrow. */
static void debit_slot(NgState *s, unsigned slot, unsigned amount)
{
    uint8_t *balance = &s->sram[0x34 + slot];
    if (!(s->input.dips & 0x40)) return;
    if (*balance < amount) *balance = 0;
    else *balance -= amount + ((*balance & 15) < (amount & 15) ? 6 : 0);
}

/* The routine at $C18462, called through the table or directly by the launch hand-off. `cycles` and
 * `instructions` are what the caller already spent; the final rts is charged here, the return is the caller's. */
static void controller_setup(NgMachine *m, unsigned cycles, unsigned instructions)
{
    /* $C18462: initialise the four controller records and
     * release the system latch.  The host feeds the pads through the
     * memory-mapped ports, so the routine only reads $300001 (system DIP
     * word: bit 2 marks the controller type) and writes $380001; there is
     * nothing to scan or latch here.  The register residue is part of the
     * contract: the routine leaves a5=$10F300, a4=$C18402, a2=$380001 and
     * d0 = $300001 & 4 behind. */
    uint8_t *w = ng_state(m)->wram;
    uint32_t d[8], a[8];
    ng_bios_hle_regs(m, d, a);
    O(0x4BF9); a[5] = 0x10f300;             /* lea $10F300,a5 */
    O(0x49FA); a[4] = 0xc18402;             /* lea $C18402(pc),a4 */
    O(0x45F9); a[2] = 0x380001;             /* lea $380001,a2 */
    O(0x7000); d[0] = 0;                    /* moveq #0,d0 */
    O(0x1B40); w[0xFD94] = 0;               /* move.b d0,$A94(a5) */
    O(0x1B40); w[0xFD9A] = 0;               /* move.b d0,$A9A(a5) */
    O(0x1B40); w[0xFDA0] = 0;               /* move.b d0,$AA0(a5) */
    O(0x1B40); w[0xFDA6] = 0;               /* move.b d0,$AA6(a5) */
    O(0x1039); unsigned d0 = ng_peek16(m, 0x300001) & 0xff;
    O(0x0200); d0 &= 4;                     /* andi.b #4,d0 */
    if (d0) BR(10);                         /* bne.s $C18496 (skip) */
    else { BR(8); O(0x1B7C); w[0xFD94] = 3; }  /* move.b #3,$A94(a5) */
    d[0] = (d[0] & 0xffffff00u) | d0;       /* move.b only touches d0 low */
    O(0x14BC); ng_poke(m, 0x380001, 0x00);  /* move.b #0,(a2) */
    O(0x4E75);                              /* rts */
    ng_bios_hle_set_regs(m, d, a);
    ng_bios_hle_work(m, cycles, instructions);
}

static int service(NgMachine *m, const Hook *hk)
{
    NgState *s = ng_state(m);
    switch (hk->kind) {
    case H_INT1: service_int1(m); return 1;
    case H_INT2: service_int2(m); return 1;
    case H_SYSIO: {
        unsigned cycles = m68k_cycles(0x4EF9), instructions = 1;   /* jmp abs.l */
        {
            uint32_t dd[8], aa[8];
            ng_bios_hle_regs(m, dd, aa);
            struct NgBiosHle *h = hle_of(m);
            h->sysio_direct = 1;
            h->tail_12be6 = 0;
            h->attract_jsr = 0;
            h->sysio_a7 = aa[7];
        }
        bios_system_io(m, &cycles, &instructions);
        /* $C1167A starts with `lea $10F300.l,a5` and never restores it: a
         * direct SYSTEM_IO call from the game leaves a5 = the BIOS work base. */
        ng_bios_hle_set_a5(m, 0x10f300);
        if (hle_of(m)->pending_credit_call) {
            struct NgBiosHle *h = hle_of(m);
            uint32_t A = h->sysio_a7;
            h->pending_credit_call = 0;
            h->sysio_direct = 0;
            h->credit_pending = 1;
            h->credit_guarded = 1;
            h->credit_a7 = A;
            static const struct { uint32_t off, val; } slots[3] = {
                {4, 0xc116ae}, {8, 0x10f300}, {12, 0xc11752}
            };
            for (unsigned i = 0; i < 3; ++i) {
                uint32_t addr = (A - slots[i].off) & 0xffffff, v = slots[i].val;
                ng_poke(m, addr, (uint8_t)(v >> 24));
                ng_poke(m, addr + 1, (uint8_t)(v >> 16));
                ng_poke(m, addr + 2, (uint8_t)(v >> 8));
                ng_poke(m, addr + 3, (uint8_t)v);
            }
            ng_bios_hle_set_a7(m, (A - 12) & 0xffffff);
            ng_bios_hle_work(m, cycles, instructions);
            ng_set_pc(m, 0x128);
            return 1;
        }
        /* $C1167A leaves the jsr return addresses below the caller stack */
        {
            uint32_t d[8], a[8];
            ng_bios_hle_regs(m, d, a);
            static const uint32_t residue_plain[3] = {0xc1168c, 0xc185d6, 0xc18662};
            static const uint32_t residue_12be6[3] = {0xc116c4, 0xc12c22, 0xc18662};
            const uint32_t *residue = hle_of(m)->tail_12be6 ? residue_12be6 : residue_plain;
            for (unsigned i = 0; i < 3; ++i) {
                uint32_t addr = (a[7] - 4 * (i + 1)) & 0xffffff;
                uint32_t v = residue[i];
                ng_poke(m, addr, (uint8_t)(v >> 24));
                ng_poke(m, addr + 1, (uint8_t)(v >> 16));
                ng_poke(m, addr + 2, (uint8_t)(v >> 8));
                ng_poke(m, addr + 3, (uint8_t)v);
            }
            /* the attract branch's last jsr ($C1183C at $C116AE) leaves
             * $C116B2 at the same slot, after the door's residue */
            if (hle_of(m)->attract_jsr && !hle_of(m)->tail_12be6) {
                uint32_t addr = (a[7] - 4) & 0xffffff, v = 0xc116b2;
                ng_poke(m, addr, (uint8_t)(v >> 24));
                ng_poke(m, addr + 1, (uint8_t)(v >> 16));
                ng_poke(m, addr + 2, (uint8_t)(v >> 8));
                ng_poke(m, addr + 3, (uint8_t)v);
            }
        }
        /* $C1167A ends with its own rts, already charged by bios_system_io */
        ng_bios_hle_work(m, cycles, instructions);
        break;
    }
    case H_CREDIT_DOWN:
        if (hle_of(m)->v->slotcfg == cfg_us) {
            s->wram[0xFEE0] = 0;
            s->wram[0xFD81] = 3;
            for (unsigned slot = 0; slot < 2; ++slot)
                debit_slot(s, slot, s->wram[0xFDB0 + slot]);
        } else TRACE_UNPORTED("shared CREDIT_DOWN\n");
        break;
    case H_CREDIT_CHECK: {
        /* $C00450 -> $C117CE: coin/credit check against the BCD counters */
        unsigned cycles = m68k_cycles(0x4EF9), instructions = 1;
        uint8_t *w = s->wram, *k = s->sram;
        uint32_t dd[8], aa[8];
        unsigned d0;
        ng_bios_hle_regs(m, dd, aa);
        O(0x4BF9);                          /* lea $10F300,a5 */
        O(0x4A2D);                          /* tst.b $10FD82 */
        if (!w[0xFD82]) { BR(10); O(0x4E75); break; }
        BR(12);
        O(0x426D); w[0xFDB2] = w[0xFDB3] = 0;   /* clr.w $10FDB2 */
        O(0x1039); d0 = ng_peek16(m, 0x300001) & 0xff;
        O(0x0200);                          /* andi.b #$40,d0 */
        if (!(d0 & 0x40)) { BR(10); O(0x4E75); break; }
        BR(8);
        if (hle_of(m)->v->slotcfg == cfg_us) {
            O(0x43F9); O(0x41ED); O(0x4EBA);
            for (unsigned slot = 0; slot < 2; ++slot) {
                if (slot) { O(0x5288); O(0x5289); }
                O(0x1210); O(0x9402); O(0x1011); O(0x8101);
                if (k[0x34 + slot] < w[0xFDB0 + slot]) {
                    BR(8); O(0x10BC); w[0xFDB0 + slot] = 0;
                } else BR(10);
                O(0x4E75);
            }
            ng_bios_hle_work(m, cycles, instructions);
            break;
        }
        O(0x1039); d0 = k[0x34];            /* move.b $D00034,d0 */
        O(0x41ED);                          /* lea $10FDB0,a0 */
        unsigned a0 = 0xFDB0, d1 = 0;
        O(0x0C2D);                          /* cmpi.b #1,$10FDAF */
        if (w[0xFDAF] == 1) {
            BR(8);                          /* bne.s $C11802 not taken */
            O(0x4A10);                      /* tst.b (a0) */
            if (!w[a0]) {
                BR(10);                     /* beq.s $C11816 */
                O(0x5288); a0++;            /* addq.l #1,a0 */
                O(0x9201); d1 = 0;          /* sub.b d1,d1 */
                O(0x1210); d1 = w[a0];      /* move.b (a0),d1 */
                O(0xC301); d1 = bcd_add(d1, d1) & 0xff;   /* abcd.b d1,d1 */
                O(0x60EA);                  /* bra.s $C1180A */
                goto credit_sbcd;           /* $C1180A: the move.b is done */
            }
            BR(8);
        } else BR(10);                      /* bne.s $C11802 taken */
        O(0x4EBA);                          /* jsr $C11808 */
        {
            uint32_t sp = (aa[7] - 4) & 0xffffff;
            ng_poke(m, sp, 0x00); ng_poke(m, sp + 1, 0xc1);
            ng_poke(m, sp + 2, 0x18); ng_poke(m, sp + 3, 0x06);
            int borrow;
            O(0x1210); d1 = w[a0];          /* move.b (a0),d1 */
            O(0x9402);                      /* sub.b d2,d2 */
            O(0x8101);                      /* sbcd.b d1,d0 */
            {
                unsigned lo = d0 & 0xf, hi = (d0 >> 4) & 0xf, sl = d1 & 0xf, sh = (d1 >> 4) & 0xf;
                int l = (int)lo - (int)sl; borrow = 0;
                if (l < 0) { l += 10; borrow = 1; }
                int h = (int)hi - (int)sh - borrow;
                if (h < 0) { h += 10; borrow = 1; }
                d0 = (unsigned)((h << 4) | l);
            }
            if (borrow) {
                BR(8);                      /* bcc.s not taken */
                O(0x7000); d0 = 0;
                O(0x1080); w[a0] = 0;
            } else BR(10);                  /* bcc.s $C11814 taken */
            O(0x4E75);                      /* rts of the jsr */
        }
        O(0x5288); a0++;                    /* addq.l #1,a0 */
    credit_block:
        O(0x1210); d1 = w[a0];              /* move.b (a0),d1 */
    credit_sbcd:
        {
            int borrow;
            O(0x9402);                      /* sub.b d2,d2 */
            O(0x8101);                      /* sbcd.b d1,d0 */
            {
                unsigned lo = d0 & 0xf, hi = (d0 >> 4) & 0xf, sl = d1 & 0xf, sh = (d1 >> 4) & 0xf;
                int l = (int)lo - (int)sl; borrow = 0;
                if (l < 0) { l += 10; borrow = 1; }
                int h = (int)hi - (int)sh - borrow;
                if (h < 0) { h += 10; borrow = 1; }
                d0 = (unsigned)((h << 4) | l);
            }
            if (borrow) {
                BR(8);                      /* bcc.s not taken */
                O(0x7000); d0 = 0;
                O(0x1080); w[a0] = 0;
            } else BR(10);                  /* bcc.s $C11814 taken */
            O(0x4E75);                      /* rts */
        }
        ng_bios_hle_work(m, cycles, instructions);
        break;
    }
    case H_CARD: {
        /* $C00468 -> $C1334C: memory-card status probe.  The no-card path
         * ($380000 status bits set) just records the status bytes. */
        unsigned cycles = m68k_cycles(0x4EF9), instructions = 1;   /* jmp */
        uint8_t *w = s->wram;
        uint32_t d[8], a[8];
        ng_bios_hle_regs(m, d, a);
        O(0x4BF9);                          /* lea $10F300,a5 */
        O(0x487A);                          /* pea $C133BA */
        uint32_t sp = (a[7] - 4) & 0xffffff;
        ng_poke(m, sp, 0x00); ng_poke(m, sp + 1, 0xc1);
        ng_poke(m, sp + 2, 0x33); ng_poke(m, sp + 3, 0xba);
        O(0x2B4F);                          /* move.l a7,$a00(a5) */
        wram_wr32(s, 0xFD00, sp);
        O(0x1B7C); w[0xFCF4] = 0xff;        /* move.b #$ff,$9f4(a5) */
        O(0x1039); unsigned d0v = ng_peek16(m, 0x380000) >> 8;   /* move.b $380000: the even byte */
        O(0x0200); d0v &= 0x30;             /* andi.b #$30,d0 */
        if (!d0v) { BR(10); goto card_present; }
        BR(8);
        O(0x1B7C); w[0xFDC6] = 0x80;        /* move.b #$80,$ac6(a5) */
        O(0x4E75);                          /* rts $C1334C -> $C133BA */
        O(0x4EBA);                          /* jsr $C14E94 */
        ng_poke(m, sp, 0x00); ng_poke(m, sp + 1, 0xc1);
        ng_poke(m, sp + 2, 0x33); ng_poke(m, sp + 3, 0xbe);
        O(0x13C0); hle_poke(m, 0x3A0007, (uint8_t)d0v);
        O(0x13C0); hle_poke(m, 0x3A0015, (uint8_t)d0v);
        O(0x4E75);                          /* rts $C14E94 */
        O(0x4E75);                          /* rts $C133BE -> game */
        ng_bios_hle_work(m, cycles, instructions);
        break;                              /* common return pops game_ret */
    card_present:
        TRACE_UNPORTED("card-present $C13374 path (approximate)\n");
        O(0x4E75);                          /* rts $C1334C -> $C133BA */
        O(0x4E75);                          /* rts $C133BE -> game */
        ng_bios_hle_work(m, cycles, instructions);
        break;
    }
    case H_MESS_OUT: {
        unsigned cycles = m68k_cycles(0x4EF9), instructions = 1;
        bios_mess_out(m, &cycles, &instructions);
        /* $C1871E ends with its own rts, already charged by bios_mess_out */
        ng_bios_hle_work(m, cycles, instructions);
        break;
    }
    case H_CONTROLLER_SETUP:    /* $C004D4: jmp $C18462 */
        controller_setup(m, m68k_cycles(0x4EF9), 1);
        break;                  /* common return pops game_ret */
    case H_FIX_CLEAR:   /* $C004C2: jmp $C1835E, run the guest fill */
        ng_bios_hle_work(m, m68k_cycles(0x4EF9), 1);
        ng_set_pc(m, 0xc1835e);
        return 1;
    case H_LSP_1ST:     /* $C004C8: jmp $C1839A, run the guest fills */
        ng_bios_hle_work(m, m68k_cycles(0x4EF9), 1);
        ng_set_pc(m, 0xc1839a);
        return 1;
    case H_RETURN:
        /* $C00444 is `jmp $C112D2.l` (SYSTEM_RETURN).  Charge the jump and
         * let the CPU run the reimplemented hand-off in the synthetic BIOS;
         * it busy-waits for the VBlank IRQ, so it crosses the frame boundary
         * exactly like the real routine.  Do not pop the stack here. */
        ng_bios_hle_work(m, m68k_cycles(0x4EF9), 1);
        if (hle_of(m)->menu_wait && !hle_of(m)->menu_launched) {
            NgBiosHle *h = hle_of(m);
            /* The BIOS menu can hand off through $C112CE without using
             * hle_menu_launch. A returning attract loop already has a
             * live request 2 and must dispatch it, not park again. */
            if (h->menu_launch_frame && s->wram[0xFD81] == 2) {
                ng_set_pc(m, 0xc112d2);
                return 1;
            }
            if (!h->menu_launch_frame) {
                hle_save_game_backup(m);
                h->menu_launch_frame = s->frame + NG_HLE_LOGO_FRAMES;
                /* Dispatch initialization once. A cart returning request 0
                 * again must not restart the logo deadline indefinitely. */
                if (s->wram[0xFD81] == 0) {
                    ng_set_pc(m, 0xc112d2);
                    return 1;
                }
            }
            s->wram[0xFD80] = 0;
            /* Keep the logo request visible until launch selects request 2. */
            if (s->wram[0xFD81] != 1) s->wram[0xFD81] = 0;
            h->menu_active = 1;
            h->menu_last_frame = s->frame;
            s->watchdog_at = s->cycle + NG_WATCHDOG_CYCLES;
            ng_set_pc(m, NG_HLE_MENU_PC);
            return 1;
        }
        s->wram[0xFD81] = 2;
        ng_set_pc(m, 0xc112d2);
        return 1;
    default: break;
    }
    switch (hk->kind) {
    case H_SYSIO: case H_CREDIT_CHECK: case H_CREDIT_DOWN:
    case H_SETUP_CALENDAR: case H_CARD: case H_CARD_ERROR: case H_CONTROLLER_SETUP:
        /* These BIOS entry functions start with `lea $10F300.l,a5` and never
         * restore it: a direct call from the game leaves a5 = the BIOS work
         * base.  The interrupt paths save/restore a5 themselves. */
        ng_bios_hle_set_a5(m, 0x10f300);
        break;
    default: break;
    }
    ng_bios_hle_return(m);
    return 1;
}

/* Start the first menu phase. Run the long FIX and sprite clears on the
 * guest CPU so that interrupts and the board clock keep advancing. */
static void logo_begin(NgMachine *m)
{
    NgState *s = ng_state(m);
    uint32_t d[8], a[8];
    ng_bios_hle_regs(m, d, a);
    a[5] = 0x10f300;
    a[7] -= 4;
    wram_wr32(s, a[7], 0xc17ec6);
    d[0] = d[1] = d[2] = d[3] = 0;
    d[7] |= 0xffff;
    a[0] = 0x400000;
    ng_bios_hle_set_regs(m, d, a);
    hle_poke(m, 0x3a000f, 0);
    for (unsigned bank = 0; bank < 2; ++bank) {
        if (bank) hle_poke(m, 0x3a001f, 0);
        for (unsigned i = 0; i < 4096; ++i) hle_poke(m, 0x400000 + 2*i, 0);
    }
    s->wram[0xfdc2]++;
    /* Menu dispatch, then two banks of 128 blocks, four MOVEM.L per
     * block (8 + 4*8 cycles each), DBRA and bank setup. */
    unsigned bank = 16 + 8 + 12 + 128 * (4 * 40 + 10) + 4;
    ng_bios_hle_work(m, 136 + 16 + 2 * bank + 16, 11 + 4 + 2 * (3 + 128 * 5) + 1);
    ng_set_pc(m, 0xc17f62);
}

static void logo_finish_setup(NgMachine *m)
{
    NgState *s = ng_state(m);
    uint32_t d[8], a[8];
    ng_bios_hle_regs(m, d, a);
    ng_bios_hle_palette_write(m, 1, 0x0ddd);
    /* The cartridge packs four rows of 14, 15, 15 and 14 tiles.
     * Mirror the left strip and pad both strips with transparent cells. */
    unsigned base = mess_rd8(m, 0x115) << 8;
    unsigned blank = base | 0xff;
    ng_bios_hle_video_write(m, 4, 1);
    ng_bios_hle_video_write(m, 0, 64);
    for (unsigned column = 0; column < 36; ++column) {
        unsigned x = column < 18 ? 17 - column : column - 18;
        unsigned next = base;
        for (unsigned row = 0; row < 32; ++row) {
            unsigned width = (row == 1 || row == 2) ? 15 : 14;
            unsigned tile = row < 4 && x >= 2 && x < 2 + width ? next + x - 2 : blank;
            ng_bios_hle_video_write(m, 2, tile);
            next += width;
            ng_bios_hle_video_write(m, 2, row < 4 ? (column < 18 ? 0xf01 : 0xf00) : 0);
        }
    }
    /* Initialize the sprite list without BIOS artwork. */
    ng_bios_hle_video_write(m, 0, 0);
    ng_bios_hle_video_write(m, 4, 2);
    for (unsigned i = 0; i < 32; ++i) ng_bios_hle_video_write(m, 2, blank);
    uint32_t cursor = wram_rd32(s, 0xfdbe);
    wram_wr32(s, cursor, 0xc1f30e);
    wram_wr32(s, 0xfdbe, cursor + 4);
    for (unsigned i = 0; i < 18; ++i) {
        wram_wr32(s, 0xfc48 + 4*i, i ? 0x00440044 : 0xe4040044);
    }
    for (unsigned i = 0; i < 9; ++i) {
        wram_wr32(s, 0xfc90 + 4*i, 0x00ff00ff);
        wram_wr32(s, 0xfcb4 + 4*i, 0x0fff0fff);
    }
    s->wram[0xfc6c] = s->wram[0xfc6d] = 0;
    s->wram[0xfc00] = 0x4b;
    s->wram[0xfc01] = 0x80;
    s->wram[0xfce6] = 0;
    s->wram[0xfce7] = 1;
    wram_wr32(s, 0xfce8, 0xc1f03e);
    s->wram[0xfcdc] = s->wram[0xfcdd] = 0;
    s->wram[0xfcd8] = 0;
    s->wram[0xfcd9] = 1;
    s->wram[0xfdc2]--;
    /* Leave the upload and palette selection registers live for IRQ1. */
    d[0] = wram_rd32(s, 0xfce8);
    d[1] = 12;
    d[2] = blank;
    d[6] = 0xffff;
    d[7] = 0xffff; /* MOVEQ #17,D7 at $C17FF0, then DBRA through -1. */
    a[1] = 0x3c0002;
    /* The palette selection subroutine returns to the phase update. */
    wram_wr32(s, a[7] - 4, 0xc18000);
    a[7] += 4;
    ng_bios_hle_set_regs(m, d, a);
    /* Account for the two sprite uploads and animation setup. */
    ng_bios_hle_work(m, 44210, 5223);
    ng_set_pc(m, 0xc17e4c);
}

/* Grow the first strip by one pixel per column every other VBlank.
 * Move its origin by half the added width to keep the center fixed. */
static void logo_expand(NgMachine *m)
{
    NgState *s = ng_state(m);
    uint32_t d[8], a[8];
    ng_bios_hle_regs(m, d, a);
    unsigned tick = ++s->wram[0xfcdd];
    unsigned odd = tick & 1;
    unsigned cycles = odd ? 226 : 630;
    unsigned instructions = odd ? 19 : 64;
    if (tick == 1) {
        /* Leave A1 just beyond the initial palette for the IRQ save. */
        a[1] = 0x400000 + 2 * (0xf1 + 5);
        cycles = 410;
        instructions = 34;
    } else if (tick == 5 && s->wram[0xfd82] && !s->sram[0x46]) {
        /* Yield before MOVE.B so the Z80 runs up to the latch write. */
        d[0] = (d[0] & 0xffff0000u) | tick;
        ng_bios_hle_set_regs(m, d, a);
        ng_bios_hle_work(m, 224, 19);
        ng_set_pc(m, 0xc1802e);
        return;
    }
    d[0] = (d[0] & 0xffff0000u) | odd;
    if (!odd) {
        uint16_t x = (wram_rd32(s, 0xfc00) >> 16) - (9 << 7);
        uint16_t zoom = (wram_rd32(s, 0xfc90) >> 16) + 0x100;
        s->wram[0xfc00] = x >> 8;
        s->wram[0xfc01] = x;
        for (unsigned i = 0; i < 18; ++i) {
            s->wram[0xfc90 + i * 2] = zoom >> 8;
            s->wram[0xfc91 + i * 2] = zoom;
        }
        d[0] |= zoom;
        d[1] = (d[1] & 0xffff0000u) | x;
        d[7] = 0xffff;
        a[0] = 0x10fcb4;
        if (zoom == 0x0fff) {
            s->wram[0xfcda] = s->wram[0xfcdb] = 0;
            s->wram[0xfcdd] = 10;
            s->wram[0xfcd9] = 2;
            cycles = 676;
            instructions = 67;
        }
    }
    ng_bios_hle_set_regs(m, d, a);
    ng_bios_hle_work(m, cycles, instructions);
    ng_set_pc(m, 0xc17e4c);
}

static void logo_highlight_palette(NgMachine *m);

/* Phases 2, 6 and 8 hold the current logo until the timer expires. */
static void logo_hold(NgMachine *m)
{
    NgState *s = ng_state(m);
    uint32_t d[8], a[8];
    ng_bios_hle_regs(m, d, a);
    if (s->wram[0xfcd9] == 8 && s->wram[0xfce7]) {
        logo_highlight_palette(m);
        ng_bios_hle_work(m, 184, 15);
    }
    /* The dispatch table index remains live until the next IRQ. */
    d[0] = (d[0] & 0xffff0000u) | (s->wram[0xfcd9] << 2);
    ng_bios_hle_set_regs(m, d, a);
    uint16_t remaining = (wram_rd32(s, 0xfcdc) >> 16) - 1;
    s->wram[0xfcdc] = remaining >> 8;
    s->wram[0xfcdd] = remaining;
    if (remaining) {
        ng_bios_hle_work(m, 188, 15);
    } else if (s->wram[0xfcd9] == 8) {
        /* The final hold exits directly to SYSTEM_RETURN via the dispatch JSR. */
        a[0] = 0xc18208;
        a[7] -= 4;
        wram_wr32(s, a[7] & 0xffff, 0xc17ec6);
        ng_bios_hle_set_regs(m, d, a);
        ng_bios_hle_work(m, 240, 20);
        ng_set_pc(m, 0xc112d2);
        return;
    } else if (++s->wram[0xfcd9] == 7) {
        /* Reset both the palette index and the timer for the next ramp. */
        wram_wr32(s, 0xfcda, 0);
        ng_bios_hle_work(m, 234, 18);
    } else {
        ng_bios_hle_work(m, 202, 16);
    }
    ng_set_pc(m, 0xc17e4c);
}

/* Apply the queued grayscale ramp one VBlank after each vertical zoom step. */
static void logo_palette(NgMachine *m, unsigned *cycles, unsigned *instructions)
{
    NgState *s = ng_state(m);
    if (s->wram[0xfce7]) {
        unsigned level = s->wram[0xfcdb] - 1;
        if (level && level < 32) {
            unsigned gray[5];
            if (level < 16) {
                gray[0] = level;
                gray[1] = 7 + level / 2 + (level == 15);
                gray[2] = 23;
                gray[3] = level <= 4 ? 27 : level <= 7 ? 26 : 33 - level + (level == 15);
                gray[4] = 30 - level + (level >= 6) + (level == 15);
            } else {
                /* Reverse the contrast as the second strip grows. */
                unsigned step = level - 16;
                gray[0] = step < 13 ? 17 + step : 30;
                gray[1] = step < 3 ? 17 : step < 7 ? 17 + (step - 1) / 2 :
                          step < 13 ? 13 + step : 26;
                gray[2] = 23 - (step >= 3) - (step >= 8) - (step == 15);
                gray[3] = 19 - step / 2 + (step == 6) - (step >= 11);
                gray[4] = 17 - step - (step >= 14) - (step == 15);
            }
            for (unsigned i = 0; i < 5; ++i) {
                unsigned color = (gray[i] >> 1) * 0x111 | (gray[i] & 1) * 0x7000;
                ng_bios_hle_palette_write(m, 0xf1 + i, color);
                if (i == 4) ng_bios_hle_palette_write(m, 0xfff, color);
            }
        }
        s->wram[0xfce7] = 0;
        *cycles += 184;
        *instructions += 15;
    }
}

static uint16_t logo_rgb(unsigned r, unsigned g, unsigned b)
{
    return ((r & 1) << 14) | ((g & 1) << 13) | ((b & 1) << 12) |
           ((r >> 1) << 8) | ((g >> 1) << 4) | (b >> 1);
}

static void logo_highlight_palette(NgMachine *m)
{
    NgState *s = ng_state(m);
    unsigned n = s->wram[0xfcdb];
    unsigned flash = n < 8 || n > 12 ? 0 : n <= 10 ? n - 7 : 13 - n;
    unsigned blue = n <= 5 ? 2 + 3*n : n <= 7 ? 5*n - 8 :
                    n <= 13 ? 31 : n == 16 ? 29 : 30;
    unsigned green = n < 8 ? 0 : n == 8 ? 5 : n == 9 ? 8 : n == 10 ? 18 :
                     n == 11 ? 30 : n == 16 ? 13 : 44 - 2*n;
    ng_bios_hle_palette_write(m, 0xf1, logo_rgb(flash == 3 ? 26 : flash == 2 ? 29 : 30, 30, flash ? 31 : 30));
    ng_bios_hle_palette_write(m, 0xf2, logo_rgb(26 - flash, 26, 26 + flash));
    ng_bios_hle_palette_write(m, 0xf3, flash == 3 ? logo_rgb(17, 20, 23) : logo_rgb(20, 20, 20));
    ng_bios_hle_palette_write(m, 0xf4, flash == 3 ? logo_rgb(8, 11, 14) : logo_rgb(11, 11, 11));
    ng_bios_hle_palette_write(m, 0xf5, logo_rgb(0, green, blue));
    ng_bios_hle_palette_write(m, 0xfff, 0);
    s->wram[0xfce7] = 0;
}

/* Sweep a blue highlight across the grayscale logo, keeping the backdrop black. */
static void logo_highlight(NgMachine *m)
{
    NgState *s = ng_state(m);
    uint32_t d[8], a[8];
    ng_bios_hle_regs(m, d, a);
    unsigned tick = ++s->wram[0xfcdd];
    unsigned cycles = 208, instructions = 18;
    unsigned result = tick & 1;
    if (s->wram[0xfce7]) {
        logo_highlight_palette(m);
        cycles += 184;
        instructions += 15;
    }
    if (!result) {
        unsigned level = s->wram[0xfcdb]++;
        result = level + 1;
        wram_wr32(s, 0xfce8, 0xc1f1be + 12 * level);
        wram_wr32(s, 0xf2f8, 0xc181d2);
        s->wram[0xfce7] = 1;
        d[1] = (d[1] & 0xffff0000u) | 12;
        cycles = 426;
        instructions = 33;
        if (result == 16) {
            ng_bios_hle_video_write(m, 0, 0x7469);
            ng_bios_hle_video_write(m, 2, 0x007b);
            s->wram[0xfcdd] = 180;
            s->wram[0xfcd9] = 8;
            cycles = 532;
            instructions = 39;
        }
    }
    d[0] = (d[0] & 0xffff0000u) | result;
    ng_bios_hle_set_regs(m, d, a);
    ng_bios_hle_work(m, cycles, instructions);
}

/* Queue one two-tile FIX column every fourth VBlank. */
static void logo_reveal(NgMachine *m)
{
    NgState *s = ng_state(m);
    uint32_t d[8], a[8];
    ng_bios_hle_regs(m, d, a);
    unsigned tick = ++s->wram[0xfcdd];
    unsigned cycles = 208, instructions = 17;
    logo_palette(m, &cycles, &instructions);
    unsigned result = tick & 3;
    if (!result) {
        uint32_t cursor = wram_rd32(s, 0xfdbe);
        uint32_t source = wram_rd32(s, 0xfce2);
        unsigned dest = wram_rd32(s, 0xfce0) >> 16;
        wram_wr32(s, cursor, 0);
        wram_wr32(s, cursor + 4, 0x03010002);
        wram_wr32(s, cursor + 8, 0x01020003);
        wram_wr32(s, cursor + 12, (dest << 16) | 4);
        wram_wr32(s, cursor + 16, source);
        s->wram[(cursor + 20) & 0xffff] = s->wram[(cursor + 21) & 0xffff] = 0;
        wram_wr32(s, 0xfdbe, cursor + 22);
        wram_wr32(s, 0xfce2, source + 4);
        result = ++s->wram[0xfcdf];
        dest = result == 15 ? 0x7192 : dest + 32;
        s->wram[0xfce0] = dest >> 8;
        s->wram[0xfce1] = dest;
        cycles = 522;
        instructions = 38;
        if (result == 15) {
            cycles += 14;
            ++instructions;
        } else if (result == 32) {
            s->wram[0xfcd9] = 6;
            s->wram[0xfcdd] = 20;
            cycles += 30;
            instructions += 2;
        }
    }
    d[0] = (d[0] & 0xffff0000u) | result;
    ng_bios_hle_set_regs(m, d, a);
    ng_bios_hle_work(m, cycles, instructions);
}

static void logo_vertical_zoom(NgMachine *m, int growing)
{
    NgState *s = ng_state(m);
    uint32_t d[8], a[8];
    ng_bios_hle_regs(m, d, a);
    unsigned tick = ++s->wram[0xfcdd];
    unsigned cycles = 208, instructions = 17;
    logo_palette(m, &cycles, &instructions);
    d[0] = (d[0] & 0xffff0000u) | (tick & 1);
    if (!(tick & 1)) {
        unsigned level = s->wram[0xfcdb]++;
        d[0] = 0xc1f03e + 12 * level;
        d[1] = (d[1] & 0xffff0000u) | 12;
        wram_wr32(s, 0xfce8, d[0]);
        s->wram[0xfce7] = 1;
        wram_wr32(s, 0xf2f8, growing ? 0xc180ee : 0xc18094);
        wram_wr32(s, 0xf2f4, 0xc18304);
        if (growing) {
            ++s->wram[0xfc6c];
            unsigned zoom = s->wram[0xfcb5];
            cycles = zoom ? 510 : 516;
            instructions = zoom ? 38 : 39;
            zoom = zoom ? zoom + 16 : 15;
            s->wram[0xfcb5] = zoom;
            d[0] = (d[0] & 0xffffff00u) | zoom;
            if (zoom == 255) {
                s->wram[0xfcdd] = 0;
                s->wram[0xfcd9] = 5;
                cycles = 540;
                instructions = 40;
            }
        } else {
            --s->wram[0xfc48];
            s->wram[0xfc91] -= 16;
            cycles = 480;
            instructions = 34;
            if (s->wram[0xfc91] >= 0xf0) {
                s->wram[0xfcb4] = 15;
                s->wram[0xfcb5] = 0;
                s->wram[0xfc6c] = s->wram[0xfc48];
                s->wram[0xfc6d] = s->wram[0xfc49];
                s->wram[0xfc48] = 0x64;
                s->wram[0xfc24] = 8;
                s->wram[0xfc25] = 0;
                s->wram[0xfcd9] = 4;
                wram_wr32(s, 0xfcdc, 0);
                s->wram[0xfce0] = 0x71;
                s->wram[0xfce1] = 0xb0;
                wram_wr32(s, 0xfce2, 0xc1f34a);
                cycles = 634;
                instructions = 43;
            }
        }
    }
    ng_bios_hle_set_regs(m, d, a);
    ng_bios_hle_work(m, cycles, instructions);
}

/* Two BIOS routines the guest code calls, served one instruction at a time so that interrupts land where they
 * would, with the same stack contents and flags. Addresses and times are those of the 68000 code they stand for.
 *   $C1870C  set the VBlank request $10FE8C and wait until SYSTEM_INT1 clears it
 *   $C184EC  a fixed delay: five nested calls into a run of six idle steps */
static int bios_routine(NgMachine *m, uint32_t pc)
{
    NgState *s = ng_state(m);
    uint32_t d[8], a[8];
    unsigned cycles = 0, instructions = 0;
    /* The synthetic fetch is a placeholder. Report the instruction served here. */
    uint16_t opcode;
    switch (pc) {
    case 0xc1870c:
    case 0xc18714: {
        const uint16_t sr = ng_bios_hle_sr(m) & ~0x0fu;
        if (pc == 0xc1870c) {
            opcode = 0x13fc;
            s->wram[0xfe8c] = 1;
            ng_bios_hle_set_sr(m, sr);
            ng_set_pc(m, 0xc18714);
            BR(20);
        } else {
            opcode = 0x4a39;
            const uint8_t flag = s->wram[0xfe8c];
            ng_bios_hle_set_sr(m, sr | (!flag ? 4u : flag & 0x80 ? 8u : 0u));
            ng_set_pc(m, 0xc1871a);
            BR(16);
        }
        break;
    }
    case 0xc1871a:
        opcode = 0x66f8;
        if (ng_bios_hle_sr(m) & 4u) { ng_set_pc(m, 0xc1871c); BR(8); }
        else { ng_set_pc(m, 0xc18714); BR(10); }
        break;
    case 0xc1871c: case 0xc1850c:
        opcode = 0x4e75;
        ng_bios_hle_return(m);
        BR(16);
        break;
    case 0xc184ec: case 0xc184f0: case 0xc184f4: case 0xc184f8: case 0xc184fc:
        opcode = 0x6100;
        ng_bios_hle_regs(m, d, a);
        a[7] -= 4;
        wram_wr32(s, a[7] & 0xffff, pc + 4);
        ng_bios_hle_set_regs(m, d, a);
        ng_set_pc(m, pc < 0xc184f4 ? 0xc184f8 : 0xc18500);
        BR(18);
        break;
    default:
        if (pc < 0xc18500 || pc > 0xc1850a || (pc & 1)) return 0;
        opcode = 0x4e71;
        ng_set_pc(m, pc + 2);
        BR(4);
        break;
    }
    ng_bios_hle_set_opcode(m, opcode);
    ng_bios_hle_work(m, cycles, instructions);
    return 1;
}

/* A word written to the VRAM port `addr` ($3C0000-$3C000D): address, data or modulo. */
static void video_port_write(NgMachine *m, uint32_t addr, uint16_t value)
{
    ng_bios_hle_video_write(m, addr & 14, value);
}

/* jsr (d16,PC) at `pc`: the return address goes under the caller's stack. */
static void bios_jsr(NgState *s, uint32_t a[8], uint32_t pc)
{
    a[7] = (a[7] - 4) & 0xffffff;
    wram_wr32(s, a[7] & 0xffff, pc + 4);
}

/* The VRAM fills, served like bios_routine: one 68000 instruction per call, with its registers, flags,
 * stack, port writes and time.  The launch hand-off calls $C13A3C, the logo calls FIX_CLEAR and LSP_1ST
 * from $C17F62, and a game reaches both through the call table ($C004C2, $C004C8).
 *   $C13A3C  the fix layer $7000..$74FF to tile $20, under the BIOS_USER_REQUEST latch $10FDC2
 *   $C1835E  FIX_CLEAR: the fix layer, $FF then $20, through the shared loop $C18392
 *   $C1839A  LSP_1ST: the sprite table $8000..$81FF with $FFF, 0 then $BE00, and $FF every other
 *            word of $0000..$003E */
static int bios_video(NgMachine *m, uint32_t pc)
{
    NgState *s = ng_state(m);
    uint32_t d[8], a[8];
    unsigned cycles = 0, instructions = 0;
    uint32_t next = 0;                 /* every case names the address that follows its words */
    int served = 1, rts = 0;
    ng_bios_hle_regs(m, d, a);
    switch (pc) {
    /* $C13A3C: a5 = $10F300, the BIOS work base */
    case 0xc13a3c: {                            /* addq.b #1,$AC2(a5) */
        uint16_t sr = ng_bios_hle_sr(m);
        uint8_t *latch = &s->wram[(a[5] + 0xac2) & 0xffff];
        *latch = (uint8_t)m68k_add_sr(&sr, *latch, 1, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x522D); next = 0xc13a40;
        break;
    }
    case 0xc13a40:                              /* move.l #$0010FF00,$ABE(a5) */
        wram_wr32(s, (a[5] + 0xabe) & 0xffff, 0x0010ff00);
        O(0x2B7C); next = 0xc13a48;
        break;
    case 0xc13a48: a[1] = 0x3c0002; O(0x43F9); next = 0xc13a4e; break;       /* lea $003C0002,a1 */
    case 0xc13a4e:                              /* move.w #$0001,$0002(a1): modulo 1 */
        video_port_write(m, a[1] + 2, 0x0001); O(0x337C); next = 0xc13a54;
        break;
    case 0xc13a54: d[0] = (d[0] & 0xffff0000u) | 0x0020; O(0x303C); next = 0xc13a58; break;   /* move.w #$0020,d0 */
    case 0xc13a58:                              /* move.w #$7000,-$0002(a1): address */
        video_port_write(m, a[1] - 2, 0x7000); O(0x337C); next = 0xc13a5e;
        break;
    case 0xc13a5e: d[7] = (d[7] & 0xffff0000u) | 0x04ff; O(0x3E3C); next = 0xc13a62; break;   /* move.w #$04FF,d7 */
    case 0xc13a62:                              /* move.b d0,$300001: the watchdog */
        ng_poke(m, 0x300001, (uint8_t)d[0]); O(0x13C0); next = 0xc13a68;
        break;
    case 0xc13a68: video_port_write(m, a[1], (uint16_t)d[0]); O(0x3280); next = 0xc13a6a; break;   /* move.w d0,(a1) */
    case 0xc13a6a:                              /* dbra d7,$C13A62 */
        d[7] = (d[7] & 0xffff0000u) | ((d[7] - 1) & 0xffff);
        if ((d[7] & 0xffff) != 0xffff) { next = 0xc13a62; BR(10); } else { next = 0xc13a6e; BR(14); }
        break;
    case 0xc13a6e: {                            /* subq.b #1,$AC2(a5) */
        uint16_t sr = ng_bios_hle_sr(m);
        uint8_t *latch = &s->wram[(a[5] + 0xac2) & 0xffff];
        *latch = (uint8_t)m68k_sub_sr(&sr, *latch, 1, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x532D); next = 0xc13a72;
        break;
    }
    case 0xc13a72: O(0x4E75); rts = 1; break;   /* rts */

    /* $C1835E: FIX_CLEAR */
    case 0xc1835e: a[0] = 0x3c0002; O(0x41F9); next = 0xc18364; break;       /* lea $003C0002,a0 */
    case 0xc18364:                              /* move.w #$0001,$0002(a0) */
        video_port_write(m, a[0] + 2, 0x0001); O(0x317C); next = 0xc1836a;
        break;
    case 0xc1836a:                              /* move.w #$7020,-$0002(a0) */
        video_port_write(m, a[0] - 2, 0x7020); O(0x317C); next = 0xc18370;
        break;
    case 0xc18370: d[0] = (d[0] & 0xffff0000u) | 0x00ff; O(0x303C); next = 0xc18374; break;   /* move.w #$00FF,d0 */
    case 0xc18374: d[1] = (d[1] & 0xffff0000u) | 0x04bf; O(0x323C); next = 0xc18378; break;   /* move.w #$04BF,d1 */
    case 0xc18378: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc18392; break;     /* jsr $C18392(pc) */
    case 0xc1837c: d[0] = (d[0] & 0xffff0000u) | 0x0020; O(0x303C); next = 0xc18380; break;   /* move.w #$0020,d0 */
    case 0xc18380: d[1] = (d[1] & 0xffff0000u) | 0x001f; O(0x323C); next = 0xc18384; break;   /* move.w #$001F,d1 */
    case 0xc18384: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc18392; break;     /* jsr $C18392(pc) */
    case 0xc18388:                              /* move.w #$7000,-$0002(a0) */
        video_port_write(m, a[0] - 2, 0x7000); O(0x317C); next = 0xc1838e;
        break;
    case 0xc1838e: d[1] = (d[1] & 0xffff0000u) | 0x001f; O(0x323C); next = 0xc18392; break;   /* move.w #$001F,d1: into the loop */

    /* $C18392: the shared fill loop */
    case 0xc18392:                              /* move.w d0,(a0) */
        video_port_write(m, a[0], (uint16_t)d[0]);
        ng_bios_hle_set_opcode(m, 0x3080);
        O(0x3080); next = 0xc18394;
        break;
    case 0xc18394:                              /* dbra d1,$C18392 */
        ng_bios_hle_set_opcode(m, 0x51c9);
        d[1] = (d[1] & 0xffff0000u) | ((d[1] - 1) & 0xffff);
        if ((d[1] & 0xffff) != 0xffff) { next = 0xc18392; BR(10); } else { next = 0xc18398; BR(14); }
        break;
    case 0xc18398:                              /* rts */
        ng_bios_hle_set_opcode(m, 0x4e75);
        O(0x4E75); rts = 1;
        break;

    /* $C1839A: LSP_1ST */
    case 0xc1839a: a[0] = 0x3c0002; O(0x41F9); next = 0xc183a0; break;       /* lea $003C0002,a0 */
    case 0xc183a0:                              /* move.w #$0001,$0002(a0) */
        video_port_write(m, a[0] + 2, 0x0001); O(0x317C); next = 0xc183a6;
        break;
    case 0xc183a6:                              /* move.w #$8000,-$0002(a0) */
        video_port_write(m, a[0] - 2, 0x8000); O(0x317C); next = 0xc183ac;
        break;
    case 0xc183ac: d[0] = (d[0] & 0xffff0000u) | 0x0fff; O(0x303C); next = 0xc183b0; break;   /* move.w #$0FFF,d0 */
    case 0xc183b0: d[1] = (d[1] & 0xffff0000u) | 0x01ff; O(0x323C); next = 0xc183b4; break;   /* move.w #$01FF,d1 */
    case 0xc183b4: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc18392; break;     /* jsr $C18392(pc) */
    case 0xc183b8: d[0] = 0; O(0x7000); next = 0xc183ba; break;               /* moveq #0,d0 */
    case 0xc183ba: d[1] = (d[1] & 0xffff0000u) | 0x01ff; O(0x323C); next = 0xc183be; break;   /* move.w #$01FF,d1 */
    case 0xc183be: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc18392; break;     /* jsr $C18392(pc) */
    case 0xc183c2: d[0] = (d[0] & 0xffff0000u) | 0xbe00; O(0x303C); next = 0xc183c6; break;   /* move.w #$BE00,d0 */
    case 0xc183c6: d[1] = (d[1] & 0xffff0000u) | 0x01ff; O(0x323C); next = 0xc183ca; break;   /* move.w #$01FF,d1 */
    case 0xc183ca: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc18392; break;     /* jsr $C18392(pc) */
    case 0xc183ce:                              /* move.w #$0000,-$0002(a0) */
        video_port_write(m, a[0] - 2, 0x0000); O(0x317C); next = 0xc183d4;
        break;
    case 0xc183d4: d[0] = (d[0] & 0xffff0000u) | 0x00ff; O(0x303C); next = 0xc183d8; break;   /* move.w #$00FF,d0 */
    case 0xc183d8:                              /* move.w #$0002,$0002(a0): modulo 2 */
        video_port_write(m, a[0] + 2, 0x0002); O(0x317C); next = 0xc183de;
        break;
    case 0xc183de: d[1] = 0x1f; O(0x721F); next = 0xc183e0; break;            /* moveq #$1F,d1 */
    case 0xc183e0: next = 0xc18392; BR(10); break;                           /* bra.s $C18392 */

    /* $C17F62: the logo's two calls */
    case 0xc17f62: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc1835e; break;     /* jsr FIX_CLEAR */
    case 0xc17f66: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc1839a; break;     /* jsr LSP_1ST */
    default:
        served = 0;
    }
    if (served) {
        ng_bios_hle_set_regs(m, d, a);
        if (rts) ng_bios_hle_return(m); else ng_set_pc(m, next);
        ng_bios_hle_work(m, cycles, instructions);
    }
    return served;
}

/* The sound exchanges of the BIOS, served like bios_routine: one 68000 instruction per call, with
 * its registers, flags, stack, bus accesses and time.
 *   $C11F94  publish a command: d5 to the backup RAM ($D00108) and the board latch $380021, d0 to
 *            the two output ports $3A001B/$3A0013
 *   $C11FB2  the send and its wait: read the reply $320000, exit if it is 1, else set $10FEDB and
 *            the SR to $2000; up to eight times, poke the watchdog while the reply is not 1 and the
 *            nibble counter $10FE8A has not moved by 4; then restore, run the $C184EC delay (the
 *            bios_routine port) and clear $10FEDB. */
static int bios_sound(NgMachine *m, uint32_t pc)
{
    NgState *s = ng_state(m);
    uint32_t d[8], a[8];
    unsigned cycles = 0, instructions = 0;
    uint32_t next = 0;                 /* every case names the address that follows its words */
    int served = 1, rts = 0;
    ng_bios_hle_regs(m, d, a);
    switch (pc) {
    /* $C11F94: the publisher */
    case 0xc11f94: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc11fb2; break;   /* jsr $C11FB2(pc) */
    case 0xc11f98: {                            /* move.b d5,$00D00108 */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0xd00108, (uint8_t)d[5]);
        m68k_logic_sr(&sr, d[5], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C5); next = 0xc11f9e;
        break;
    }
    case 0xc11f9e: {                            /* move.b d5,$00380021 */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x380021, (uint8_t)d[5]);
        m68k_logic_sr(&sr, d[5], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C5); next = 0xc11fa4;
        break;
    }
    case 0xc11fa4: {                            /* move.b d0,$003A001B */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x3a001b, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc11faa;
        break;
    }
    case 0xc11faa: {                            /* move.b d0,$003A0013 */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x3a0013, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc11fb0;
        break;
    }
    case 0xc11fb0: O(0x4E75); rts = 1; break;   /* rts */

    /* $C11FB2: the send and its wait */
    case 0xc11fb2: {                            /* move.b $00320000,d0: the sound reply */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t reply = (uint8_t)ng_bios_hle_peek(m, 0x320000, 1);
        d[0] = (d[0] & 0xffffff00u) | reply;
        m68k_logic_sr(&sr, reply, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1039); next = 0xc11fb8;
        break;
    }
    case 0xc11fb8: {                            /* subq.b #1,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffffff00u) | m68k_sub_sr(&sr, d[0], 1, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x5300); next = 0xc11fba;
        break;
    }
    case 0xc11fba:                              /* beq.w $C12010 */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 7)) { next = 0xc12010; BR(10); }
        else { next = 0xc11fbe; BR(12); }
        break;
    case 0xc11fbe:                              /* move sr,-(a7) */
        a[7] = (a[7] - 2) & 0xffffff;
        s->wram[a[7] & 0xffff] = (uint8_t)(ng_bios_hle_sr(m) >> 8);
        s->wram[(a[7] + 1) & 0xffff] = (uint8_t)ng_bios_hle_sr(m);
        O(0x40E7); next = 0xc11fc0;
        break;
    case 0xc11fc0: {                            /* move.l d1,-(a7) */
        uint16_t sr = ng_bios_hle_sr(m);
        a[7] = (a[7] - 4) & 0xffffff;
        wram_wr32(s, a[7] & 0xffff, d[1]);
        m68k_logic_sr(&sr, d[1], 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x2F01); next = 0xc11fc2;
        break;
    }
    case 0xc11fc2: {                            /* move.b #$01,$0010FEDB */
        uint16_t sr = ng_bios_hle_sr(m);
        s->wram[0xfedb] = 1;
        m68k_logic_sr(&sr, 1, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13FC); next = 0xc11fca;
        break;
    }
    case 0xc11fca:                              /* move #$2000,sr */
        ng_bios_hle_set_sr(m, 0x2000);
        ng_bios_hle_regs(m, d, a);             /* a changed S bit swaps the stack pointers */
        O(0x46FC); next = 0xc11fce;
        break;
    case 0xc11fce: {                            /* move.w #$0007,d1 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[1] = (d[1] & 0xffff0000u) | 0x0007;
        m68k_logic_sr(&sr, d[1], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x323C); next = 0xc11fd2;
        break;
    }
    case 0xc11fd2: {                            /* swap d1 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[1] = d[1] << 16 | d[1] >> 16;
        m68k_logic_sr(&sr, d[1], 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x4841); next = 0xc11fd4;
        break;
    }
    case 0xc11fd4: {                            /* move.w $0010FE8A,d1: the nibble counter */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint16_t count = (uint16_t)(s->wram[0xfe8a] << 8 | s->wram[0xfe8b]);
        d[1] = (d[1] & 0xffff0000u) | count;
        m68k_logic_sr(&sr, count, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3239); next = 0xc11fda;
        break;
    }
    case 0xc11fda: {                            /* addq.w #4,d1 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[1] = (d[1] & 0xffff0000u) | m68k_add_sr(&sr, d[1], 4, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x5841); next = 0xc11fdc;
        break;
    }
    case 0xc11fdc: {                            /* move.b #$01,$00320000: the sound command latch */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x320000, 1);
        m68k_logic_sr(&sr, 1, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13FC); next = 0xc11fe4;
        break;
    }
    case 0xc11fe4: {                            /* move.b d0,$00300001: the watchdog */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x300001, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc11fea;
        break;
    }
    case 0xc11fea: {                            /* move.b $00320000,d0: the sound reply */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t reply = (uint8_t)ng_bios_hle_peek(m, 0x320000, 1);
        d[0] = (d[0] & 0xffffff00u) | reply;
        m68k_logic_sr(&sr, reply, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1039); next = 0xc11ff0;
        break;
    }
    case 0xc11ff0: {                            /* subq.b #1,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffffff00u) | m68k_sub_sr(&sr, d[0], 1, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x5300); next = 0xc11ff2;
        break;
    }
    case 0xc11ff2:                              /* beq.s $C12002 */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 7)) { next = 0xc12002; BR(10); }
        else { next = 0xc11ff4; BR(8); }
        break;
    case 0xc11ff4: {                            /* cmp.w $0010FE8A,d1 */
        uint16_t sr = ng_bios_hle_sr(m);
        m68k_cmp_sr(&sr, d[1], s->wram[0xfe8a] << 8 | s->wram[0xfe8b], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xB279); next = 0xc11ffa;
        break;
    }
    case 0xc11ffa:                              /* bne.s $C11FE4 */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 6)) { next = 0xc11fe4; BR(10); }
        else { next = 0xc11ffc; BR(8); }
        break;
    case 0xc11ffc: {                            /* swap d1 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[1] = d[1] << 16 | d[1] >> 16;
        m68k_logic_sr(&sr, d[1], 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x4841); next = 0xc11ffe;
        break;
    }
    case 0xc11ffe: {                            /* dbra d1,$C11FD2 */
        const uint16_t v = (uint16_t)(d[1] - 1);
        d[1] = (d[1] & 0xffff0000u) | v;
        if (v != 0xffff) { next = 0xc11fd2; BR(10); } else { next = 0xc12002; BR(14); }
        break;
    }
    case 0xc12002: {                            /* move.l (a7)+,d1 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[1] = wram_rd32(s, a[7] & 0xffff);
        a[7] = (a[7] + 4) & 0xffffff;
        m68k_logic_sr(&sr, d[1], 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x221F); next = 0xc12004;
        break;
    }
    case 0xc12004: {                            /* move (a7)+,sr */
        const uint16_t saved = (uint16_t)(s->wram[a[7] & 0xffff] << 8 | s->wram[(a[7] + 1) & 0xffff]);
        a[7] = (a[7] + 2) & 0xffffff;
        ng_bios_hle_set_regs(m, d, a);         /* the pop lands before the S bit can swap the stacks */
        ng_bios_hle_set_sr(m, saved);
        ng_bios_hle_regs(m, d, a);
        O(0x46DF); next = 0xc12006;
        break;
    }
    case 0xc12006:                              /* bsr.w $C184EC: the delay, already in bios_routine */
        a[7] = (a[7] - 4) & 0xffffff;
        wram_wr32(s, a[7] & 0xffff, pc + 4);
        O(0x6100); next = 0xc184ec;
        break;
    case 0xc1200a: {                            /* clr.b $0010FEDB */
        uint16_t sr = ng_bios_hle_sr(m);
        s->wram[0xfedb] = 0;
        m68k_logic_sr(&sr, 0, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x4239); next = 0xc12010;
        break;
    }
    case 0xc12010: O(0x4E75); rts = 1; break;   /* rts */
    default:
        served = 0;
    }
    if (served) {
        ng_bios_hle_set_regs(m, d, a);
        if (rts) ng_bios_hle_return(m); else ng_set_pc(m, next);
        ng_bios_hle_work(m, cycles, instructions);
    }
    return served;
}

/* The bus outside the ports, as the interpreter reaches it: work RAM and the backup RAM byte by byte (a backup
 * RAM write needs the $40 bit of $3A0006), a long as two words, everything else through the board. */
static uint32_t hle_bus_read(NgMachine *m, uint32_t addr, unsigned n)
{
    const uint8_t *ram = (addr >> 20) == 1 ? ng_state(m)->wram : (addr >> 20) == 0xd ? ng_state(m)->sram : NULL;
    if (n == 4) return hle_bus_read(m, addr, 2) << 16 | hle_bus_read(m, addr + 2, 2);
    if (ram) return n == 1 ? ram[addr & 0xffff] : (uint32_t)(ram[addr & 0xffff] << 8 | ram[(addr + 1) & 0xffff]);
    return ng_bios_hle_peek(m, addr, n);
}

static void hle_bus_write(NgMachine *m, uint32_t addr, unsigned n, uint32_t value)
{
    NgState *s = ng_state(m);
    if (n == 4) {
        hle_bus_write(m, addr, 2, value >> 16);
        hle_bus_write(m, addr + 2, 2, value);
        return;
    }
    if ((addr >> 20) == 1 || ((addr >> 20) == 0xd && (s->sys & 0x40))) {
        uint8_t *ram = (addr >> 20) == 1 ? s->wram : s->sram;
        const uint32_t off = addr & 0xffff;
        if (n == 2) ram[off] = (uint8_t)(value >> 8);
        ram[(off + n - 1) & 0xffff] = (uint8_t)value;
        return;
    }
    if (n == 2) ng_poke(m, addr, (uint8_t)(value >> 8));
    ng_poke(m, addr + n - 1, (uint8_t)value);
}

/* The call table at $C124E6 of the BIOS, read by the found-slot path of the scan: one header per slot,
 * $C0 bytes apart in the backup RAM. */
static const uint32_t header_slot_table[8] = {
    0x00d09520, 0x00d095e0, 0x00d096a0, 0x00d09760, 0x00d09820, 0x00d098e0, 0x00d099a0, 0x00d09a60,
};

/* The cartridge header tables in the backup RAM, served like bios_routine: one 68000 instruction per call,
 * with its registers, flags, stack, bus accesses and time.  a4 is the 64 KiB backup RAM ($D08000, mirrored),
 * a2 the slot table at $D00124, $D00109 the slot counter.
 *   $C121D6  the scan: for every slot, a free one has its first two bytes at 0 and its third below $80; the
 *            first one found is prepared (calls to $C12506, $C12592, $C125A4, $C1255A and $C1253E, which the
 *            image does not hold: only the jump is served), then the sound is told ($C11F94) and the 16 bytes
 *            the table at $C124E6 points to are copied to $D002A0 + slot * 16; a slot whose third byte is $80
 *            is cleared when its number is below the counter; a free slot is counted in $D00109
 *   $C122D8  the 16 bytes at $A84 (a5) of the work RAM to $D00220 + slot * 16
 *   $C12322  the header at $D00320 + ror.w(table, 4): the `size` ($112) bytes the vector $10E points to,
 *            one byte per lap with the watchdog */
static int bios_cart_header(NgMachine *m, uint32_t pc)
{
    NgState *s = ng_state(m);
    uint32_t d[8], a[8];
    unsigned cycles = 0, instructions = 0;
    uint32_t next = 0;                 /* every case names the address that follows its words */
    int served = 1, rts = 0;
    ng_bios_hle_regs(m, d, a);
    switch (pc) {
    /* $C121D6: the scan */
    case 0xc121d6: a[4] = 0xd08000; O(0x49F9); next = 0xc121dc; break;       /* lea $00D08000,a4 */
    case 0xc121dc: a[2] = (a[4] - 0x7edc) & 0xffffff; O(0x45EC); next = 0xc121e0; break;   /* lea -$7EDC(a4),a2 */
    case 0xc121e0: {                            /* move.b d0,$003A001D */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x3a001d, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc121e6;
        break;
    }
    case 0xc121e6: d[5] = 0; O(0x7A00); next = 0xc121e8; break;              /* moveq #0,d5 */
    case 0xc121e8: {                            /* move.b -$7EF7(a4),d5: the slot counter $D00109 */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = (uint8_t)hle_bus_read(m, a[4] - 0x7ef7, 1);
        d[5] = (d[5] & 0xffffff00u) | v;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1A2C); next = 0xc121ec;
        break;
    }
    case 0xc121ec: {                            /* move.w d5,d6 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[6] = (d[6] & 0xffff0000u) | (d[5] & 0xffff);
        m68k_logic_sr(&sr, d[6], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3C05); next = 0xc121ee;
        break;
    }
    case 0xc121ee: {                            /* lsl.w #$2,d6 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[6] = (d[6] & 0xffff0000u) | m68k_shift_sr(&sr, 1, 1, d[6], 2, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xE54E); next = 0xc121f0;
        break;
    }
    case 0xc121f0: {                            /* tst.w (a2,d6.w) */
        uint16_t sr = ng_bios_hle_sr(m);
        m68k_logic_sr(&sr, hle_bus_read(m, a[2] + (int16_t)d[6], 2), 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x4A72); next = 0xc121f4;
        break;
    }
    case 0xc121f4:                              /* beq.w $C122B2 */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 7)) { next = 0xc122b2; BR(10); }
        else { next = 0xc121f8; BR(12); }
        break;
    case 0xc121f8: {                            /* tst.w $0002(a2,d6.w) */
        uint16_t sr = ng_bios_hle_sr(m);
        m68k_logic_sr(&sr, hle_bus_read(m, a[2] + (int16_t)d[6] + 2, 2), 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x4A72); next = 0xc121fc;
        break;
    }
    case 0xc121fc:                              /* bpl.w $C122B2 */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 10)) { next = 0xc122b2; BR(10); }
        else { next = 0xc12200; BR(12); }
        break;
    case 0xc12200: {                            /* cmpi.b #$80,$0002(a2,d6.w) */
        uint16_t sr = ng_bios_hle_sr(m);
        m68k_cmp_sr(&sr, hle_bus_read(m, a[2] + (int16_t)d[6] + 2, 1), 0x80, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x0C32); next = 0xc12206;
        break;
    }
    case 0xc12206:                              /* beq.w $C122C8 */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 7)) { next = 0xc122c8; BR(10); }
        else { next = 0xc1220a; BR(12); }
        break;

    /* $C1220A: a free slot: the first byte of its table row that is not taken */
    case 0xc1220a: d[0] = 0; O(0x7000); next = 0xc1220c; break;              /* moveq #0,d0 */
    case 0xc1220c: d[7] = 0; O(0x7E00); next = 0xc1220e; break;              /* moveq #0,d7 */
    case 0xc1220e: {                            /* cmp.b $0003(a2,d7.w),d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        m68k_cmp_sr(&sr, d[0], hle_bus_read(m, a[2] + (int16_t)d[7] + 3, 1), 1);
        ng_bios_hle_set_sr(m, sr);
        O(0xB032); next = 0xc12212;
        break;
    }
    case 0xc12212:                              /* beq.s $C1221E */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 7)) { next = 0xc1221e; BR(10); }
        else { next = 0xc12214; BR(8); }
        break;
    case 0xc12214: {                            /* addq.w #$4,d7 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[7] = (d[7] & 0xffff0000u) | m68k_add_sr(&sr, d[7], 4, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x5847); next = 0xc12216;
        break;
    }
    case 0xc12216: {                            /* cmpi.w #$20,d7 */
        uint16_t sr = ng_bios_hle_sr(m);
        m68k_cmp_sr(&sr, d[7], 0x20, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x0C47); next = 0xc1221a;
        break;
    }
    case 0xc1221a:                              /* beq.s $C12222 */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 7)) { next = 0xc12222; BR(10); }
        else { next = 0xc1221c; BR(8); }
        break;
    case 0xc1221c: next = 0xc1220e; BR(10); break;                          /* bra.s $C1220E */
    case 0xc1221e: {                            /* addq.w #$1,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | m68k_add_sr(&sr, d[0], 1, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x5240); next = 0xc12220;
        break;
    }
    case 0xc12220: next = 0xc1220c; BR(10); break;                          /* bra.s $C1220C */
    case 0xc12222: {                            /* move.w d0,$0002(a2,d6.w) */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[2] + (int16_t)d[6] + 2, 2, d[0]);
        m68k_logic_sr(&sr, d[0], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3580); next = 0xc12226;
        break;
    }
    case 0xc12226: a[0] = (a[4] - 0x7ee6) & 0xffffff; O(0x41EC); next = 0xc1222a; break;   /* lea -$7EE6(a4),a0 */
    case 0xc1222a: {                            /* clr.b (a0,d0.w) */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[0] + (int16_t)d[0], 1, 0);
        m68k_logic_sr(&sr, 0, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x4230); next = 0xc1222e;
        break;
    }
    case 0xc1222e: {                            /* move.w d0,d4 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[4] = (d[4] & 0xffff0000u) | (d[0] & 0xffff);
        m68k_logic_sr(&sr, d[4], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3800); next = 0xc12230;
        break;
    }
    case 0xc12230:                              /* jsr $C12506(pc): not in the image */
        bios_jsr(s, a, pc); O(0x4EBA); next = 0xc12506;
        break;
    case 0xc12234: a[1] = a[0]; O(0x2248); next = 0xc12236; break;           /* movea.l a0,a1 */
    case 0xc12236: d[0] = 0; O(0x7000); next = 0xc12238; break;              /* moveq #0,d0 */
    case 0xc12238: {                            /* move.w #$008F,d7 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[7] = (d[7] & 0xffff0000u) | 0x008f;
        m68k_logic_sr(&sr, d[7], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3E3C); next = 0xc1223c;
        break;
    }
    case 0xc1223c: {                            /* move.l d0,(a1)+ */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[1], 4, d[0]);
        a[1] = (a[1] + 4) & 0xffffff;
        m68k_logic_sr(&sr, d[0], 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x22C0); next = 0xc1223e;
        break;
    }
    case 0xc1223e: {                            /* dbra d7,$C1223C */
        const uint16_t v = (uint16_t)(d[7] - 1);
        d[7] = (d[7] & 0xffff0000u) | v;
        if (v != 0xffff) { next = 0xc1223c; BR(10); } else { next = 0xc12242; BR(14); }
        break;
    }
    case 0xc12242:                              /* jsr $C12592(pc): not in the image */
        bios_jsr(s, a, pc); O(0x4EBA); next = 0xc12592;
        break;
    case 0xc12246: {                            /* move.w d4,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | (d[4] & 0xffff);
        m68k_logic_sr(&sr, d[0], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3004); next = 0xc12248;
        break;
    }
    case 0xc12248: {                            /* lsl.w #$4,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | m68k_shift_sr(&sr, 1, 1, d[0], 4, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xE948); next = 0xc1224a;
        break;
    }
    case 0xc1224a: a[0] = (a[4] + 0x1b20) & 0xffffff; O(0x41EC); next = 0xc1224e; break; /* lea $1B20(a4),a0 */
    case 0xc1224e:                              /* jsr $C125A4(pc): not in the image */
        bios_jsr(s, a, pc); O(0x4EBA); next = 0xc125a4;
        break;
    case 0xc12252: {                            /* move.w d4,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | (d[4] & 0xffff);
        m68k_logic_sr(&sr, d[0], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3004); next = 0xc12254;
        break;
    }
    case 0xc12254:                              /* jsr $C1255A(pc): not in the image */
        bios_jsr(s, a, pc); O(0x4EBA); next = 0xc1255a;
        break;
    case 0xc12258: d[7] = 0x17; O(0x7E17); next = 0xc1225a; break;           /* moveq #$17,d7 */
    case 0xc1225a: {                            /* clr.l (a0)+ */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[0], 4, 0);
        a[0] = (a[0] + 4) & 0xffffff;
        m68k_logic_sr(&sr, 0, 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x4298); next = 0xc1225c;
        break;
    }
    case 0xc1225c: {                            /* dbra d7,$C1225A */
        const uint16_t v = (uint16_t)(d[7] - 1);
        d[7] = (d[7] & 0xffff0000u) | v;
        if (v != 0xffff) { next = 0xc1225a; BR(10); } else { next = 0xc12260; BR(14); }
        break;
    }
    case 0xc12260: {                            /* move.w d4,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | (d[4] & 0xffff);
        m68k_logic_sr(&sr, d[0], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3004); next = 0xc12262;
        break;
    }
    case 0xc12262:                              /* jsr $C1253E(pc): not in the image */
        bios_jsr(s, a, pc); O(0x4EBA); next = 0xc1253e;
        break;
    case 0xc12266: {                            /* clr.l (a0) */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[0], 4, 0);
        m68k_logic_sr(&sr, 0, 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x4290); next = 0xc1226a;
        break;
    }
    case 0xc1226a: {                            /* add.w d4,d4 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[4] = (d[4] & 0xffff0000u) | m68k_add_sr(&sr, d[4], d[4], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xD844); next = 0xc1226c;
        break;
    }
    case 0xc1226c: a[0] = 0xc124e6; O(0x41FA); next = 0xc12270; break;       /* lea $C124E6(pc),a0 */
    case 0xc12270: {                            /* movea.l (a0,d4.w),a0: the header of the slot */
        const int16_t index = (int16_t)d[4];
        a[0] = index >= 0 && index < (int16_t)(4 * 8) ? header_slot_table[index >> 2] : hle_bus_read(m, a[0] + index, 4);
        O(0x2070); next = 0xc12274;
        break;
    }
    case 0xc12274: d[0] = 0; O(0x7000); next = 0xc12276; break;              /* moveq #0,d0 */
    case 0xc12276: {                            /* move.w #$002F,d7 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[7] = (d[7] & 0xffff0000u) | 0x002f;
        m68k_logic_sr(&sr, d[7], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3E3C); next = 0xc1227a;
        break;
    }
    case 0xc1227a: {                            /* move.l d0,(a0)+ */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[0], 4, d[0]);
        a[0] = (a[0] + 4) & 0xffffff;
        m68k_logic_sr(&sr, d[0], 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x22C0); next = 0xc1227c;
        break;
    }
    case 0xc1227c: {                            /* dbra d7,$C1227A */
        const uint16_t v = (uint16_t)(d[7] - 1);
        d[7] = (d[7] & 0xffff0000u) | v;
        if (v != 0xffff) { next = 0xc1227a; BR(10); } else { next = 0xc12280; BR(14); }
        break;
    }
    case 0xc12280:                              /* jsr $C11F94(pc): the sound, bios_sound */
        bios_jsr(s, a, pc); O(0x4EBA); next = 0xc11f94;
        break;
    case 0xc12284: d[0] = 0; O(0x7000); next = 0xc12286; break;              /* moveq #0,d0 */
    case 0xc12286: {                            /* move.b $00C00401,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = (uint8_t)hle_bus_read(m, 0xc00401, 1);
        d[0] = (d[0] & 0xffffff00u) | v;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1039); next = 0xc1228c;
        break;
    }
    case 0xc1228c: {                            /* add.w d0,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | m68k_add_sr(&sr, d[0], d[0], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xD040); next = 0xc1228e;
        break;
    }
    case 0xc1228e: {                            /* add.w d0,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | m68k_add_sr(&sr, d[0], d[0], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xD040); next = 0xc12290;
        break;
    }
    case 0xc12290: {                            /* addi.l #$116,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = m68k_add_sr(&sr, d[0], 0x116, 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x0680); next = 0xc12296;
        break;
    }
    case 0xc12296: a[1] = d[0]; O(0x2240); next = 0xc12298; break;           /* movea.l d0,a1 */
    case 0xc12298: a[0] = hle_bus_read(m, a[1], 4); O(0x2051); next = 0xc1229a; break;   /* movea.l (a1),a0 */
    case 0xc1229a: {                            /* move.w $0002(a2,d6.w),d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint16_t v = (uint16_t)hle_bus_read(m, a[2] + (int16_t)d[6] + 2, 2);
        d[0] = (d[0] & 0xffff0000u) | v;
        m68k_logic_sr(&sr, v, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3032); next = 0xc1229e;
        break;
    }
    case 0xc1229e: {                            /* lsl.w #$4,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | m68k_shift_sr(&sr, 1, 1, d[0], 4, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xE948); next = 0xc122a0;
        break;
    }
    case 0xc122a0: a[1] = (a[4] - 0x7d60) & 0xffffff; O(0x43EC); next = 0xc122a4; break; /* lea -$7D60(a4),a1 */
    case 0xc122a4: a[1] = (a[1] + (int16_t)d[0]) & 0xffffff; O(0x43F1); next = 0xc122a8; break;   /* lea (a1,d0.w),a1 */
    case 0xc122a8: case 0xc122aa: case 0xc122ac: case 0xc122ae: {   /* move.l (a0)+,(a1)+, four times */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint32_t v = hle_bus_read(m, a[0], 4);
        a[0] = (a[0] + 4) & 0xffffff;
        hle_bus_write(m, a[1], 4, v);
        a[1] = (a[1] + 4) & 0xffffff;
        m68k_logic_sr(&sr, v, 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x22D8); next = pc + 2;
        break;
    }
    case 0xc122b0: next = 0xc122c0; BR(10); break;                          /* bra.s $C122C0 */

    /* $C122B2: the next slot */
    case 0xc122b2: {                            /* addq.b #$1,d5 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[5] = (d[5] & 0xffffff00u) | m68k_add_sr(&sr, d[5], 1, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x5205); next = 0xc122b4;
        break;
    }
    case 0xc122b4: {                            /* move.b d5,-$7EF7(a4): the slot counter */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[4] - 0x7ef7, 1, d[5]);
        m68k_logic_sr(&sr, d[5], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1945); next = 0xc122b8;
        break;
    }
    case 0xc122b8: {                            /* cmpi.b #$8,d5 */
        uint16_t sr = ng_bios_hle_sr(m);
        m68k_cmp_sr(&sr, d[5], 8, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x0C05); next = 0xc122bc;
        break;
    }
    case 0xc122bc:                              /* bcs.w $C121EC */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 5)) { next = 0xc121ec; BR(10); }
        else { next = 0xc122c0; BR(12); }
        break;
    case 0xc122c0: {                            /* move.b d0,$003A000D */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x3a000d, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc122c6;
        break;
    }
    case 0xc122c6: O(0x4E75); rts = 1; break;   /* rts */

    /* $C122C8: a slot marked $80 below the counter is cleared */
    case 0xc122c8: {                            /* cmp.b -$7FB9(a4),d5: $D00047 */
        uint16_t sr = ng_bios_hle_sr(m);
        m68k_cmp_sr(&sr, d[5], hle_bus_read(m, a[4] - 0x7fb9, 1), 1);
        ng_bios_hle_set_sr(m, sr);
        O(0xBA2C); next = 0xc122cc;
        break;
    }
    case 0xc122cc:                              /* bcc.s $C122B2 */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 4)) { next = 0xc122b2; BR(10); }
        else { next = 0xc122ce; BR(8); }
        break;
    case 0xc122ce: {                            /* clr.b $0002(a2,d6.w) */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[2] + (int16_t)d[6] + 2, 1, 0);
        m68k_logic_sr(&sr, 0, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x4232); next = 0xc122d2;
        break;
    }
    case 0xc122d2:                              /* jsr $C11F94(pc): the sound, bios_sound */
        bios_jsr(s, a, pc); O(0x4EBA); next = 0xc11f94;
        break;
    case 0xc122d6: next = 0xc122c0; BR(10); break;                          /* bra.s $C122C0 */

    /* $C122D8: the 16 bytes of the work RAM to the slot */
    case 0xc122d8: a[4] = 0xd08000; O(0x49F9); next = 0xc122de; break;       /* lea $00D08000,a4 */
    case 0xc122de: d[0] = 0; O(0x7000); next = 0xc122e0; break;              /* moveq #0,d0 */
    case 0xc122e0: {                            /* move.b -$7EF8(a4),d0: the slot $D00108 */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = (uint8_t)hle_bus_read(m, a[4] - 0x7ef8, 1);
        d[0] = (d[0] & 0xffffff00u) | v;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x102C); next = 0xc122e4;
        break;
    }
    case 0xc122e4: {                            /* cmpi.b #$8,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        m68k_cmp_sr(&sr, d[0], 8, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x0C00); next = 0xc122e8;
        break;
    }
    case 0xc122e8:                              /* bcc.w $C12320 */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 4)) { next = 0xc12320; BR(10); }
        else { next = 0xc122ec; BR(12); }
        break;
    case 0xc122ec: {                            /* add.w d0,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | m68k_add_sr(&sr, d[0], d[0], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xD040); next = 0xc122ee;
        break;
    }
    case 0xc122ee: {                            /* add.w d0,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | m68k_add_sr(&sr, d[0], d[0], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xD040); next = 0xc122f0;
        break;
    }
    case 0xc122f0: a[0] = (a[4] - 0x7edc) & 0xffffff; O(0x41EC); next = 0xc122f4; break;   /* lea -$7EDC(a4),a0 */
    case 0xc122f4: {                            /* move.w $0002(a0,d0.w),d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint16_t v = (uint16_t)hle_bus_read(m, a[0] + (int16_t)d[0] + 2, 2);
        d[0] = (d[0] & 0xffff0000u) | v;
        m68k_logic_sr(&sr, v, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3030); next = 0xc122f8;
        break;
    }
    case 0xc122f8: {                            /* cmpi.w #$8,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        m68k_cmp_sr(&sr, d[0], 8, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x0C40); next = 0xc122fc;
        break;
    }
    case 0xc122fc:                              /* bcc.s $C12320 */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 4)) { next = 0xc12320; BR(10); }
        else { next = 0xc122fe; BR(8); }
        break;
    case 0xc122fe: {                            /* move.b d0,$003A001D */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x3a001d, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc12304;
        break;
    }
    case 0xc12304: {                            /* lsl.w #$4,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | m68k_shift_sr(&sr, 1, 1, d[0], 4, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xE948); next = 0xc12306;
        break;
    }
    case 0xc12306: a[0] = (a[4] - 0x7de0) & 0xffffff; O(0x41EC); next = 0xc1230a; break;   /* lea -$7DE0(a4),a0 */
    case 0xc1230a: a[0] = (a[0] + (int16_t)d[0]) & 0xffffff; O(0x41F0); next = 0xc1230e; break;  /* lea (a0,d0.w),a0 */
    case 0xc1230e: a[1] = (a[5] + 0xa84) & 0xffffff; O(0x43ED); next = 0xc12312; break;    /* lea $0A84(a5),a1 */
    case 0xc12312: case 0xc12314: case 0xc12316: case 0xc12318: {   /* move.l (a1)+,(a0)+, four times */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint32_t v = hle_bus_read(m, a[1], 4);
        a[1] = (a[1] + 4) & 0xffffff;
        hle_bus_write(m, a[0], 4, v);
        a[0] = (a[0] + 4) & 0xffffff;
        m68k_logic_sr(&sr, v, 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x22D9); next = pc + 2;
        break;
    }
    case 0xc1231a: {                            /* move.b d0,$003A000D */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x3a000d, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc12320;
        break;
    }
    case 0xc12320: O(0x4E75); rts = 1; break;   /* rts */

    /* $C12322: the header of the slot */
    case 0xc12322: a[4] = 0xd08000; O(0x49F9); next = 0xc12328; break;       /* lea $00D08000,a4 */
    case 0xc12328: d[0] = 0; O(0x7000); next = 0xc1232a; break;              /* moveq #0,d0 */
    case 0xc1232a: {                            /* move.b $00D00108,d0: the slot */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = (uint8_t)hle_bus_read(m, 0xd00108, 1);
        d[0] = (d[0] & 0xffffff00u) | v;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1039); next = 0xc12330;
        break;
    }
    case 0xc12330: {                            /* cmpi.b #$8,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        m68k_cmp_sr(&sr, d[0], 8, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x0C00); next = 0xc12334;
        break;
    }
    case 0xc12334:                              /* bcc.s $C12320 */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 4)) { next = 0xc12320; BR(10); }
        else { next = 0xc12336; BR(8); }
        break;
    case 0xc12336: {                            /* move.b d0,$003A001D */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x3a001d, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc1233c;
        break;
    }
    case 0xc1233c: {                            /* lsl.w #$2,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | m68k_shift_sr(&sr, 1, 1, d[0], 2, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xE548); next = 0xc1233e;
        break;
    }
    case 0xc1233e: a[0] = (a[4] - 0x7edc) & 0xffffff; O(0x41EC); next = 0xc12342; break;   /* lea -$7EDC(a4),a0 */
    case 0xc12342: {                            /* move.w $0002(a0,d0.w),d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint16_t v = (uint16_t)hle_bus_read(m, a[0] + (int16_t)d[0] + 2, 2);
        d[0] = (d[0] & 0xffff0000u) | v;
        m68k_logic_sr(&sr, v, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3030); next = 0xc12346;
        break;
    }
    case 0xc12346: {                            /* ror.w #$4,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | m68k_shift_sr(&sr, 3, 0, d[0], 4, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xE858); next = 0xc12348;
        break;
    }
    case 0xc12348: {                            /* addi.l #$00D00320,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = m68k_add_sr(&sr, d[0], 0x00d00320, 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x0680); next = 0xc1234e;
        break;
    }
    case 0xc1234e: a[0] = d[0]; O(0x2040); next = 0xc12350; break;           /* movea.l d0,a0 */
    case 0xc12350: a[1] = hle_bus_read(m, 0x10e, 4); O(0x2278); next = 0xc12354; break;  /* movea.l $10E.w,a1 */
    case 0xc12354: d[0] = 0; O(0x7000); next = 0xc12356; break;              /* moveq #0,d0 */
    case 0xc12356: {                            /* move.w $0112.w,d0: the size */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint16_t v = (uint16_t)hle_bus_read(m, 0x112, 2);
        d[0] = (d[0] & 0xffff0000u) | v;
        m68k_logic_sr(&sr, v, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3038); next = 0xc1235a;
        break;
    }
    case 0xc1235a: a[2] = a[1]; O(0x2449); next = 0xc1235c; break;           /* movea.l a1,a2 */
    case 0xc1235c: a[2] = (a[2] + d[0]) & 0xffffff; O(0xD5C0); next = 0xc1235e; break;   /* adda.l d0,a2 */
    case 0xc1235e: {                            /* move.b d0,$00300001: the watchdog */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x300001, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc12364;
        break;
    }
    case 0xc12364: {                            /* move.b (a1)+,(a0)+ */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = (uint8_t)hle_bus_read(m, a[1], 1);
        a[1] = (a[1] + 1) & 0xffffff;
        hle_bus_write(m, a[0], 1, v);
        a[0] = (a[0] + 1) & 0xffffff;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x10D9); next = 0xc12366;
        break;
    }
    case 0xc12366: {                            /* cmpa.l a2,a1 */
        uint16_t sr = ng_bios_hle_sr(m);
        m68k_cmp_sr(&sr, a[1], a[2], 4);
        ng_bios_hle_set_sr(m, sr);
        O(0xB3CA); next = 0xc12368;
        break;
    }
    case 0xc12368:                              /* bcs.s $C1235E */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 5)) { next = 0xc1235e; BR(10); }
        else { next = 0xc1236a; BR(8); }
        break;
    case 0xc1236a: {                            /* move.b d0,$003A000D */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x3a000d, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc12370;
        break;
    }
    case 0xc12370: O(0x4E75); rts = 1; break;   /* rts */
    default:
        served = 0;
    }
    if (served) {
        ng_bios_hle_set_regs(m, d, a);
        if (rts) ng_bios_hle_return(m); else ng_set_pc(m, next);
        ng_bios_hle_work(m, cycles, instructions);
    }
    return served;
}

/* The launch hand-off and its dispatch, served like bios_routine: one 68000 instruction per call, with
 * its registers, flags, stack, bus accesses and time.
 *   $C112D2  SYSTEM_RETURN: the contract byte $10FEE1, the VRAM modulo and mode registers, the
 *            $10FD80 bit 7 cleared, the watchdog, then the VBlank wait ($C1870C, bios_routine); the
 *            stack and registers reset, the palette $401FE0 down to $400000 cleared (8 predecrement
 *            MOVEM, 32 laps), the controller purge ($C18462), a5 the BIOS work base $10F300 with the
 *            user-request latch set, the FIX layer ($C13A3C) and the sprites ($C1839A), bios_video
 *   $C11368  dispatch_call: the return address $C11142 pushed, a0 the handler of the request byte
 *            $10FD81 in the table at $C1137A (seven entries), jmp (a0)
 *   $C11396  request 0: the slot counter $D00109 at 8 makes the branch below; else the header tables
 *            are saved ($C122D8, $C12322, bios_cart_header), the counter is written back and published
 *            to $3A000D; below: the branch; then the path where the counter is 8: the bit 0 of the
 *            watchdog read, the backup RAM words $D00060/$D00058, the sound ($C11F94, bios_sound) and
 *            the sound command latch; or the slot switch through $C123C4 and $C1268A */
static const uint32_t launch_dispatch_table[7] = {
    0x00c11396, 0x00c11432, 0x00c1149a, 0x00c11452, 0x00c114c8, 0x00c114e2, 0x00c114fc,
};

static int bios_handoff(NgMachine *m, uint32_t pc)
{
    NgState *s = ng_state(m);
    uint32_t d[8], a[8];
    unsigned cycles = 0, instructions = 0;
    uint32_t next = 0;                 /* every case names the address that follows its words */
    int served = 1, rts = 0;
    ng_bios_hle_regs(m, d, a);
    switch (pc) {
    /* $C112D2: SYSTEM_RETURN, the first launch hand-off */
    case 0xc112d2: {                            /* move.b #$FF,$0010FEE1 */
        uint16_t sr = ng_bios_hle_sr(m);
        s->wram[0xfee1] = 0xff;
        m68k_logic_sr(&sr, 0xff, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13FC); next = 0xc112da;
        break;
    }
    case 0xc112da:                              /* move.w #$4000,$003C0006 */
        video_port_write(m, 0x3c0006, 0x4000);
        O(0x33FC); next = 0xc112e2;
        break;
    case 0xc112e2: {                            /* bclr.b #7,$0010FD80 */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t old = (uint8_t)hle_bus_read(m, 0x10fd80, 1);
        sr = (uint16_t)((sr & ~M68K_Z) | (old & 0x80 ? 0 : M68K_Z));
        hle_bus_write(m, 0x10fd80, 1, old & 0x7f);
        ng_bios_hle_set_sr(m, sr);
        O(0x08B9); next = 0xc112ea;
        break;
    }
    case 0xc112ea: {                            /* move.b d0,$00300001: the watchdog */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x300001, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc112f0;
        break;
    }
    case 0xc112f0:                              /* move.w #$0007,$003C000C */
        video_port_write(m, 0x3c000c, 0x0007);
        O(0x33FC); next = 0xc112f8;
        break;
    case 0xc112f8:                              /* move #$2000,sr */
        ng_bios_hle_set_sr(m, 0x2000);
        ng_bios_hle_regs(m, d, a);             /* a changed S bit swaps the stack pointers */
        O(0x46FC); next = 0xc112fc;
        break;
    case 0xc112fc: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc1870c; break;   /* jsr the VBlank wait */
    case 0xc11300: {                            /* move.b d0,$003A0003 */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x3a0003, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc11306;
        break;
    }
    case 0xc11306: a[7] = 0x10f300; O(0x4FF9); next = 0xc1130c; break;        /* lea $0010F300,a7 */
    case 0xc1130c:                              /* moveq #$0,d0 */
        d[0] = 0; { uint16_t sr = ng_bios_hle_sr(m); m68k_logic_sr(&sr, 0, 1); ng_bios_hle_set_sr(m, sr); }
        O(0x7000); next = 0xc1130e;
        break;
    case 0xc1130e: case 0xc11310: case 0xc11312: case 0xc11314: case 0xc11316: case 0xc11318: {
        const unsigned r = 1 + (pc - 0xc1130e) / 2;   /* move.l d0,d1..d6 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[r] = d[0];
        m68k_logic_sr(&sr, d[r], 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x2000u | r); next = pc + 2;
        break;
    }
    case 0xc1131a: a[0] = d[0]; O(0x2040); next = 0xc1131c; break;            /* movea.l d0,a0 */
    case 0xc1131c: {                            /* move.w #$001F,d7 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[7] = (d[7] & 0xffff0000u) | 0x001f;
        m68k_logic_sr(&sr, d[7], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3E3C); next = 0xc11320;
        break;
    }
    case 0xc11320: a[1] = 0x402000; O(0x43F9); next = 0xc11326; break;        /* lea $00402000,a1 */
    /* $C11326, then the seven unrolled copies up to $C11342: movem.l d0-d6/a0,-(a1), each register
     * a long at a1 - 32 + 4 * (its rank), d0 first; the palette RAM, word by word */
    case 0xc11326: case 0xc1132a: case 0xc1132e: case 0xc11332:
    case 0xc11336: case 0xc1133a: case 0xc1133e: case 0xc11342: {
        static const uint32_t regs[8] = {0, 1, 2, 3, 4, 5, 6, 0x100};   /* d0..d6, a0 */
        a[1] = (a[1] - 32) & 0xffffff;
        for (unsigned i = 0; i < 8; ++i) {
            const uint32_t at = (a[1] + 4 * i) & 0xffffff, v = regs[i] == 0x100 ? a[0] : d[regs[i]];
            ng_bios_hle_palette_write(m, (at & 0x1fff) >> 1, (uint16_t)(v >> 16));
            ng_bios_hle_palette_write(m, ((at + 2) & 0x1fff) >> 1, (uint16_t)v);
        }
        MOVEM(0x48E1, 8); next = pc + 4;
        break;
    }
    case 0xc11346:                              /* dbra d7,$C11326: 32 laps */
        d[7] = (d[7] & 0xffff0000u) | ((d[7] - 1) & 0xffff);
        if ((d[7] & 0xffff) != 0xffff) { next = 0xc11326; BR(10); } else { next = 0xc1134a; BR(14); }
        break;
    case 0xc1134a:                              /* jsr $C18462(pc): the controller purge */
        a[7] = (a[7] - 4) & 0xffffff;
        wram_wr32(s, a[7] & 0xffff, pc + 4);
        O(0x4EBA); next = 0xc18462;
        break;
    case 0xc1134e: a[5] = 0x10f300; O(0x4BF9); next = 0xc11354; break;        /* lea $0010F300,a5 */
    case 0xc11354: {                            /* clr.b $AC2(a5) */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[5] + 0xac2, 1, 0);
        m68k_logic_sr(&sr, 0, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x422D); next = 0xc11358;
        break;
    }
    case 0xc11358:                              /* move.l #$0010FF00,$ABE(a5) */
        wram_wr32(s, (a[5] + 0xabe) & 0xffff, 0x0010ff00);
        O(0x2B7C); next = 0xc11360;
        break;
    case 0xc11360: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc13a3c; break;   /* jsr $C13A3C(pc) */
    case 0xc11364: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc1839a; break;   /* jsr $C1839A(pc) */

    /* $C11368: dispatch_call */
    case 0xc11368:                              /* pea $C11142(pc) */
        a[7] = (a[7] - 4) & 0xffffff;
        wram_wr32(s, a[7] & 0xffff, pc + 2 - 0x228);
        O(0x487A); next = 0xc1136c;
        break;
    case 0xc1136c:                              /* moveq #$0,d0 */
        d[0] = 0; { uint16_t sr = ng_bios_hle_sr(m); m68k_logic_sr(&sr, 0, 1); ng_bios_hle_set_sr(m, sr); }
        O(0x7000); next = 0xc1136e;
        break;
    case 0xc1136e: {                            /* move.b $A81(a5),d0: the request */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = (uint8_t)hle_bus_read(m, a[5] + 0xa81, 1);
        d[0] = (d[0] & 0xffffff00u) | v;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x102D); next = 0xc11372;
        break;
    }
    case 0xc11372: {                            /* lsl.w #$2,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | m68k_shift_sr(&sr, 1, 1, d[0], 2, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xE548); next = 0xc11374;
        break;
    }
    case 0xc11374: {                            /* movea.l $C1137A(pc,d0.w),a0 */
        const int32_t index = (int16_t)d[0];
        a[0] = index >= 0 && index < (int32_t)(4 * 7) ? launch_dispatch_table[index >> 2]
                                                      : hle_bus_read(m, 0xc1137a + index, 4);
        O(0x207B); next = 0xc11378;
        break;
    }
    case 0xc11378: O(0x4ED0); next = a[0]; break;                          /* jmp (a0) */

    /* $C11396: the request 0 */
    case 0xc11396: {                            /* move.b #$1,$BBF(a5) */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[5] + 0xbbf, 1, 1);
        m68k_logic_sr(&sr, 1, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1B7C); next = 0xc1139c;
        break;
    }
    case 0xc1139c: {                            /* move.b $00D00109,d0: the slot counter */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = (uint8_t)hle_bus_read(m, 0xd00109, 1);
        d[0] = (d[0] & 0xffffff00u) | v;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1039); next = 0xc113a2;
        break;
    }
    case 0xc113a2: {                            /* cmpi.b #$8,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        m68k_cmp_sr(&sr, d[0], 8, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x0C00); next = 0xc113a6;
        break;
    }
    case 0xc113a6:                              /* beq.b $C113DE */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 7)) { next = 0xc113de; BR(10); }
        else { next = 0xc113a8; BR(8); }
        break;
    case 0xc113a8: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc122d8; break;   /* jsr $C122D8(pc) */
    case 0xc113ac: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc12322; break;   /* jsr $C12322(pc) */
    case 0xc113b0: {                            /* move.b d0,$003A001D */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x3a001d, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc113b6;
        break;
    }
    case 0xc113b6: {                            /* move.b $00D00109,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = (uint8_t)hle_bus_read(m, 0xd00109, 1);
        d[0] = (d[0] & 0xffffff00u) | v;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1039); next = 0xc113bc;
        break;
    }
    case 0xc113bc: {                            /* addq.b #1,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffffff00u) | m68k_add_sr(&sr, d[0], 1, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x5200); next = 0xc113be;
        break;
    }
    case 0xc113be: {                            /* move.b d0,$00D00109 */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, 0xd00109, 1, d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc113c4;
        break;
    }
    case 0xc113c4: {                            /* move.b d0,$003A000D */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x3a000d, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc113ca;
        break;
    }
    case 0xc113ca: {                            /* cmpi.b #$8,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        m68k_cmp_sr(&sr, d[0], 8, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x0C00); next = 0xc113ce;
        break;
    }
    case 0xc113ce:                              /* bcc.b $C113DE */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 4)) { next = 0xc113de; BR(10); }
        else { next = 0xc113d0; BR(8); }
        break;
    case 0xc113d0: O(0x6006); next = 0xc113d8; break;                      /* bra.b $C113D8 */
    case 0xc113d2: {                            /* move.b #$1,$A81(a5) */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[5] + 0xa81, 1, 1);
        m68k_logic_sr(&sr, 1, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1B7C); next = 0xc113d8;
        break;
    }
    case 0xc113d8: {                            /* clr.b $BBF(a5) */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[5] + 0xbbf, 1, 0);
        m68k_logic_sr(&sr, 0, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x422D); next = 0xc113dc;
        break;
    }
    case 0xc113dc: O(0x4E75); rts = 1; break;   /* rts */
    /* the path taken when the slot counter is 8 */
    case 0xc113de: {                            /* move.b $00300001,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = (uint8_t)hle_bus_read(m, 0x300001, 1);
        d[0] = (d[0] & 0xffffff00u) | v;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1039); next = 0xc113e4;
        break;
    }
    case 0xc113e4: {                            /* andi.b #$1,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] &= ~0xffu | 1u;
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x0200); next = 0xc113e8;
        break;
    }
    case 0xc113e8:                              /* beq.w $C18F74 */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 7)) { next = 0xc18f74; BR(10); }
        else { next = 0xc113ec; BR(12); }
        break;
    case 0xc113ec: {                            /* tst.w $00D00060 */
        uint16_t sr = ng_bios_hle_sr(m);
        m68k_logic_sr(&sr, hle_bus_read(m, 0xd00060, 2), 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x4A79); next = 0xc113f2;
        break;
    }
    case 0xc113f2:                              /* bne.w $C11418 */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 6)) { next = 0xc11418; BR(10); }
        else { next = 0xc113f6; BR(12); }
        break;
    case 0xc113f6: {                            /* move.b $00D00058,d5 */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = (uint8_t)hle_bus_read(m, 0xd00058, 1);
        d[5] = (d[5] & 0xffffff00u) | v;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1A39); next = 0xc113fc;
        break;
    }
    case 0xc113fc:                              /* bmi.b $C11418 */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 11)) { next = 0xc11418; BR(10); }
        else { next = 0xc113fe; BR(8); }
        break;
    case 0xc113fe: {                            /* move.b d0,$003A001D */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x3a001d, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc11404;
        break;
    }
    case 0xc11404: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc11f94; break;   /* jsr $C11F94(pc) */
    case 0xc11408: {                            /* move.b #$3,$00320000 */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x320000, 3);
        m68k_logic_sr(&sr, 3, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13FC); next = 0xc11410;
        break;
    }
    case 0xc11410: {                            /* move.b d0,$003A000D */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x3a000d, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc11416;
        break;
    }
    case 0xc11416: O(0x60BA); next = 0xc113d2; break;                      /* bra.b $C113D2 */
    /* Switch slots before issuing the sound port command. */
    case 0xc11418: {                            /* move.b #$2,$A81(a5) */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[5] + 0xa81, 1, 2);
        m68k_logic_sr(&sr, 2, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1B7C); next = 0xc1141e;
        break;
    }
    case 0xc1141e: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc123c4; break;   /* jsr $C123C4(pc) */
    case 0xc11422: {                            /* move.b $00D00108,d5 */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = (uint8_t)hle_bus_read(m, 0xd00108, 1);
        d[5] = (d[5] & 0xffffff00u) | v;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1A39); next = 0xc11428;
        break;
    }
    case 0xc11428: {                            /* clr.b $BBF(a5) */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[5] + 0xbbf, 1, 0);
        m68k_logic_sr(&sr, 0, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x422D); next = 0xc1142c;
        break;
    }
    case 0xc1142c: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc1268a; break;   /* jsr $C1268A(pc) */
    case 0xc11430: O(0x4E75); rts = 1; break;   /* rts */
    default:
        served = 0;
    }
    if (served) {
        ng_bios_hle_set_regs(m, d, a);
        if (rts) ng_bios_hle_return(m); else ng_set_pc(m, next);
        ng_bios_hle_work(m, cycles, instructions);
    }
    return served;
}

/* Binary of a two-digit BCD index, the table at $C131B4 of the BIOS: high digit * 10 + low digit when
 * both digits are below 10, 0 for any other byte (verified on all 256 entries of the image). */
static uint8_t bcd_index_bin(uint8_t index)
{
    const unsigned hi = index >> 4, lo = index & 15;
    return hi <= 9 && lo <= 9 ? (uint8_t)(hi * 10 + lo) : 0;
}

/* The call tables at $C1251E and $C12572 of the BIOS, read by $C12506 and $C1255A: eight longs each,
 * one per game slot, in the backup RAM. */
static const uint32_t slot_table_1251e[8] = {
    0x00d08320, 0x00d08560, 0x00d087a0, 0x00d089e0, 0x00d08c20, 0x00d08e60, 0x00d090a0, 0x00d092e0,
};
static const uint32_t slot_table_12572[8] = {
    0x00d0a1a0, 0x00d0a200, 0x00d0a260, 0x00d0a2c0, 0x00d0a320, 0x00d0a380, 0x00d0a3e0, 0x00d0a440,
};

/* Request 2 saves the current record, cycles through populated slots and
 * rejoins the common record loader. Keep even the empty-slot retry interruptible. */
static int bios_next_slot(NgMachine *m, uint32_t pc)
{
    if ((pc < 0xc1149a || pc > 0xc114c6) && (pc < 0xc123c4 || pc >= 0xc1241e)) return 0;
    NgState *s = ng_state(m);
    uint32_t d[8], a[8], next;
    unsigned cycles = 0, instructions = 0;
    uint16_t sr = ng_bios_hle_sr(m);
    ng_bios_hle_regs(m, d, a);
    switch (pc) {
    case 0xc1149a: case 0xc114a0: case 0xc114bc: {
        const unsigned value = pc == 0xc1149a ? 2 : 1;
        hle_bus_write(m, a[5] + (pc == 0xc114a0 ? 0xbbf : 0xa81), 1, value);
        m68k_logic_sr(&sr, value, 1);
        O(0x1B7C); next = pc + 6; break;
    }
    case 0xc114a6: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc12322; break;
    case 0xc114aa: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc123c4; break;
    case 0xc114ae:
        d[0] = (d[0] & 0xffffff00u) | hle_bus_read(m, 0xd00058, 1);
        m68k_logic_sr(&sr, d[0], 1);
        O(0x1039); next = 0xc114b4; break;
    case 0xc114b4:
        m68k_cmp_sr(&sr, d[0], hle_bus_read(m, 0xd00108, 1), 1);
        O(0xB039); next = 0xc114ba; break;
    case 0xc114ba:
        if (m68k_cc_sr(sr, 6)) { BR(10); next = 0xc114c2; }
        else { BR(8); next = 0xc114bc; }
        break;
    case 0xc114c2:
        hle_bus_write(m, a[5] + 0xbbf, 1, 0);
        m68k_logic_sr(&sr, 0, 1);
        O(0x422D); next = 0xc114c6; break;
    case 0xc114c6:
        O(0x4E75); ng_bios_hle_return(m);
        ng_bios_hle_work(m, cycles, instructions);
        return 1;

    case 0xc123c4: a[4] = 0xd08000; O(0x49F9); next = 0xc123ca; break;
    case 0xc123ca: case 0xc12406: case 0xc12416: {
        const unsigned value = pc == 0xc123ca ? 0xff : pc == 0xc12406 ? 0xf7 : 3;
        ng_poke(m, pc == 0xc12416 ? 0x320000 : 0x380031, value);
        m68k_logic_sr(&sr, value, 1);
        O(0x13FC); next = pc + 8; break;
    }
    case 0xc123d2: bios_jsr(s, a, pc); O(0x6100); next = 0xc184ec; break;
    case 0xc123d6: a[2] = a[4] - 0x7edc; O(0x45EC); next = 0xc123da; break;
    case 0xc123da:
        d[5] = (d[5] & 0xffffff00u) | hle_bus_read(m, a[4] - 0x7ef8, 1);
        m68k_logic_sr(&sr, d[5], 1);
        O(0x1A2C); next = 0xc123de; break;
    case 0xc123de:
        d[5] = (d[5] & 0xffffff00u) | m68k_add_sr(&sr, d[5], 1, 1);
        O(0x5205); next = 0xc123e0; break;
    case 0xc123e0:
        m68k_cmp_sr(&sr, d[5], hle_bus_read(m, a[4] - 0x7fb9, 1), 1);
        O(0xBA2C); next = 0xc123e4; break;
    case 0xc123e4:
        if (m68k_cc_sr(sr, 5)) { BR(10); next = 0xc123e8; }
        else { BR(8); next = 0xc123e6; }
        break;
    case 0xc123e6:
        d[5] = 0; m68k_logic_sr(&sr, 0, 4);
        O(0x7A00); next = 0xc123e8; break;
    case 0xc123e8:
        d[0] = 0; m68k_logic_sr(&sr, 0, 4);
        O(0x7000); next = 0xc123ea; break;
    case 0xc123ea: case 0xc123fc:
        d[0] = (d[0] & 0xffffff00u) | (d[5] & 0xff);
        m68k_logic_sr(&sr, d[0], 1);
        O(0x1005); next = pc + 2; break;
    case 0xc123ec: case 0xc123ee:
        d[0] = (d[0] & 0xffff0000u) | m68k_add_sr(&sr, d[0], d[0], 2);
        O(0xD040); next = pc + 2; break;
    case 0xc123f0:
        m68k_logic_sr(&sr, hle_bus_read(m, a[2] + (int16_t)d[0], 2), 2);
        O(0x4A72); next = 0xc123f4; break;
    case 0xc123f4:
        if (m68k_cc_sr(sr, 7)) { BR(10); next = 0xc123de; }
        else { BR(8); next = 0xc123f6; }
        break;
    case 0xc123f6: case 0xc12400:
        ng_poke(m, pc == 0xc123f6 ? 0x3a001d : 0x380041, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        O(0x13C0); next = pc + 6; break;
    case 0xc123fe:
        d[0] ^= 0xff;
        m68k_logic_sr(&sr, d[0], 1);
        O(0x4600); next = 0xc12400; break;
    case 0xc1240e:
        hle_bus_write(m, a[4] - 0x7ef7, 1, d[5]);
        m68k_logic_sr(&sr, d[5], 1);
        O(0x1945); next = 0xc12412; break;
    case 0xc12412: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc11f94; break;
    default: return 0;
    }
    ng_bios_hle_set_sr(m, sr);
    ng_bios_hle_set_regs(m, d, a);
    ng_set_pc(m, next);
    ng_bios_hle_work(m, cycles, instructions);
    return 1;
}

/* The launch request 1 and the record load it calls, served like bios_routine: one 68000 instruction
 * per call, with its registers, flags, stack, bus accesses and time.  a5 is the BIOS work base
 * $10F300, a4 the 64 KiB backup RAM ($D08000) once $C123AE has run, a2 its slot table at $D00124.
 *   $C11432  the request 1 of the launch table ($C1137A): the request byte $10FD81 to 2, the game
 *            number $D00108 to d5, the sound port $380041 told through $C1268A, the save flag
 *            $10FBBF set, the record load $C123A8, the save flag cleared, rts
 *   $C1268A  the sound port command: $380031 to $FF, the delayed complement of the game number to
 *            $380041, $380031 to $F7, the delay again, $380031 to $FF
 *   $C123A8  the sound command d0 to $3A001D, a4/a2 on the backup RAM, d5 the game number $D00108
 *            copied to the slot counter $D00109, then the record load
 *   $C1241E  the record load: the 16 bytes of the slot table row ($D00124 + slot * 4) to $A84 (a5),
 *            the `size` ($112) bytes the vector $10E points to copied from the header at
 *            $D00320 + slot * 16 to the address of vector $10E, one byte per lap with the watchdog;
 *            the 16 bytes at $D0A220 + slot * 16 to $A84 (a5), $C12506, the game number $D00105
 *            through the BCD table ($C131AA), $C1255A, the pointers stored in the slot table
 *            ($D0010A, $D001A4, $D001AE), $380031 to $FF and the slot to $3A000D
 *   $C12506  the pointer of the table at $C1251E for the slot counter: a0
 *   $C1255A  the same from the table at $C12572
 *   $C131AA  the BCD table at $C131B4: the low byte of d0 to its binary, 0 when not BCD */
static int bios_relaunch(NgMachine *m, uint32_t pc)
{
    NgState *s = ng_state(m);
    uint32_t d[8], a[8];
    unsigned cycles = 0, instructions = 0;
    uint32_t next = 0;                 /* every case names the address that follows its words */
    int served = 1, rts = 0;
    ng_bios_hle_regs(m, d, a);
    switch (pc) {
    /* $C11432: the request 1 */
    case 0xc11432: {                            /* move.b #$2,$A81(a5) */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[5] + 0xa81, 1, 2);
        m68k_logic_sr(&sr, 2, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1B7C); next = 0xc11438;
        break;
    }
    case 0xc11438: {                            /* move.b $00D00108,d5: the game number */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = (uint8_t)hle_bus_read(m, 0xd00108, 1);
        d[5] = (d[5] & 0xffffff00u) | v;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1A39); next = 0xc1143e;
        break;
    }
    case 0xc1143e: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc1268a; break;   /* jsr $C1268A(pc) */
    case 0xc11442: {                            /* move.b #$1,$BBF(a5) */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[5] + 0xbbf, 1, 1);
        m68k_logic_sr(&sr, 1, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1B7C); next = 0xc11448;
        break;
    }
    case 0xc11448: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc123a8; break;   /* jsr $C123A8(pc) */
    case 0xc1144c: {                            /* clr.b $BBF(a5) */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[5] + 0xbbf, 1, 0);
        m68k_logic_sr(&sr, 0, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x422D); next = 0xc11450;
        break;
    }
    case 0xc11450: O(0x4E75); rts = 1; break;   /* rts */

    /* $C1268A: the sound port command */
    case 0xc1268a: {                            /* move.b #$FF,$00380031 */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x380031, 0xff);
        m68k_logic_sr(&sr, 0xff, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13FC); next = 0xc12692;
        break;
    }
    case 0xc12692:                              /* bsr.w $C184F0: the delay, already in bios_routine */
        a[7] = (a[7] - 4) & 0xffffff;
        wram_wr32(s, a[7] & 0xffff, pc + 4);
        O(0x6100); next = 0xc184f0;
        break;
    case 0xc12696: {                            /* not.b d5 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[5] = (d[5] & 0xffffff00u) | (~d[5] & 0xffu);
        m68k_logic_sr(&sr, d[5], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x4605); next = 0xc12698;
        break;
    }
    case 0xc12698: {                            /* move.b d5,$00380041 */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x380041, (uint8_t)d[5]);
        m68k_logic_sr(&sr, d[5], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C5); next = 0xc1269e;
        break;
    }
    case 0xc1269e: {                            /* move.b #$F7,$00380031 */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x380031, 0xf7);
        m68k_logic_sr(&sr, 0xf7, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13FC); next = 0xc126a6;
        break;
    }
    case 0xc126a6:                              /* bsr.w $C184F0 */
        a[7] = (a[7] - 4) & 0xffffff;
        wram_wr32(s, a[7] & 0xffff, pc + 4);
        O(0x6100); next = 0xc184f0;
        break;
    case 0xc126aa: {                            /* move.b #$FF,$00380031 */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x380031, 0xff);
        m68k_logic_sr(&sr, 0xff, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13FC); next = 0xc126b2;
        break;
    }
    case 0xc126b2: O(0x4E75); rts = 1; break;   /* rts */

    /* $C123A8: the record load entry */
    case 0xc123a8: {                            /* move.b d0,$003A001D */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x3a001d, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc123ae;
        break;
    }
    case 0xc123ae: a[4] = 0xd08000; O(0x49F9); next = 0xc123b4; break;       /* lea $00D08000,a4 */
    case 0xc123b4: a[2] = (a[4] - 0x7edc) & 0xffffff; O(0x45EC); next = 0xc123b8; break;   /* lea -$7EDC(a4),a2 */
    case 0xc123b8: {                            /* move.b -$7EF8(a4),d5: the game number $D00108 */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = (uint8_t)hle_bus_read(m, a[4] - 0x7ef8, 1);
        d[5] = (d[5] & 0xffffff00u) | v;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1A2C); next = 0xc123bc;
        break;
    }
    case 0xc123bc: {                            /* move.b d5,-$7EF7(a4): to the slot counter $D00109 */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[4] - 0x7ef7, 1, d[5]);
        m68k_logic_sr(&sr, d[5], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1945); next = 0xc123c0;
        break;
    }
    case 0xc123c0: next = 0xc1241e; BR(10); break;                          /* bra.w $C1241E */

    /* $C1241E: the record load */
    case 0xc1241e:                              /* moveq #0,d0 */
            d[0] = 0; { uint16_t sr = ng_bios_hle_sr(m); m68k_logic_sr(&sr, 0, 1); ng_bios_hle_set_sr(m, sr); }
        O(0x7000); next = 0xc12420; break;
    case 0xc12420: {                            /* move.b -$7EF8(a4),d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = (uint8_t)hle_bus_read(m, a[4] - 0x7ef8, 1);
        d[0] = (d[0] & 0xffffff00u) | v;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x102C); next = 0xc12424;
        break;
    }
    case 0xc12424: case 0xc12426: {             /* add.w d0,d0, twice */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | m68k_add_sr(&sr, d[0], d[0], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xD040); next = pc + 2;
        break;
    }
    case 0xc12428: {                            /* move.w (a2,d0.w),$A84(a5): the slot table row */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint16_t v = (uint16_t)hle_bus_read(m, a[2] + (int16_t)d[0], 2);
        hle_bus_write(m, a[5] + 0xa84, 2, v);
        m68k_logic_sr(&sr, v, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3B72); next = 0xc1242e;
        break;
    }
    case 0xc1242e: {                            /* move.w $0002(a2,d0.w),d0: the slot */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint16_t v = (uint16_t)hle_bus_read(m, a[2] + (int16_t)d[0] + 2, 2);
        d[0] = (d[0] & 0xffff0000u) | v;
        m68k_logic_sr(&sr, v, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3032); next = 0xc12432;
        break;
    }
    case 0xc12432: {                            /* andi.w #$FF,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] &= ~0xffu | 0xffu;
        m68k_logic_sr(&sr, d[0], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x0240); next = 0xc12436;
        break;
    }
    case 0xc12436: case 0xc1245c: case 0xc124a0: case 0xc124bc: case 0xc124c6: {   /* move.w d6,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | (d[6] & 0xffff);
        m68k_logic_sr(&sr, d[0], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3006); next = pc + 2;
        break;
    }
    case 0xc12438: {                            /* ror.w #$4,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | m68k_shift_sr(&sr, 3, 0, d[0], 4, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xE858); next = 0xc1243a;
        break;
    }
    case 0xc1243a: {                            /* addi.l #$00D00320,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = m68k_add_sr(&sr, d[0], 0x00d00320, 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x0680); next = 0xc12440;
        break;
    }
    case 0xc12440: a[0] = d[0]; O(0x2040); next = 0xc12442; break;           /* movea.l d0,a0 */
    case 0xc12442: a[1] = hle_bus_read(m, 0x10e, 4); O(0x2278); next = 0xc12446; break;  /* movea.l $10E.w,a1 */
    case 0xc12446: d[0] = 0; O(0x7000); next = 0xc12448; break;              /* moveq #0,d0 */
    case 0xc12448: {                            /* move.w $0112.w,d0: the size */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint16_t v = (uint16_t)hle_bus_read(m, 0x112, 2);
        d[0] = (d[0] & 0xffff0000u) | v;
        m68k_logic_sr(&sr, v, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3038); next = 0xc1244c;
        break;
    }
    case 0xc1244c: a[2] = a[1]; O(0x2449); next = 0xc1244e; break;           /* movea.l a1,a2 */
    case 0xc1244e: a[2] = (a[2] + d[0]) & 0xffffff; O(0xD5C0); next = 0xc12450; break;   /* adda.l d0,a2 */
    case 0xc12450: {                            /* move.b d0,$00300001: the watchdog */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x300001, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc12456;
        break;
    }
    case 0xc12456: {                            /* move.b (a0)+,(a1)+ */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = (uint8_t)hle_bus_read(m, a[0], 1);
        a[0] = (a[0] + 1) & 0xffffff;
        hle_bus_write(m, a[1], 1, v);
        a[1] = (a[1] + 1) & 0xffffff;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x12D9); next = 0xc12458;
        break;
    }
    case 0xc12458: {                            /* cmpa.l a2,a1 */
        uint16_t sr = ng_bios_hle_sr(m);
        m68k_cmp_sr(&sr, a[1], a[2], 4);
        ng_bios_hle_set_sr(m, sr);
        O(0xB3CA); next = 0xc1245a;
        break;
    }
    case 0xc1245a:                              /* bcs.b $C12450 */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 5)) { next = 0xc12450; BR(10); }
        else { next = 0xc1245c; BR(8); }
        break;
    case 0xc1245e: case 0xc12496: case 0xc124b2: case 0xc124c8: {   /* lsl.w #$4,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | m68k_shift_sr(&sr, 1, 1, d[0], 4, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xE948); next = pc + 2;
        break;
    }
    case 0xc12460: a[1] = (a[4] - 0x7de0) & 0xffffff; O(0x43EC); next = 0xc12464; break;   /* lea -$7DE0(a4),a1 */
    case 0xc12464: a[1] = (a[1] + (int16_t)d[0]) & 0xffffff; O(0x43F1); next = 0xc12468; break;   /* lea (a1,d0.w),a1 */
    case 0xc12468: a[0] = (a[5] + 0xa84) & 0xffffff; O(0x41ED); next = 0xc1246c; break;    /* lea $0A84(a5),a0 */
    case 0xc1246c: {                            /* move.w (a0),d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint16_t v = (uint16_t)hle_bus_read(m, a[0], 2);
        d[0] = (d[0] & 0xffff0000u) | v;
        m68k_logic_sr(&sr, v, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3010); next = 0xc1246e;
        break;
    }
    case 0xc1246e: case 0xc12470: case 0xc12472: case 0xc12474: {   /* move.l (a1)+,(a0)+, four times */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint32_t v = hle_bus_read(m, a[1], 4);
        a[1] = (a[1] + 4) & 0xffffff;
        hle_bus_write(m, a[0], 4, v);
        a[0] = (a[0] + 4) & 0xffffff;
        m68k_logic_sr(&sr, v, 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x20D9); next = pc + 2;
        break;
    }
    case 0xc12476: {                            /* cmpi.w #$5,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        m68k_cmp_sr(&sr, d[0], 5, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x0C40); next = 0xc1247a;
        break;
    }
    case 0xc1247a:                              /* bne.b $C12488 */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 6)) { next = 0xc12488; BR(10); }
        else { next = 0xc1247c; BR(8); }
        break;
    case 0xc1247c: {                            /* tst.b -$7FBA(a4) */
        uint16_t sr = ng_bios_hle_sr(m);
        m68k_logic_sr(&sr, hle_bus_read(m, a[4] - 0x7fba, 1), 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x4A2C); next = 0xc12480;
        break;
    }
    case 0xc12480:                              /* beq.b $C12488 */
        if (m68k_cc_sr(ng_bios_hle_sr(m), 7)) { next = 0xc12488; BR(10); }
        else { next = 0xc12482; BR(8); }
        break;
    case 0xc12482: {                            /* move.b #$1,$A8A(a5) */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[5] + 0xa8a, 1, 1);
        m68k_logic_sr(&sr, 1, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1B7C); next = 0xc12488;
        break;
    }
    case 0xc12488: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc12506; break;   /* jsr $C12506(pc) */
    case 0xc1248c: a[1] = (a[4] - 0x7ee6) & 0xffffff; O(0x43EC); next = 0xc12490; break;   /* lea -$7EE6(a4),a1 */
    case 0xc12490:                              /* moveq #0,d0 */
            d[0] = 0; { uint16_t sr = ng_bios_hle_sr(m); m68k_logic_sr(&sr, 0, 1); ng_bios_hle_set_sr(m, sr); }
        O(0x7000); next = 0xc12492; break;
    case 0xc12492: {                            /* move.b (a1,d6.w),d0: the game number $D00105 */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = (uint8_t)hle_bus_read(m, a[1] + (int16_t)d[6], 1);
        d[0] = (d[0] & 0xffffff00u) | v;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x1031); next = 0xc12496;
        break;
    }
    case 0xc12498: a[0] = (a[0] + (int16_t)d[0]) & 0xffffff; O(0x41F0); next = 0xc1249c; break;  /* lea (a0,d0.w),a0 */
    case 0xc1249c: {                            /* move.l a0,-$7EF6(a4): $D0010A */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[4] - 0x7ef6, 4, a[0]);
        m68k_logic_sr(&sr, a[0], 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x2948); next = 0xc124a0;
        break;
    }
    case 0xc124a2: case 0xc124a4: {             /* add.w d0,d0, twice */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | m68k_add_sr(&sr, d[0], d[0], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xD040); next = pc + 2;
        break;
    }
    case 0xc124a6: {                            /* movea.l $C124E6(pc,d0.w),a0: the header table */
        const int32_t index = (int16_t)d[0];
        a[0] = index >= 0 && index < (int32_t)(4 * 8) ? header_slot_table[index >> 2]
                                                      : hle_bus_read(m, 0xc124e6 + index, 4);
        O(0x207B); next = 0xc124aa;
        break;
    }
    case 0xc124aa: {                            /* move.b -$7EFB(a4),d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = (uint8_t)hle_bus_read(m, a[4] - 0x7efb, 1);
        d[0] = (d[0] & 0xffffff00u) | v;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x102C); next = 0xc124ae;
        break;
    }
    case 0xc124ae: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc131aa; break;   /* jsr $C131AA(pc) */
    case 0xc124b4: a[0] = (a[0] - 0x10 + (int16_t)d[0]) & 0xffffff; O(0x41F0); next = 0xc124b8; break;   /* lea -$10(a0,d0.w),a0 */
    case 0xc124b8: {                            /* move.l a0,-$7E5C(a4): $D001A4 */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[4] - 0x7e5c, 4, a[0]);
        m68k_logic_sr(&sr, a[0], 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x2948); next = 0xc124bc;
        break;
    }
    case 0xc124be: bios_jsr(s, a, pc); O(0x4EBA); next = 0xc1255a; break;   /* jsr $C1255A(pc) */
    case 0xc124c2: {                            /* move.l a0,-$7E58(a4): $D001A8 */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[4] - 0x7e58, 4, a[0]);
        m68k_logic_sr(&sr, a[0], 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x2948); next = 0xc124c6;
        break;
    }
    case 0xc124ca: a[0] = (a[4] + 0x1b20) & 0xffffff; O(0x43EC); next = 0xc124ce; break;  /* lea $1B20(a4),a0 */
    case 0xc124ce: a[0] = (a[0] + (int16_t)d[0]) & 0xffffff; O(0x41F0); next = 0xc124d2; break;  /* lea (a0,d0.w),a0 */
    case 0xc124d2: {                            /* move.l a0,-$7EF2(a4): $D001AE */
        uint16_t sr = ng_bios_hle_sr(m);
        hle_bus_write(m, a[4] - 0x7ef2, 4, a[0]);
        m68k_logic_sr(&sr, a[0], 4);
        ng_bios_hle_set_sr(m, sr);
        O(0x2948); next = 0xc124d6;
        break;
    }
    case 0xc124d6: {                            /* move.b #$FF,$00380031 */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x380031, 0xff);
        m68k_logic_sr(&sr, 0xff, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13FC); next = 0xc124de;
        break;
    }
    case 0xc124de: {                            /* move.b d0,$003A000D */
        uint16_t sr = ng_bios_hle_sr(m);
        ng_poke(m, 0x3a000d, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x13C0); next = 0xc124e4;
        break;
    }
    case 0xc124e4: O(0x4E75); rts = 1; break;   /* rts */

    /* $C12506: the pointer from the table at $C1251E, for the slot counter $D00109 */
    case 0xc12506: case 0xc1255a:               /* moveq #0,d0 */
            d[0] = 0; { uint16_t sr = ng_bios_hle_sr(m); m68k_logic_sr(&sr, 0, 1); ng_bios_hle_set_sr(m, sr); }
        O(0x7000); next = pc + 2; break;
    case 0xc12508: case 0xc1255c: {             /* move.b -$7EF7(a4),d0: the slot counter */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = (uint8_t)hle_bus_read(m, a[4] - 0x7ef7, 1);
        d[0] = (d[0] & 0xffffff00u) | v;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x102C); next = pc + 4;
        break;
    }
    case 0xc1250c: case 0xc12560: {             /* lsl.w #$2,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | m68k_shift_sr(&sr, 1, 1, d[0], 2, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xE548); next = pc + 2;
        break;
    }
    case 0xc1250e: case 0xc12562: a[0] = (a[4] - 0x7edc) & 0xffffff; O(0x41EC); next = pc + 4; break;   /* lea -$7EDC(a4),a0 */
    case 0xc12512: case 0xc12566: {             /* move.w $0002(a0,d0.w),d0: the slot */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint16_t v = (uint16_t)hle_bus_read(m, a[0] + (int16_t)d[0] + 2, 2);
        d[0] = (d[0] & 0xffff0000u) | v;
        m68k_logic_sr(&sr, v, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x3030); next = pc + 4;
        break;
    }
    case 0xc12516: case 0xc1256a: {             /* lsl.w #$2,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] = (d[0] & 0xffff0000u) | m68k_shift_sr(&sr, 1, 1, d[0], 2, 2);
        ng_bios_hle_set_sr(m, sr);
        O(0xE548); next = pc + 2;
        break;
    }
    case 0xc12518: case 0xc1256c: {             /* movea.l $C1251E(pc,d0.w),a0 / $C12572(pc,d0.w),a0 */
        const int32_t index = (int16_t)d[0];
        const uint32_t *table = pc == 0xc12518 ? slot_table_1251e : slot_table_12572;
        a[0] = index >= 0 && index < (int32_t)(4 * 8) ? table[index >> 2]
                                                      : hle_bus_read(m, (pc == 0xc12518 ? 0xc1251e : 0xc12572) + index, 4);
        O(0x207B); next = pc + 4;
        break;
    }
    case 0xc1251c: case 0xc12570: O(0x4E75); rts = 1; break;   /* rts */

    /* $C131AA: the BCD table */
    case 0xc131aa: {                            /* andi.w #$FF,d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        d[0] &= ~0xffu | 0xffu;
        m68k_logic_sr(&sr, d[0], 2);
        ng_bios_hle_set_sr(m, sr);
        O(0x0240); next = 0xc131ae;
        break;
    }
    case 0xc131ae: {                            /* move.b $C131B4(pc,d0.w),d0 */
        uint16_t sr = ng_bios_hle_sr(m);
        const uint8_t v = bcd_index_bin((uint8_t)d[0]);
        d[0] = (d[0] & 0xffffff00u) | v;
        m68k_logic_sr(&sr, v, 1);
        ng_bios_hle_set_sr(m, sr);
        O(0x103B); next = 0xc131b2;
        break;
    }
    case 0xc131b2: O(0x4E75); rts = 1; break;   /* rts */
    default:
        served = 0;
    }
    if (served) {
        ng_bios_hle_set_regs(m, d, a);
        if (rts) ng_bios_hle_return(m); else ng_set_pc(m, next);
        ng_bios_hle_work(m, cycles, instructions);
    }
    return served;
}

/* After a launch request returns, reset the stack and dispatch on the updated
 * request byte. Keep the menu waits interruptible, including repeated calls
 * from the logo at $C17E66. */
static int bios_launch_return(NgMachine *m, uint32_t pc)
{
    static const uint32_t handlers[] = {0xc11174, 0xc111a0, 0xc111ea};
    if ((pc < 0xc11142 || pc >= 0xc112d2) && (pc < 0xc17e26 || pc >= 0xc17e66)) return 0;
    uint32_t d[8], a[8], next;
    unsigned cycles = 0, instructions = 0;
    uint16_t sr = ng_bios_hle_sr(m);
    ng_bios_hle_regs(m, d, a);
    switch (pc) {
    case 0xc11142:
        ng_poke(m, 0x300001, (uint8_t)d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        O(0x13C0); next = 0xc11148; break;
    case 0xc11148: a[7] = 0x10f300; O(0x2E7C); next = 0xc1114e; break;
    case 0xc1114e: case 0xc17e2e:
        a[5] = 0x10f300; O(0x4BF9); next = pc + 6; break;
    case 0xc11154: {                        /* bclr #7,$A80(a5) */
        const unsigned v = hle_bus_read(m, a[5] + 0xa80, 1);
        sr = (sr & ~4u) | ((v & 0x80) ? 0 : 4);
        hle_bus_write(m, a[5] + 0xa80, 1, v & 0x7f);
        O(0x08AD); next = 0xc1115a; break;
    }
    case 0xc1115a: case 0xc17e34:
        d[0] = 0; m68k_logic_sr(&sr, 0, 4);
        O(0x7000); next = pc + 2; break;
    case 0xc1115c: case 0xc111ae: {
        const unsigned v = hle_bus_read(m, pc == 0xc1115c ? a[5] + 0xa81 : 0x114, 1);
        d[0] = (d[0] & 0xffffff00u) | v;
        m68k_logic_sr(&sr, v, 1);
        O(pc == 0xc1115c ? 0x102D : 0x1038); next = pc + 4; break;
    }
    case 0xc11160:
        d[0] = (d[0] & 0xffff0000u) | m68k_shift_sr(&sr, 1, 1, d[0], 2, 2);
        O(0xE548); next = 0xc11162; break;
    case 0xc11162: {
        const int offset = (int16_t)d[0];
        a[0] = offset >= 0 && (unsigned)offset < sizeof handlers && !(offset & 3)
             ? handlers[offset / 4] : hle_bus_read(m, 0xc11168 + offset, 4);
        O(0x207B); next = 0xc11166; break;
    }
    case 0xc11166: O(0x4ED0); next = a[0]; break;

    /* Request 0 checks the slot count after reading the cartridge header. */
    case 0xc11174: case 0xc111a0: case 0xc111c2: {
        const unsigned off = pc == 0xc11174 ? 0xbbf : pc == 0xc111a0 ? 0xbe1 : 0xa80;
        const unsigned v = pc == 0xc111a0 ? 10 : 1;
        hle_bus_write(m, a[5] + off, 1, v);
        m68k_logic_sr(&sr, v, 1);
        O(0x1B7C); next = pc + 6; break;
    }
    case 0xc1117a: bios_jsr(ng_state(m), a, pc); O(0x4EBA); next = 0xc121d6; break;
    case 0xc1117e: case 0xc11192: case 0xc111a6: case 0xc111aa: case 0xc111c8: {
        const unsigned off = pc == 0xc111aa ? 0x9ec : (pc == 0xc11192 || pc == 0xc111a6) ? 0xaaf : 0xbbf;
        hle_bus_write(m, a[5] + off, 1, 0);
        m68k_logic_sr(&sr, 0, 1);
        O(0x422D); next = pc + 4; break;
    }
    case 0xc11182:
        m68k_cmp_sr(&sr, hle_bus_read(m, 0xd00109, 1), 8, 1);
        O(0x0C39); next = 0xc1118a; break;
    case 0xc1118a:
        if (m68k_cc_sr(sr, 7)) { BR(10); next = 0xc11368; }
        else { BR(12); next = 0xc1118e; }
        break;
    case 0xc1118e: bios_jsr(ng_state(m), a, pc); O(0x4EBA); next = 0xc11612; break;
    case 0xc11196: case 0xc111b8:
        d[0] = (d[0] & 0xffffff00u) | (pc == 0xc111b8);
        m68k_logic_sr(&sr, d[0], 1);
        O(0x103C); next = pc + 4; break;
    case 0xc1119a: case 0xc111bc:
        d[1] = (d[1] & 0xffffff00u) | (d[0] & 0xff);
        m68k_logic_sr(&sr, d[1], 1);
        O(0x1200); next = pc + 2; break;
    case 0xc1119c: case 0xc111be: BR(10); next = 0xc11286; break;

    /* Request 1 selects the menu or the cartridge entry via header byte $114. */
    case 0xc111b2:
        if (m68k_cc_sr(sr, 7)) { BR(10); next = 0xc111c2; }
        else { BR(8); next = 0xc111b4; }
        break;
    case 0xc111b4:
        d[0] = (d[0] & 0xffffff00u) | m68k_sub_sr(&sr, d[0], 1, 1);
        O(0x5300); next = 0xc111b6; break;
    case 0xc111b6:
        if (m68k_cc_sr(sr, 6)) { BR(10); next = 0xc111d2; }
        else { BR(8); next = 0xc111b8; }
        break;
    case 0xc111cc: O(0x4EF9); next = 0xc17e26; break;
    case 0xc111d2:
        hle_bus_write(m, a[5] + 0xa80, 2, 2);
        m68k_logic_sr(&sr, 2, 2);
        O(0x3B7C); next = 0xc111d8; break;
    case 0xc111d8: BR(10); next = 0xc11142; break;

    /* Menu message, timed VBlank loop and cartridge hand-off. */
    case 0xc111ea:
        m68k_logic_sr(&sr, hle_bus_read(m, 0xd00060, 2), 2);
        O(0x4A79); next = 0xc111f0; break;
    case 0xc111f0:
        if (m68k_cc_sr(sr, 7)) { BR(10); next = 0xc11260; }
        else { BR(12); next = 0xc111f4; }
        break;
    case 0xc111f4:
        hle_bus_write(m, 0x10fee1, 1, 0xff);
        m68k_logic_sr(&sr, 0xff, 1);
        O(0x13FC); next = 0xc111fc; break;
    case 0xc111fc:
        hle_bus_write(m, 0x3a0003, 1, d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        O(0x13C0); next = 0xc11202; break;
    case 0xc11202:
        hle_bus_write(m, a[5] + 0x9d8, 2, 0x12c);
        m68k_logic_sr(&sr, 0x12c, 2);
        O(0x3B7C); next = 0xc11208; break;
    case 0xc11208:
        hle_bus_write(m, 0x400002, 4, 0xeee0000);
        m68k_logic_sr(&sr, 0xeee0000, 4);
        O(0x23FC); next = 0xc11212; break;
    case 0xc11212:
        hle_bus_write(m, a[5] + 0xac2, 1, 0x1);
        m68k_logic_sr(&sr, 0x1, 1);
        O(0x1B7C); next = 0xc11218; break;
    case 0xc11218:
        a[0] = a[5] + 0xc00;
        O(0x41ED); next = 0xc1121c; break;
    case 0xc1121c:
        hle_bus_write(m, a[0], 4, 0xc111dc);
        a[0] += 4;
        m68k_logic_sr(&sr, 0xc111dc, 4);
        O(0x20FC); next = 0xc11222; break;
    case 0xc11222:
        hle_bus_write(m, a[0], 4, 0);
        a[0] += 4;
        m68k_logic_sr(&sr, 0, 4);
        O(0x4298); next = 0xc11224; break;
    case 0xc11224:
        hle_bus_write(m, a[0], 2, 0x5);
        a[0] += 2;
        m68k_logic_sr(&sr, 0x5, 2);
        O(0x30FC); next = 0xc11228; break;
    case 0xc11228:
        hle_bus_write(m, a[0], 2, 0x9f);
        a[0] += 2;
        m68k_logic_sr(&sr, 0x9f, 2);
        O(0x30FC); next = 0xc1122c; break;
    case 0xc1122c:
        hle_bus_write(m, a[0], 2, 0x108);
        a[0] += 2;
        m68k_logic_sr(&sr, 0x108, 2);
        O(0x30FC); next = 0xc11230; break;
    case 0xc11230:
        d[0] = (d[0] & 0xffffff00u) | hle_bus_read(m, 0xd00108, 1);
        m68k_logic_sr(&sr, d[0], 1);
        O(0x1039); next = 0xc11236; break;
    case 0xc11236:
        d[0] = (d[0] & 0xffffff00u) | m68k_add_sr(&sr, d[0], 0x31, 1);
        O(0x0600); next = 0xc1123a; break;
    case 0xc1123a:
        hle_bus_write(m, a[0], 1, d[0]);
        a[0] += 1;
        m68k_logic_sr(&sr, d[0], 1);
        O(0x10C0); next = 0xc1123c; break;
    case 0xc1123c:
        hle_bus_write(m, a[0], 1, 0xff);
        a[0] += 1;
        m68k_logic_sr(&sr, 0xff, 1);
        O(0x10FC); next = 0xc11240; break;
    case 0xc11240:
        hle_bus_write(m, a[0], 2, 0);
        a[0] += 2;
        m68k_logic_sr(&sr, 0, 2);
        O(0x4258); next = 0xc11242; break;
    case 0xc11242:
        hle_bus_write(m, a[5] + 0xabe, 4, a[0]);
        m68k_logic_sr(&sr, a[0], 4);
        O(0x2B48); next = 0xc11246; break;
    case 0xc11246:
        hle_bus_write(m, a[5] + 0xac2, 1, 0);
        m68k_logic_sr(&sr, 0, 1);
        O(0x422D); next = 0xc1124a; break;
    case 0xc1124a:
        sr = 0x2000;
        O(0x46FC); next = 0xc1124e; break;
    case 0xc1124e:
        bios_jsr(ng_state(m), a, pc);
        O(0x4EBA); next = 0xc1870c; break;
    case 0xc11252:
        sr = (sr & ~4u) | ((hle_bus_read(m, a[5] + 0xbdd, 1) & 2) ? 0 : 4);
        O(0x082D); next = 0xc11258; break;
    case 0xc11258:
        if (m68k_cc_sr(sr, 6)) { BR(10); next = 0xc11260; }
        else { BR(8); next = 0xc1125a; }
        break;
    case 0xc1125a:
        hle_bus_write(m, a[5] + 0x9d8, 2,
                      m68k_sub_sr(&sr, hle_bus_read(m, a[5] + 0x9d8, 2), 1, 2));
        O(0x536D); next = 0xc1125e; break;
    case 0xc1125e:
        if (m68k_cc_sr(sr, 6)) { BR(10); next = 0xc1124e; }
        else { BR(8); next = 0xc11260; }
        break;
    case 0xc11260:
        hle_bus_write(m, a[5] + 0xbe1, 1, 0xa);
        m68k_logic_sr(&sr, 0xa, 1);
        O(0x1B7C); next = 0xc11266; break;
    case 0xc11266:
        hle_bus_write(m, a[5] + 0xaaf, 1, 0x1);
        m68k_logic_sr(&sr, 0x1, 1);
        O(0x1B7C); next = 0xc1126c; break;
    case 0xc1126c:
        d[1] = (d[1] & 0xffffff00u) | 0x2;
        m68k_logic_sr(&sr, d[1], 1);
        O(0x123C); next = 0xc11270; break;
    case 0xc11270:
        d[0] = (d[0] & 0xffffff00u) | (d[1] & 0xff);
        m68k_logic_sr(&sr, d[0], 1);
        O(0x1001); next = 0xc11272; break;
    case 0xc11272:
        m68k_logic_sr(&sr, hle_bus_read(m, 0xd00043, 1), 1);
        O(0x4A39); next = 0xc11278; break;
    case 0xc11278:
        if (m68k_cc_sr(sr, 6)) { BR(10); next = 0xc11286; }
        else { BR(8); next = 0xc1127a; }
        break;
    case 0xc1127a:
        m68k_logic_sr(&sr, hle_bus_read(m, 0xd00034, 2), 2);
        O(0x4A79); next = 0xc11280; break;
    case 0xc11280:
        if (m68k_cc_sr(sr, 7)) { BR(10); next = 0xc11286; }
        else { BR(8); next = 0xc11282; }
        break;
    case 0xc11282:
        d[0] = (d[0] & 0xffffff00u) | 0x3;
        m68k_logic_sr(&sr, d[0], 1);
        O(0x103C); next = 0xc11286; break;
    case 0xc11286:
        hle_bus_write(m, a[5] + 0xab6, 4, 0);
        m68k_logic_sr(&sr, 0, 4);
        O(0x42AD); next = 0xc1128a; break;
    case 0xc1128a:
        hle_bus_write(m, a[5] + 0xaba, 4, 0);
        m68k_logic_sr(&sr, 0, 4);
        O(0x42AD); next = 0xc1128e; break;
    case 0xc1128e:
        video_port_write(m, 0x3c000c, 0x7);
        m68k_logic_sr(&sr, 0x7, 2);
        O(0x33FC); next = 0xc11296; break;
    case 0xc11296:
        sr = 0x2000;
        O(0x46FC); next = 0xc1129a; break;
    case 0xc1129a:
        hle_bus_write(m, 0x320000, 1, 0x3);
        m68k_logic_sr(&sr, 0x3, 1);
        O(0x13FC); next = 0xc112a2; break;
    case 0xc112a2:
        bios_jsr(ng_state(m), a, pc);
        O(0x4EBA); next = 0xc1870c; break;
    case 0xc112a6:
        sr = 0x2700;
        O(0x46FC); next = 0xc112aa; break;
    case 0xc112aa:
        video_port_write(m, 0x3c0006, 0x4000);
        m68k_logic_sr(&sr, 0x4000, 2);
        O(0x33FC); next = 0xc112b2; break;
    case 0xc112b2:
        hle_bus_write(m, a[5] + 0xaae, 1, d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        O(0x1B40); next = 0xc112b6; break;
    case 0xc112b6:
        d[1] |= 0x80;
        m68k_logic_sr(&sr, d[1], 1);
        O(0x0001); next = 0xc112ba; break;
    case 0xc112ba:
        hle_bus_write(m, a[5] + 0xa80, 1, d[1]);
        m68k_logic_sr(&sr, d[1], 1);
        O(0x1B41); next = 0xc112be; break;
    case 0xc112be:
        hle_bus_write(m, a[5] + 0xbbf, 1, 0);
        m68k_logic_sr(&sr, 0, 1);
        O(0x422D); next = 0xc112c2; break;
    case 0xc112c2:
        hle_bus_write(m, 0x3a0013, 1, d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        O(0x13C0); next = 0xc112c8; break;
    case 0xc112c8:
        hle_bus_write(m, 0x3a000d, 1, d[0]);
        m68k_logic_sr(&sr, d[0], 1);
        O(0x13C0); next = 0xc112ce; break;
    case 0xc112ce:
        O(0x4EF8); next = 0x122; break;

    /* Sound command, VBlank wait, then append the menu transfer list. */
    case 0xc17e26:
        ng_poke(m, 0x320000, 3); m68k_logic_sr(&sr, 3, 1);
        O(0x13FC); next = 0xc17e2e; break;
    case 0xc17e36: case 0xc17e3a:
        hle_bus_write(m, a[5] + (pc == 0xc17e36 ? 0x9d8 : 0x9e6), 2, d[0]);
        m68k_logic_sr(&sr, d[0], 2);
        O(0x3B40); next = pc + 4; break;
    case 0xc17e3e:
        ng_poke(m, 0x3a0001, (uint8_t)d[0]); m68k_logic_sr(&sr, d[0], 1);
        O(0x13C0); next = 0xc17e44; break;
    case 0xc17e44: sr &= 0xf0ff; O(0x027C); next = 0xc17e48; break;
    case 0xc17e48: case 0xc17e62:
        bios_jsr(ng_state(m), a, pc); O(0x4EBA); next = 0xc1870c; break;
    case 0xc17e4c: case 0xc17e5e: {
        const unsigned v = hle_bus_read(m, a[5] + 0xac2, 1);
        const int add = pc == 0xc17e4c;
        hle_bus_write(m, a[5] + 0xac2, 1, add ? m68k_add_sr(&sr, v, 1, 1) : m68k_sub_sr(&sr, v, 1, 1));
        O(add ? 0x522D : 0x532D); next = pc + 4; break;
    }
    case 0xc17e50:
        a[0] = hle_bus_read(m, a[5] + 0xabe, 4);
        O(0x206D); next = 0xc17e54; break;
    case 0xc17e54:
        hle_bus_write(m, a[0], 4, 0xc17ef0);
        a[0] += 4; m68k_logic_sr(&sr, 0xc17ef0, 4);
        O(0x20FC); next = 0xc17e5a; break;
    case 0xc17e5a:
        hle_bus_write(m, a[5] + 0xabe, 4, a[0]);
        m68k_logic_sr(&sr, a[0], 4);
        O(0x2B48); next = 0xc17e5e; break;
    default: return 0;
    }
    ng_bios_hle_set_regs(m, d, a);
    ng_bios_hle_set_sr(m, sr);
    ng_set_pc(m, next);
    ng_bios_hle_work(m, cycles, instructions);
    return 1;
}

int ng_bios_hle_step(NgMachine *m, uint32_t pc, uint16_t op)
{
    (void)op;
    struct NgBiosHle *h = hle_of(m);
    if (!h || !h->armed) return 0;
    if (!h->keep_rom && h->menu_wait && !h->menu_launched && h->menu_launch_frame) {
        NgState *s = ng_state(m);
        if (pc == 0xc1802e) {
            uint32_t d[8], a[8];
            ng_bios_hle_regs(m, d, a);
            hle_poke(m, 0x320000, 2);
            /* ANDI.W #1,D0, BNE, RTS and BRA back to the phase update. */
            d[0] &= 0xffff0001u;
            ng_bios_hle_set_regs(m, d, a);
            ng_bios_hle_work(m, 64, 5);
            ng_set_pc(m, 0xc17e4c);
            return 1;
        }
        if (pc == 0xc17e66 && s->wram[0xfd81] == 1) {
            if (!s->wram[0xfcd8] && !s->wram[0xfcd9]) {
                logo_begin(m);
            } else {
                if (!s->wram[0xfcd8] && s->wram[0xfcd9] == 7) {
                    logo_highlight(m);
                    ng_set_pc(m, 0xc17e4c);
                    return 1;
                }
                if (!s->wram[0xfcd8] && s->wram[0xfcd9] == 5) {
                    logo_reveal(m);
                    ng_set_pc(m, 0xc17e4c);
                    return 1;
                }
                /* Both vertical zoom phases handle their deferred palette. */
                if (!s->wram[0xfcd8] && (s->wram[0xfcd9] == 3 || s->wram[0xfcd9] == 4)) {
                    logo_vertical_zoom(m, s->wram[0xfcd9] == 4);
                    ng_set_pc(m, 0xc17e4c);
                    return 1;
                }
                if (wram_rd32(s, 0xfce8) == 0xc1f03e && s->wram[0xfce7]) {
                    for (unsigned i = 0; i < 5; ++i)
                        ng_bios_hle_palette_write(m, 0xf1 + i, i < 2 ? 0 : 0xfff);
                    ng_bios_hle_palette_write(m, 0xfff, 0xfff);
                    s->wram[0xfce7] = 0;
                }
                if (!s->wram[0xfcd8] && s->wram[0xfcd9] == 1) {
                    logo_expand(m);
                    return 1;
                }
                if (!s->wram[0xfcd8] && (s->wram[0xfcd9] == 2 || s->wram[0xfcd9] == 6 || s->wram[0xfcd9] == 8)) {
                    logo_hold(m);
                    return 1;
                }
                h->menu_active = 1;
                h->menu_last_frame = s->frame;
                ng_set_pc(m, NG_HLE_MENU_PC);
            }
            return 1;
        }
        if (pc == 0xc17f6a) {
            logo_finish_setup(m);
            return 1;
        }
    }
    if (h->credit_pending && pc == 0xc11752) {
        /* $C11752..$C11778 of the ROM credit path, executed after the
         * cartridge's $128 handler returns: a credit applied, so publish
         * $10FD81=3, arm the credit clear ($FEE1/$FDDA/$FEE0) and return to
         * the cartridge at its original SYSTEM_IO call frame. */
        NgState *st = ng_state(m);
        if (st->wram[0xFDB4] & 0x0f) {
            st->wram[0xFD81] = 3;
            st->wram[0xFEE1] = 1;
            st->wram[0xFDDA] = 0;
            st->wram[0xFEE0] = 0;
            if (h->v->slotcfg == cfg_us) {
                st->wram[0xFDDB] = 0;
                for (unsigned slot = 0; slot < 2; ++slot) {
                    if (st->wram[0xFDB4] & (1u << slot)) debit_slot(st, slot, 1);
                }
            } else {
                st->sram[0x34] = st->sram[0x35] = 0;
                st->sram[0x24] = st->sram[0x25] = 0;
            }
        }
        h->credit_pending = 0;
        h->credit_guarded = 0;
        ng_bios_hle_set_a7(m, h->credit_a7);
        ng_bios_hle_return(m);
        return 1;
    }
    if (h->menu_active && pc == NG_HLE_MENU_PC) {
        hle_menu_tick(m);
        if (h->menu_active) return 0;   /* let the parked bra loop run */
        return 1;                       /* launched: PC is now $122 */
    }
    if (!h->keep_rom && (bios_routine(m, pc) || bios_video(m, pc) || bios_sound(m, pc) ||
                        bios_cart_header(m, pc) || bios_handoff(m, pc) ||
                        bios_relaunch(m, pc) || bios_next_slot(m, pc) || bios_launch_return(m, pc))) return 1;
    if (pc == 0xc18462 && !h->keep_rom) {
        controller_setup(m, 0, 0);
        ng_bios_hle_return(m);
        return 1;
    }
    const Hook *hk = hook_at(pc);
    if (hk && hk->kind == H_RESET && !h->keep_rom) {
        hle_warm_reset(m);
        return 1;
    }
    if (!hk || ((hk->kind == H_ENTRY || hk->kind == H_RESET) && h->keep_rom)) {
        /* a BIOS fetch outside the hook table: report it, serve nothing */
        if (hle_trace())
            fprintf(stderr, "NGHLE f=%llu cyc=%llu pc=%06x: no hook\n",
                    (unsigned long long)ng_state(m)->frame,
                    (unsigned long long)ng_state(m)->cycle, pc);
        return 0;
    }
    if (hle_trace() || getenv("NG_HLE_HOOKS"))
        fprintf(stderr, "NGHOOK f=%llu cyc=%llu pc=%06x kind=%d\n",
                (unsigned long long)ng_state(m)->frame,
                (unsigned long long)ng_state(m)->cycle, pc, (int)hk->kind);
    /* Services the HLE does not reimplement yet: when the real BIOS image is
     * present (armed differential), let its own code run so the comparison
     * measures the ports that *are* reimplemented instead of a no-op stub. */
    if (h->keep_rom) {
        switch (hk->kind) {
        case H_CREDIT_DOWN:
            if (h->v->slotcfg == cfg_us) break;
            return 0;
        case H_READ_CALENDAR: case H_SETUP_CALENDAR:
        case H_CARD_ERROR: case H_HOW_TO_PLAY:
            return 0;
        default: break;
        }
    }
    ng_set_pc(m, pc + 2);
    service(m, hk);
    if (hk->cycles) ng_bios_hle_spend(m, hk->cycles);
    return 1;
}

/* -------------------------------------------------------------------- boot */

/* The BIOS state at the game hand-off, reconstructed in C from what the real
 * BIOS leaves behind, per cartridge.  No machine snapshot is shipped: every
 * byte below is either a BIOS constant (the defaults page it writes into the
 * battery-backed RAM and the work page it rewrites every boot) or a value read
 * from the cartridge header (NGM number and title).  The boot then runs the
 * game's own entry at $122 on the emulated 68000, exactly where the real BIOS
 * jumps, so the game performs its own initialisation. */

/* Battery-backed RAM, built the way the BIOS builds it on a virgin battery:
 * backup init ($C125F4), the system init ($C11DB0: calendar, date records,
 * per-month areas, slot tables) and the per-game record ($C121D6).  Offsets
 * are from $D00000; the BIOS addresses them off a4=$D08000.  Nothing here is
 * a dump: dates and times come from the machine's calendar, the slot count
 * from the board ports, the game entry from the cartridge header. */
static const uint8_t bios_sram_banner[16] = {'B','A','C','K','U','P',' ','R','A','M',' ','O','K',' ','!',0x80};

static uint8_t bcd_to_bin(uint8_t v) { return (uint8_t)((v >> 4) * 10 + (v & 15)); }
static void w32be(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = (uint8_t)v; }
static uint32_t r32be(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

/* 16-byte record cleared then stamped with the current date long ($C12592) */
static void sram_dated_record(uint8_t *S, uint32_t base, unsigned index)
{
    memset(S + base + index * 16, 0, 16);
    memcpy(S + base + index * 16, S + 0x104, 4);
}

/* $C125F4: backup RAM initialisation (the memory is first cleared) */
static void bios_backup_init(uint8_t *S, const uint8_t *slotcfg)
{
    memcpy(S + 0x10, bios_sram_banner, 16);
    memcpy(S + 0x3A, slotcfg, 13);
    S[0x122] = 0x23;
    for (unsigned i = 0; i < 8; ++i) { S[0x124 + i * 4 + 2] = S[0x124 + i * 4 + 3] = 0xff; }
    w32be(S + 0x1AC, 0xf0f0f0f0);
    S[0x1B0] = S[0x1B1] = 0xff;
}

/* $C11DB0 + $C121D6 for the single cartridge slot 0 */
static void bios_system_init(NgMachine *m, uint8_t *S, const uint8_t *p, uint32_t psize,
                             uint32_t title, const uint8_t *cart_header_ok)
{
    uint64_t cal = ng_rtc_calendar(m);
    uint8_t date[7], tm[3];
    date[0] = (uint8_t)(cal >> 40);                    /* year (BCD) */
    unsigned month = (cal >> 36) & 15;                 /* uPD4990 hex month */
    date[1] = (uint8_t)(month > 9 ? month + 6 : month);/* -> BCD ($C12C78) */
    date[2] = (uint8_t)(cal >> 24);                    /* day */
    date[3] = (uint8_t)((cal >> 32) & 15);             /* weekday */
    tm[0] = (uint8_t)(cal >> 16); tm[1] = (uint8_t)(cal >> 8); tm[2] = (uint8_t)cal;

    S[0x5E] = S[0x5F] = 0xff;
    S[0x60] = S[0x61] = 0;
    memset(S + 0x48, 0, 4);
    memset(S + 0x20, 0, 4);
    S[0x4C] = 0x3b;
    memset(S + 0x24, 0, 22);
    /* wall clock words: hour*4, minute, second (binary) and the 60-second marker */
    S[0x5A] = (uint8_t)(bcd_to_bin(tm[0]) << 2);
    S[0x5B] = bcd_to_bin(tm[1]);
    S[0x5C] = bcd_to_bin(tm[2]);
    S[0x5D] = 0x3b;      /* reset value $3C, one V-blank tick already taken */

    int new_date = memcmp(date, S + 0x104, 3) != 0;
    if (new_date) {
        uint8_t old_month = S[0x105];
        memcpy(S + 0x104, date, 4);
        unsigned idx = S[0x122] + 1;
        if (idx >= 0x24) idx = 0;
        S[0x122] = (uint8_t)idx;
        sram_dated_record(S, 0x9DE0, idx);
        sram_dated_record(S, 0x9BA0, idx);
        w32be(S + 0x112, 0xD00000 + 0x9BA0 + idx * 16);
        if (S[0x105] != old_month) {
            unsigned m16 = (unsigned)(bcd_to_bin(S[0x105]) - 1) * 16;
            memset(S + 0xA0E0 + m16, 0, 16);
            memset(S + 0xA020 + m16, 0, 16);
            w32be(S + 0x116, 0xD00000 + 0xA020 + m16);
            for (unsigned k = 0; k < 8; ++k) memset(S + 0x9520 + m16 + 0xC0 * k, 0, 16);
        }
    }

    /* slot count from the board: $300081 bit 6 (test switch) and $320001
     * bit 5 (MVS slot jumper) select 2, 4 or 6 slots */
    unsigned n = hle_of(m)->v->slots;
    if (n == 2 && (ng_peek16(m, 0x300080) & 0x40)) {
        n = 6;
        if (!(ng_peek16(m, 0x320000) & 0x20)) n = 4;
    }
    S[0x47] = (uint8_t)n;

    /* slot scan ($C11F5A): slot 0 holds the cartridge, the others are empty */
    uint32_t a3[8], a3c[8];
    for (unsigned i = 0; i < 8; ++i) { a3[i] = 0xffff; a3c[i] = 0; }
    S[0x58] = 0xff;
    int cart = cart_header_ok != NULL;
    if (cart) {
        a3[0] = (uint32_t)(p[0x108] << 8 | p[0x109]) << 16 | 0xffff;
        if (p[0x114] == 0) S[0x58] = 0;
    }
    /* merge into the battery tables ($C12074..$C12142): all empty on a virgin
     * battery, so the slot table takes the scan and the spare entries come
     * from the 8 x {0000FFFF,0} defaults at $164 */
    /* the spare-entry table: {0000FFFF,0} x 8 on the 2-slot BIOS builds; the
     * 4-slot builds leave {0000FFFF,0000FFFF} for the n live slots and zeros
     * after (observed against the real BIOS images) */
    for (unsigned i = 0; i < 8; ++i) {
        int four = hle_of(m)->v->slots == 4;
        w32be(S + 0x164 + i * 8, four && i >= n ? 0 : 0xffff);
        w32be(S + 0x168 + i * 8, four && i < n ? 0xffff : 0);
    }
    for (unsigned i = 0; i < 8; ++i) {
        w32be(S + 0x124 + i * 4, i < n ? a3[i] : 0xffff);
        w32be(S + 0x144 + i * 4, i < n ? a3c[i] : 0);
    }
    for (unsigned i = 0; i < 8; ++i)
        if (r32be(S + 0x124 + i * 4) >> 16 && (r32be(S + 0x124 + i * 4) & 0xffff) == 0xffff)
            memcpy(S + 0x144 + i * 4, S + 0x104, 4);   /* $C12142 stamps new games */

    /* per-game record ($C121D6): slot 0's game takes the first free index */
    if (cart && (r32be(S + 0x124) >> 16)) {
        unsigned d0 = 0;
        for (;;) {                       /* first index no entry's low byte claims */
            unsigned i = 0;
            while (i < 8 && S[0x124 + i * 4 + 3] != d0) ++i;
            if (i == 8) break;
            ++d0;
        }
        S[0x126] = (uint8_t)(d0 >> 8); S[0x127] = (uint8_t)d0;
        S[0x11A + d0] = 0;
        static const uint32_t game_area[8] = {0x8320, 0x8560, 0x87A0, 0x89E0, 0x8C20, 0x8E60, 0x90A0, 0x92E0};
        static const uint32_t clear_area[8] = {0x9520, 0x95E0, 0x96A0, 0x9760, 0x9820, 0x98E0, 0x99A0, 0x9A60};
        memset(S + game_area[d0], 0, 0x240);
        sram_dated_record(S, game_area[d0], 0);
        memset(S + 0x9B20 + d0 * 16, 0, 16);
        memset(S + 0xA1A0 + 0x60 * d0, 0, 0x60);
        memset(S + 0x200 + d0 * 4, 0, 4);
        memset(S + clear_area[d0], 0, 0xC0);
        S[0x108] = 0;
        if (title + 16 <= psize) memcpy(S + 0x2A0 + d0 * 16, p + title, 16);
    }
}

/* Work page the BIOS keeps in WRAM when it jumps to $122.  $10FD80.. is the
 * BIOS/game contract, $10FD94.. the four controller records, $10FDBE the
 * message queue, $10FEC6 its cursor.  $10FD88..$10FD93 holds the soft-DIP
 * choices; the virgin-battery defaults are the same on every cartridge. */
static void boot_work_page(uint8_t *w, const uint8_t *rec, unsigned region)
{
    w[0xFD80] = 0x80;                  /* BIOS/game handshake, asserted */
    w[0xFD82] = 0x80;                  /* MVS session, game running */
    w[0xFD83] = (uint8_t)region;       /* BIOS region byte */
    /* per-game soft-DIP defaults: the title record's first four bytes.
     * Most sets leave them 0xFF (all switches off); a few (Super Baseball
     * 2020: 03 00 03 00) pre-select options. */
    if (rec) memcpy(w + 0xFD84, rec, 4);
    else memset(w + 0xFD84, 0xff, 4);
    w[0xFD94] = 0x04;                  /* controller record 0 type */
    w[0xFD99] = 0x08;                  /* controller records 1..3 */
    w[0xFD9F] = 0x08;
    w[0xFDBE] = 0x00; w[0xFDBF] = 0x10; w[0xFDC0] = 0xFF; w[0xFDC1] = 0x00;
    w[0xFE8B] = 0x01;                  /* RTC serial latch idle */
    w[0xFEC6] = 0x00; w[0xFEC7] = 0x10; w[0xFEC8] = 0xFE; w[0xFEC9] = 0xCA;
    w[0xFEDE] = 0x7f; w[0xFEDF] = 0x7f;
    w[0xFEE4] = 0x01;                  /* VBlank counter */
    w[0xFEED] = 0x08;
    w[0xFEF3] = 0x08;

    /* Soft-DIP choices decoded from the cartridge's title record (the 16
     * bytes that follow the 16-byte title).  The BIOS stores packed nibbles;
     * the work page keeps the decoded fields.  Verified against the real
     * hand-off on every cartridge of the corpus. */
    /* The BIOS copies the record with a literal loop (ROM $C11616): four
     * bytes raw, two bytes raw, then twelve bytes shifted right by four into
     * $FD8A..$FD95.  $FD94/$FD95 are therefore not a controller constant but
     * the high nibbles of the two bytes that follow the 16-byte record. */
    if (rec) {
        w[0xFD88] = rec[4];
        w[0xFD89] = rec[5];
        for (unsigned i = 0; i < 12; ++i)
            w[0xFD8A + i] = (uint8_t)(rec[6 + i] >> 4);
    }
    /* The soft-DIP loop also writes $FD95, but the controller poll that runs
     * every VBlank overwrites record byte 1 with the detected pad state; with
     * no input held that byte is zero at hand-off on every cartridge. */
    w[0xFD95] = 0x00;
    /* $FEE8/$FEE9 is the BIOS's copy of the $FD94/$FD95 record (ROM
     * $C185E6), so it follows the soft-DIP word, not a fixed type. */
    w[0xFEE8] = w[0xFD94]; w[0xFEE9] = w[0xFD95];
}

/* VRAM at hand-off: the self-test's walking pattern, the blank fix layer and
 * the two blank sprite tables.  Cartridge-independent, verified across the
 * corpus; generated from the BIOS's own fill sequence rather than stored. */
static void boot_vram(uint16_t *v)
{
    for (unsigned i = 0; i < 0x8800; ++i) v[i] = 0xFFFF;      /* power-on state */
    for (unsigned i = 0; i < 0x40; i += 2) v[i] = 0x00FF;     /* LSP marker */
    for (unsigned i = 0x40; i <= 0x4F60; i += 2) v[i] = 0x0000;/* cleared sprite area */
    for (unsigned i = 0x4F61; i < 0x7000; ++i) v[i] = (uint16_t)i; /* walking test */
    for (unsigned i = 0x7000; i < 0x7020; ++i) v[i] = 0x0020;
    for (unsigned i = 0x7020; i < 0x74E0; ++i) v[i] = 0xFFFF;
    for (unsigned i = 0x74E0; i < 0x7500; ++i) v[i] = 0x0020;
    for (unsigned i = 0x7500; i < 0x8000; i += 2) v[i] = 0x0000;
    for (unsigned i = 0x8000; i < 0x8200; ++i) v[i] = 0x0FFF;
    for (unsigned i = 0x8200; i < 0x8400; ++i) v[i] = 0x0000;
    for (unsigned i = 0x8400; i < 0x8600; ++i) v[i] = 0xBE00;
    for (unsigned i = 0x8600; i < 0x8800; ++i) v[i] = 0x0000;
}

/* Cartridge title record: its CPU address is the pointer in the header
 * selected by the BIOS revision ($116 + 4*2 for the euro/MVS BIOS).  A
 * pointer into the banked window ($200000..) carries the bank offset. */
static uint32_t cart_title(NgMachine *m, const NgRoms *roms, uint32_t *offset)
{
    const uint8_t *tpp = roms->p.bytes + 0x116 + 4 * hle_of(m)->v->region;
    uint32_t tp = r32be(tpp);
    *offset = tp & 0xfffff;
    if (tp >= 0x200000) *offset += ng_state(m)->p_bank;
    return tp;
}

/* Video, work page, board and CPU state at the BIOS's `jmp $122.w`. */
static void cart_handoff(NgMachine *m, const NgRoms *roms, int cold)
{
    NgState *s = ng_state(m);
    uint32_t title, tp = cart_title(m, roms, &title);
    memset(s->wram, 0, sizeof s->wram);
    memset(s->palette, 0, sizeof s->palette);
    boot_vram(s->vram);
    /* the BIOS reads 18 bytes past the record start (rec[6..17]), not just
     * the 16-byte record; guard the extra two bytes too */
    const uint8_t *rec = title + 0x22 <= roms->p.size ? roms->p.bytes + title + 0x10 : NULL;
    boot_work_page(s->wram, rec, hle_of(m)->v->region);

    /* board state left by the BIOS: cart memory visible at 0, MVS sound map,
     * auto-animation running, IRQ4 armed, video ports on their boot values */
    s->sys = 0xa6;
    s->irq = 0;
    s->vaddr = 0x40;
    s->vmod = 2;
    s->vmode = 0x4000;
    s->vread = s->vram[0x40];
    if (cold) {
        /* The BIOS sets VMODE before the first visible line. Entry is past
         * that line, so the current frame has already ticked. A zero timer
         * reloads on the next tick, giving a period of reload + 1. */
        unsigned period = (s->vmode >> 8) + 1;
        s->anim = (uint8_t)((s->frame + period - 1) / period);
        s->anim_timer = (uint8_t)((period - s->frame % period) % period);
    } else {
        s->anim = 5;
        s->anim_timer = 46;
    }
    s->nmi_enable = 1;
    s->sound_pending = s->sound_command = s->sound_reply = 0;
    s->timer_reload = 0;
    s->m_bank[0] = 0x1e; s->m_bank[1] = 0x0e;
    s->m_bank[2] = 0x06; s->m_bank[3] = 0x02;
    s->board_io[24] = 0xdf;
    s->board_io[32] = 0xff;
    s->input.dips = 0xff;

    /* CPU: the register file the BIOS leaves behind (d1=2|$80 is the MVS
     * session flag, d7=$FFFF the cleared work registers, a5=$10F300 the BIOS
     * stack base), then a jump to the cartridge entry at $122. */
    static const uint32_t d[8] = {0, 0x80, 0, 0, 0, 0, 0, 0xffff};
    const uint32_t a[8] = {tp + 0x22, 0x10fd96, 0xd00124, 0x10fd00,
                           0xd08000, 0x10f300, 0xc11b3e, 0x10f300};
    ng_bios_hle_set_regs(m, d, a);
    ng_set_pc(m, 0x122);
    /* interrupts open: some carts (Metal Slug 2, KOF97...) spin through a long
     * delay in their start-up call and rely on the V-blank handler to feed the
     * watchdog */
    ng_bios_hle_set_sr(m, getenv("NG_SR") ? 0x2000 : 0x2704);
}

/* A watchdog (or software) reset once a cart is running.  Several carts end
 * their start-up call in a delay that lets the watchdog bite (Metal Slug 2,
 * Art of Fighting 3, Samurai Shodown IV, Pulstar...).  The real BIOS boots
 * again, keeps the battery RAM, and calls the cart with user request 2. */
static void hle_warm_reset(NgMachine *m)
{
    NgState *s = ng_state(m);
    NgRoms roms;
    ng_cart_roms(m, &roms);
    cart_handoff(m, &roms, 0);
    s->wram[0xFD80] = 0x82;
    s->wram[0xFDAE] = 2;
    s->wram[0xFDAF] = 1;
    s->watchdog_at = s->cycle + NG_WATCHDOG_CYCLES;
    ng_bios_hle_invalidate_picture(m);
}

/* Reconstruct the machine state the BIOS leaves at `jmp $122.w`. */
static int boot_from_cart(NgMachine *m)
{
    NgState *s = ng_state(m);
    NgRoms roms;
    ng_cart_roms(m, &roms);
    const uint8_t *p = roms.p.bytes;
    uint32_t psize = roms.p.size;
    if (!p || psize < 0x122) return 0;

    memset(s->sram, 0, sizeof s->sram);
    memset(s->zram, 0, sizeof s->zram);
    /* Euro SP-S2 reaches the cartridge entry at cycle 56756274.
     * Start at the actual JMP destination, before the first wait loop. */
    int euro = !strcmp(hle_of(m)->v->name, "euro");
    unsigned entry = euro ? 188466 : 188332;
    ng_bios_hle_set_timeline(m, 280, 279ull * NG_FRAME_CYCLES + entry);
    /* Cold SP-S2 executes JMP $122 at $C112CE after 6,750,135 instructions. */
    if (euro) ng_bios_hle_work(m, 0, 6750136);
    cart_handoff(m, &roms, 1);
    if (euro && roms.sm1.size && !ng_bios_hle_euro_sound(m)) return 0;

    /* battery-backed RAM: virgin battery initialised the way the BIOS does it */
    uint32_t title;
    cart_title(m, &roms, &title);
    bios_backup_init(s->sram, hle_of(m)->v->slotcfg);
    bios_system_init(m, s->sram, p, psize, title, memcmp(p + 0x100, "NEO-GEO", 7) == 0 ? p : NULL);

    if (getenv("NG_MENU_TRACE")) fprintf(stderr, "NGMENU boot wait=%d frame=%llu\n", hle_of(m)->menu_wait, (unsigned long long)s->frame);
    /* uPD4990A serial phase the BIOS leaves behind (constant across carts):
     * the pulse/data origins are board counters, not part of the cartridge
     * contract, and a wrong origin shifts the $320001 RTC bit the game polls */
    s->rtc_shift = 0;
    /* SP-S2 strobes shift mode at cycle 56023402. Reading the date
     * clocks out the serial bits but leaves the command latched. */
    if (euro) s->rtc_command = 1;
    s->rtc_pulse_origin = 50516290;
    s->rtc_data_origin = 56022228;
    s->rtc_half_period = 1464;
    s->rtc_data_period = 0;

    if (euro) {
        /* SP-S2 samples the coin/RTC port at $C12768, 3266 cycles before
         * entering the cartridge. With cleared history every set bit is
         * also a rising edge. The next input poll shifts $21 into $20. */
        uint8_t sample = (uint8_t)~hle_peek16_at(m, 0x320001, s->cycle - 3266);
        s->sram[0x21] = s->sram[0x22] = sample;
    }

    /* the real BIOS spends the rest of frame 279 and all of frame 280 running
     * the cartridge's entry/IRQ code before the first compared frame; do the
     * same so the timeline (and the movie offset) lines up */
    static int no_frame = -1;
    if (no_frame < 0) no_frame = getenv("NG_BOOT_NOFRAME") != NULL;
    if (!no_frame && !ng_frame(m)) return 0;
    ng_bios_hle_invalidate_picture(m);
    return 1;
}

int ng_bios_hle_boot(NgMachine *m)
{
    struct NgBiosHle *h = hle_of(m);
    if (!h || !h->armed) return 0;
    return boot_from_cart(m);
}

void ng_bios_hle_wait_start(NgMachine *m, int on)
{
    struct NgBiosHle *h = hle_of(m);
    if (getenv("NG_MENU_TRACE")) fprintf(stderr, "NGMENU set wait=%d armed=%d\n", on, h ? h->armed : -1);
    if (h && h->armed) h->menu_wait = on ? 1 : 0;
}

int ng_bios_hle_offset(const NgMachine *m, uint32_t *boot_frames, uint64_t *cycle)
{
    struct NgBiosHle *h = hle_of(m);
    if (!h || !h->armed) return 0;
    const NgState *s = ng_state(m);
    if (boot_frames) *boot_frames = (uint32_t)s->frame;
    if (cycle) *cycle = s->cycle;
    return 1;
}

/* The variant actually serving the machine (auto-detected at boot when the
 * requested one ships no frozen state for the cart); NULL when not armed. */
const char *ng_bios_hle_variant_name(const NgMachine *m)
{
    struct NgBiosHle *h = hle_of(m);
    return h && h->armed ? h->v->name : NULL;
}
