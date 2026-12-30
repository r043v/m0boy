/* The SGB reception behind P1 on the core: MLT_REQ to two pads, the pad
 * number with both lines high, the buttons on pad 1 only. */
#include "gbl.h"
#include "gbl_cart.h"
#include "gbl_internal.h"

#include <stdio.h>

/* An SGB cartridge the boot program accepts */
const uint8_t gbl_rom[0x8000] = {[0x104] =
    0xCE, 0xED, 0x66, 0x66, 0xCC, 0x0D, 0x00, 0x0B, 0x03, 0x73, 0x00, 0x83,
    0x00, 0x0C, 0x00, 0x0D, 0x00, 0x08, 0x11, 0x1F, 0x88, 0x89, 0x00, 0x0E,
    0xDC, 0xCC, 0x6E, 0xE6, 0xDD, 0xDD, 0xD9, 0x99, 0xBB, 0xBB, 0x67, 0x63,
    0x6E, 0x0E, 0xEC, 0xCC, 0xDD, 0xDC, 0x99, 0x9F, 0xBB, 0xB9, 0x33, 0x3E,
    [0x146] = 0x03, [0x147] = 0x10, [0x14B] = 0x33, [0x14D] = 0xA1};
const uint32_t gbl_rom_size = sizeof(gbl_rom);
const gbl_bank_table gbl_tables[2] = {{0, 0, 0, 0}, {0, 0, 0, 0}};
const uint16_t gbl_table_count = 2;

static uint16_t line[160] __attribute__((aligned(4)));
uint16_t *gbl_platform_line_begin(uint8_t ly) { (void)ly; return line; }
void gbl_platform_line_end(uint8_t ly) { (void)ly; }
void gbl_platform_vblank(void) {}
int gbl_platform_line_check(uint8_t ly, uint32_t sig) { (void)ly; (void)sig; return 1; }
int gbl_platform_save_read(uint32_t sector, uint8_t *dst) { (void)sector; (void)dst; return 0; }
int gbl_platform_save_write(uint32_t sector, const uint8_t *src) { (void)sector; (void)src; return 1; }

static int failures;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); failures++; } } while (0)

static void p1(uint8_t v) { gbl_wr(0xFF00, v); }

static void send(const uint8_t p[16]) {
    p1(0x00);
    p1(0x30);
    for (int i = 0; i <= 128; i++) {
        p1(i < 128 && (p[i / 8] >> (i & 7) & 1) ? 0x10 : 0x20);
        p1(0x30);
    }
}

/* the low nibble with `select` on P1 */
static unsigned pad(uint8_t select) {
    p1(select);
    return gbl_rd(0xFF00) & 0x0Fu;
}

int main(void) {
    gbl_reset();
    CHECK(gbr.a == 0x01 && gbr.bc == 0x0014 && gbr.de == 0 && gbr.hl == 0xC060);
    CHECK(pad(0x30) == 0x0F);
    const uint8_t mlt_req[16] = {0x11 << 3 | 1, 1};
    send(mlt_req);
    gbl_set_buttons(0x01);
    unsigned seen = 0;
    for (int i = 0; i < 4; i++) {
        const unsigned id = pad(0x30);
        CHECK(id == 0x0F || id == 0x0E);
        seen |= 1u << (id & 1);
        CHECK(pad(0x10) == (id == 0x0F ? 0x0E : 0x0F));    /* A held: pad 1 only */
        p1(0x30);                                         /* P15 rose: next pad */
        CHECK(pad(0x30) != id);
    }
    CHECK(seen == 3);
    gbl_set_player_buttons(1, 0x02);                      /* B on pad 2 */
    for (int i = 0; i < 2; i++) {
        const unsigned id = pad(0x30);
        CHECK(pad(0x10) == (id == 0x0F ? 0x0E : 0x0D));
        p1(0x30);
    }

    /* ATTR_TRN reads the tiles on screen, ATTR_SET applies what was read:
     * the first tile is file 0's first bytes */
    gbl_wr(0xFF40, 0x11);                 /* LCD off, tiles at $8000 */
    for (int i = 0; i < 16; i++) gbl_wr((uint16_t)(0x8010 + i), 0x55);
    gbl_wr(0x9800, 1);
    const uint8_t attr_trn[16] = {0x15 << 3 | 1};
    const uint8_t attr_set[16] = {0x16 << 3 | 1};
    send(attr_trn);
    send(attr_set);
    return failures != 0;
}
