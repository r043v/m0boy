/*
 * cgb_boot_palettes - what the Game Boy Color boot ROM colours a DMG
 * cartridge with, observed by running it.
 *
 *   cgb_boot_palettes BOOT.gbc --sweep OUT.h [CACHE]
 *                                              observe everything, write the tables
 *                                              (CACHE keeps the title observations)
 *   cgb_boot_palettes BOOT.gbc --check         compare runtime/gbl_cgb_palettes.h
 *   cgb_boot_palettes BOOT.gbc --show SUM LETTER BUTTONS [LICENSEE]
 *
 * The boot ROM runs on this project's runtime with a synthetic cartridge
 * header (title bytes, licensee, valid logo and checksum) and a held button
 * set; at the cartridge's first instruction the colour palette RAM is read
 * (BG palette 0, OBJ palettes 0 and 1).  Only those colours and the title /
 * button correspondence are kept: no byte of the boot ROM.
 *
 * Without a boot ROM the program exits 77 (ctest skip).
 */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "gbl.h"
#include "gbl_cgb_palettes.h"
#include "gbl_internal.h"

#define BOOT_SIZE 0x900
#define ROM_SIZE 0x8000
#define WORKERS 6

static uint8_t rom[ROM_SIZE];
const uint8_t *gbl_rom = rom;
const uint32_t gbl_rom_size = ROM_SIZE;
const gbl_bank_table gbl_tables[2] = {{0, 0, 0, 0}, {0, 0, 0, 0}};
const uint16_t gbl_table_count = 2;

static uint8_t boot[BOOT_SIZE];
static jmp_buf done;
static uint32_t stop_frame;
uint16_t *gbl_platform_line_begin(uint8_t ly) { (void)ly; return 0; }
void gbl_platform_line_end(uint8_t ly) { (void)ly; }
int gbl_platform_line_check(uint8_t ly, uint32_t sig) { (void)ly; (void)sig; return 1; }
void gbl_platform_vblank(void) {
    /* the cartridge's loop is reached, or the boot never ends */
    if ((gbr.pc >= 0x100 && gbr.pc <= 0x102) || gbl_frame >= stop_frame) longjmp(done, 1);
}

/* Three 4-colour palettes as the palette RAM holds them (BGR555). */
typedef struct { uint16_t obj0[4], obj1[4], bg[4]; } Colours;

/* the logo the boot ROM checks: mandatory cartridge header data */
static const uint8_t logo[48] = {
    0xce, 0xed, 0x66, 0x66, 0xcc, 0x0d, 0x00, 0x0b, 0x03, 0x73, 0x00, 0x83,
    0x00, 0x0c, 0x00, 0x0d, 0x00, 0x08, 0x11, 0x1f, 0x88, 0x89, 0x00, 0x0e,
    0xdc, 0xcc, 0x6e, 0xe6, 0xdd, 0xdd, 0xd9, 0x99, 0xbb, 0xbb, 0x67, 0x63,
    0x6e, 0x0e, 0xec, 0xcc, 0xdd, 0xdc, 0x99, 0x9f, 0xbb, 0xb9, 0x33, 0x3e,
};

/* A DMG cartridge whose 16 title bytes add up to `sum` with `letter` as the
 * 4th.  licensee: 1 = old code $01, 2 = new code "01", 0 = neither. */
static void cartridge(unsigned sum, unsigned letter, unsigned licensee) {
    memset(rom, 0, sizeof rom);
    /* the boot ROM sits over $0000-$00FF and $0200-$08FF; the header window
     * and the cartridge's loop stay the cartridge's */
    memcpy(rom, boot, 0x100);
    memcpy(rom + 0x200, boot + 0x200, BOOT_SIZE - 0x200);
    rom[0x100] = 0x18; rom[0x101] = 0xfe; /* jr $0100 */
    memcpy(rom + 0x104, logo, sizeof logo);
    rom[0x134 + 3] = (uint8_t)letter;
    rom[0x134] = (uint8_t)(sum - letter); /* $0143 stays 0: a DMG cartridge */
    rom[0x14b] = licensee == 1 ? 0x01 : licensee == 2 ? 0x33 : 0x00;
    if (licensee == 2) { rom[0x144] = '0'; rom[0x145] = '1'; }
    uint8_t c = 0;
    for (unsigned a = 0x134; a <= 0x14c; a++) c = (uint8_t)(c - rom[a] - 1);
    rom[0x14d] = c;
}

/* Run the boot ROM to the cartridge; returns 0 when it never got there. */
static int run(uint8_t buttons, Colours *out) {
    gbl_set_buttons(buttons);
    gbl_power_on();
    /* a colour console running a 2304-byte boot ROM: registers at zero, the
     * divider reset, the LCD off until the boot turns it on, IF clear */
    gbl_cgb = 1;
    gbr.pc = gbr.sp = gbr.bc = gbr.de = gbr.hl = 0;
    gbr.a = gbr.nf = gbr.hf = gbr.cf = 0;
    gbr.zr = 1;
    gbl_wr(0xff04, 0);
    gbl_wr(0xff40, 0);
    gbl_io[0x0f] = 0;
    gbl_update_evt();
    gbl_interp_only = 1;
    gbl_skip_render = 1;
    stop_frame = gbl_frame + 320; /* the boot takes under 200 frames */
    if (!setjmp(done)) gbl_run();
    if (gbr.pc < 0x100 || gbr.pc > 0x101) return 0;
    for (unsigned i = 0; i < 4; i++) {
        out->obj0[i] = (uint16_t)((gbl_cgb_pal[1][2 * i] | gbl_cgb_pal[1][2 * i + 1] << 8) & 0x7fff);
        out->obj1[i] = (uint16_t)((gbl_cgb_pal[1][8 + 2 * i] | gbl_cgb_pal[1][9 + 2 * i] << 8) & 0x7fff);
        out->bg[i] = (uint16_t)((gbl_cgb_pal[0][2 * i] | gbl_cgb_pal[0][2 * i + 1] << 8) & 0x7fff);
    }
    return 1;
}

static Colours observe(unsigned sum, unsigned letter, unsigned licensee, uint8_t buttons) {
    Colours c;
    cartridge(sum, letter, licensee);
    if (!run(buttons, &c)) {
        fprintf(stderr, "no hand-off: sum %02x letter %02x licensee %u buttons %02x (pc %04x)\n",
                sum, letter, licensee, buttons, gbr.pc);
        exit(1);
    }
    return c;
}

/* ---- what the committed tables say ---------------------------------------- */

static Colours table_colours(unsigned combo) {
    Colours c;
    for (unsigned i = 0; i < 4; i++) {
        c.obj0[i] = gbl_cgb_boot_colors[gbl_cgb_boot_combos[combo][0]][i];
        c.obj1[i] = gbl_cgb_boot_colors[gbl_cgb_boot_combos[combo][1]][i];
        c.bg[i] = gbl_cgb_boot_colors[gbl_cgb_boot_combos[combo][2]][i];
    }
    return c;
}

static unsigned checked, wrong;

static void expect(unsigned sum, unsigned letter, unsigned licensee, uint8_t buttons) {
    Colours want = observe(sum, letter, licensee, buttons);
    uint8_t title[16] = {0};
    title[3] = (uint8_t)letter;
    title[0] = (uint8_t)(sum - letter);
    Colours got = table_colours(gbl_cgb_boot_combo(title, licensee != 0, buttons));
    checked++;
    if (memcmp(&want, &got, sizeof want) && wrong++ < 10)
        fprintf(stderr, "differs: sum %02x letter %02x licensee %u buttons %02x: BG %04x %04x %04x %04x, table %04x %04x %04x %04x\n",
                sum, letter, licensee, buttons, want.bg[0], want.bg[1], want.bg[2], want.bg[3],
                got.bg[0], got.bg[1], got.bg[2], got.bg[3]);
}

static int check(void) {
    for (unsigned sum = 0; sum < 256; sum++) expect(sum, 0, 1, 0);
    for (unsigned i = 0; i < GBL_CGB_BOOT_EXCEPTIONS; i++)
        expect(gbl_cgb_boot_exceptions[i][0], gbl_cgb_boot_exceptions[i][1], 2, 0);
    for (unsigned b = 0; b < 256; b++) expect(0x14, 0, 1, (uint8_t)b);
    expect(0x14, 0, 0, 0);
    printf("%u boots, %u differ from gbl_cgb_palettes.h\n", checked, wrong);
    return wrong != 0;
}

/* ---- the sweep ------------------------------------------------------------ */

static uint16_t colours[256][4];
static unsigned ncolours;
static uint8_t combos[256][3];
static unsigned ncombos;

static unsigned colour_index(const uint16_t c[4]) {
    for (unsigned i = 0; i < ncolours; i++)
        if (!memcmp(colours[i], c, sizeof colours[i])) return i;
    if (ncolours == 256) exit(1);
    memcpy(colours[ncolours], c, sizeof colours[0]);
    return ncolours++;
}

static unsigned combo_index(const Colours *c) {
    uint8_t t[3] = {(uint8_t)colour_index(c->obj0), (uint8_t)colour_index(c->obj1), (uint8_t)colour_index(c->bg)};
    for (unsigned i = 0; i < ncombos; i++)
        if (!memcmp(combos[i], t, 3)) return i;
    if (ncombos == 256) exit(1);
    memcpy(combos[ncombos], t, 3);
    return ncombos++;
}

/* The 65 536 (sum, 4th letter) boots, split over WORKERS processes (each has
 * its own machine: the runtime is one global one). */
static Colours *observe_titles(const char *cache) {
    const size_t bytes = 65536u * sizeof(Colours);
#ifdef _WIN32
    Colours *all = malloc(bytes);
    const unsigned workers = 1;
#else
    Colours *all = mmap(0, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    const unsigned workers = WORKERS;
    if (all == MAP_FAILED) return 0;
#endif
    if (!all) return 0;
    FILE *kept = cache ? fopen(cache, "rb") : 0;
    if (kept) { /* the observations of an earlier sweep with this boot ROM */
        const size_t got = fread(all, 1, bytes, kept);
        fclose(kept);
        if (got == bytes) return all;
    }
    for (unsigned w = 0; w < workers; w++) {
#ifndef _WIN32
        pid_t p = fork();
        if (p < 0) return 0;
        if (p) continue;
#endif
        for (unsigned n = w; n < 65536u; n += workers) {
            all[n] = observe(n >> 8, n & 255u, 1, 0);
            if (!w && n % (workers * 1024u) == 0) fprintf(stderr, "%u / 65536 titles\n", n);
        }
#ifndef _WIN32
        _exit(0);
#endif
    }
#ifndef _WIN32
    for (unsigned w = 0; w < workers; w++) {
        int status;
        if (wait(&status) < 0 || !WIFEXITED(status) || WEXITSTATUS(status)) return 0;
    }
#endif
    if (cache && (kept = fopen(cache, "wb"))) {
        fwrite(all, 1, bytes, kept);
        fclose(kept);
    }
    return all;
}

static int sweep(const char *path, const char *cache) {
    static uint8_t seen[256][256];
    uint8_t base[256], exc[1024][3];
    unsigned nexc = 0;
    /* combination 0: what a cartridge without a Nintendo licensee gets */
    Colours other = observe(0x14, 0, 0, 0);
    unsigned def = combo_index(&other);
    const Colours *all = observe_titles(cache);
    if (!all) return 1;
    for (unsigned sum = 0; sum < 256; sum++) {
        unsigned count[256] = {0}, best = 0;
        for (unsigned letter = 0; letter < 256; letter++) {
            const Colours c = all[sum * 256 + letter];
            seen[sum][letter] = (uint8_t)combo_index(&c);
            if (++count[seen[sum][letter]] > count[best]) best = seen[sum][letter];
        }
        base[sum] = (uint8_t)best;
        for (unsigned letter = 0; letter < 256; letter++)
            if (seen[sum][letter] != best) {
                if (nexc == 1024) return 1;
                exc[nexc][0] = (uint8_t)sum; exc[nexc][1] = (uint8_t)letter; exc[nexc][2] = seen[sum][letter];
                nexc++;
            }
    }
    /* the licensee codes: both Nintendo forms colour, any other does not */
    for (unsigned sum = 0; sum < 256; sum++) {
        Colours c = observe(sum, 0, 2, 0);
        if (combo_index(&c) != seen[sum][0]) { fprintf(stderr, "new licensee differs from old, sum %02x\n", sum); return 1; }
        c = observe(sum, 0, 0, 0);
        if (combo_index(&c) != def) { fprintf(stderr, "no licensee: title still matters, sum %02x\n", sum); return 1; }
    }
    /* the buttons: every held set, for a title, another and no licensee */
    int16_t keys[256];
    for (unsigned b = 0; b < 256; b++) {
        Colours c1 = observe(0x14, 0, 1, (uint8_t)b), c2 = observe(0x88, 0, 1, (uint8_t)b),
                c3 = observe(0x14, 0, 0, (uint8_t)b);
        unsigned i1 = combo_index(&c1), i2 = combo_index(&c2), i3 = combo_index(&c3);
        if (i1 == seen[0x14][0] && i2 == seen[0x88][0] && i3 == def) keys[b] = -1; /* no effect */
        else if (i1 == i2 && i1 == i3) keys[b] = (int16_t)i1;
        else { fprintf(stderr, "buttons %02x: title dependent (%u %u %u)\n", b, i1, i2, i3); return 1; }
    }
    /* the rule: exactly one direction, alone or with A or with B; anything
     * else held (A and B, two directions, Select, Start) does nothing.
     * Verified against the 256 sets. */
    int16_t rule[4][3];
    for (unsigned d = 0; d < 4; d++)
        for (unsigned m = 0; m < 3; m++) rule[d][m] = keys[(16u << d) | m];
    for (unsigned b = 0; b < 256; b++) {
        int16_t want = -1;
        for (unsigned d = 0; d < 4; d++)
            for (unsigned m = 0; m < 3; m++)
                if (b == ((16u << d) | m)) want = rule[d][m];
        if (keys[b] != want) { fprintf(stderr, "buttons %02x: %d, the rule says %d\n", b, keys[b], want); return 1; }
    }
    for (unsigned d = 0; d < 4; d++)
        for (unsigned m = 0; m < 3; m++)
            if (rule[d][m] < 0) { fprintf(stderr, "direction %u, %u: no effect on the titles tried\n", d, m); return 1; }

    FILE *f = fopen(path, "w");
    if (!f) return 1;
    fprintf(f,
            "/* The colours the Game Boy Color boot ROM gives a DMG cartridge, observed by\n"
            " * running it: generated by targets/meta/tools/cgb_boot_palettes.c (--sweep),\n"
            " * checked by the cgb_boot_palettes test.  Colours and the title / button\n"
            " * correspondence only; no byte of the boot ROM.  Do not edit. */\n"
            "#ifndef GBL_CGB_PALETTES_H\n#define GBL_CGB_PALETTES_H\n\n#include <stdint.h>\n\n"
            "#define GBL_CGB_BOOT_COLORS %u\n#define GBL_CGB_BOOT_COMBOS %u\n#define GBL_CGB_BOOT_EXCEPTIONS %u\n\n",
            ncolours, ncombos, nexc);
    fprintf(f, "/* BGR555, colour 0 first */\nstatic const uint16_t gbl_cgb_boot_colors[GBL_CGB_BOOT_COLORS][4] = {\n");
    for (unsigned i = 0; i < ncolours; i++)
        fprintf(f, "    {0x%04X, 0x%04X, 0x%04X, 0x%04X},\n", colours[i][0], colours[i][1], colours[i][2], colours[i][3]);
    fprintf(f, "};\n\n/* (OBJ0, OBJ1, BG) as indices of gbl_cgb_boot_colors; combination 0 is the one\n"
               " * of a cartridge without a Nintendo licensee code */\n"
               "static const uint8_t gbl_cgb_boot_combos[GBL_CGB_BOOT_COMBOS][3] = {\n");
    for (unsigned i = 0; i < ncombos; i++)
        fprintf(f, "    {%u, %u, %u},\n", combos[i][0], combos[i][1], combos[i][2]);
    fprintf(f, "};\n\n/* combination by the sum of the 16 title bytes ($0134-$0143) */\n"
               "static const uint8_t gbl_cgb_boot_title[256] = {\n");
    for (unsigned i = 0; i < 256; i++) fprintf(f, "%s%u,%s", i % 16 ? " " : "    ", base[i], i % 16 == 15 ? "\n" : "");
    fprintf(f, "};\n\n/* {sum, 4th title byte, combination}: titles the 4th letter tells apart */\n"
               "static const uint8_t gbl_cgb_boot_exceptions[GBL_CGB_BOOT_EXCEPTIONS][3] = {\n");
    for (unsigned i = 0; i < nexc; i++)
        fprintf(f, "    {0x%02X, 0x%02X, %u},\n", exc[i][0], exc[i][1], exc[i][2]);
    fprintf(f, "};\n\n/* held at power-on: [direction][none, A, B], directions Right, Left, Up, Down.\n"
               " * Only these twelve sets choose: A with B, two directions, Select or Start\n"
               " * leave the title's colours. */\n"
               "static const uint8_t gbl_cgb_boot_keys[4][3] = {\n");
    for (unsigned d = 0; d < 4; d++)
        fprintf(f, "    {%d, %d, %d},\n", rule[d][0], rule[d][1], rule[d][2]);
    fprintf(f,
            "};\n\n"
            "/* The combination of a DMG cartridge: its 16 title bytes, whether its licensee\n"
            " * code is Nintendo's ($014B == $01, or $33 with $0144-$0145 \"01\") and the\n"
            " * buttons held (gbl_set_buttons bits). */\n"
            "static inline unsigned gbl_cgb_boot_combo(const uint8_t title[16], int nintendo, uint8_t buttons) {\n"
            "    for (unsigned d = 0; d < 4; d++)\n"
            "        for (unsigned m = 0; m < 3; m++)\n"
            "            if (buttons == ((16u << d) | m)) return gbl_cgb_boot_keys[d][m];\n"
            "    if (!nintendo) return 0;\n"
            "    uint8_t sum = 0;\n"
            "    for (unsigned i = 0; i < 16; i++) sum = (uint8_t)(sum + title[i]);\n"
            "    for (unsigned i = 0; i < GBL_CGB_BOOT_EXCEPTIONS; i++)\n"
            "        if (gbl_cgb_boot_exceptions[i][0] == sum && gbl_cgb_boot_exceptions[i][1] == title[3])\n"
            "            return gbl_cgb_boot_exceptions[i][2];\n"
            "    return gbl_cgb_boot_title[sum];\n"
            "}\n\n#endif\n");
    fclose(f);
    printf("%u palettes, %u combinations, %u exceptions\n", ncolours, ncombos, nexc);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: cgb_boot_palettes BOOT.gbc --sweep OUT.h | --check | --show SUM LETTER BUTTONS [LICENSEE]\n");
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { fprintf(stderr, "skip: no CGB boot ROM at %s\n", argv[1]); return 77; }
    size_t n = fread(boot, 1, sizeof boot, f);
    fclose(f);
    if (n != sizeof boot) { fprintf(stderr, "%s: not a %u-byte boot ROM\n", argv[1], (unsigned)sizeof boot); return 1; }
    if (!strcmp(argv[2], "--check")) return check();
    if (!strcmp(argv[2], "--sweep") && (argc == 4 || argc == 5)) return sweep(argv[3], argc == 5 ? argv[4] : 0);
    if (!strcmp(argv[2], "--show") && argc >= 6) {
        Colours c = observe((unsigned)strtoul(argv[3], 0, 16), (unsigned)strtoul(argv[4], 0, 16),
                            argc > 6 ? (unsigned)atoi(argv[6]) : 1, (uint8_t)strtoul(argv[5], 0, 16));
        printf("BG %04x %04x %04x %04x\nOBJ0 %04x %04x %04x %04x\nOBJ1 %04x %04x %04x %04x\n",
               c.bg[0], c.bg[1], c.bg[2], c.bg[3], c.obj0[0], c.obj0[1], c.obj0[2], c.obj0[3],
               c.obj1[0], c.obj1[1], c.obj1[2], c.obj1[3]);
        printf("frames %u cycles %u\n", gbl_frame, gbr.cyc);
        return 0;
    }
    return 2;
}
