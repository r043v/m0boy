/* Game Boy and Game Boy Color.  Compiled once per cartridge shape (see
 * player/CMakeLists.txt): M0_GB_NAME names this build's descriptor. */
#include "m0boy/machine.h"
#include "gbl.h"
#include "gbl_config.h"
#include "gbl_cart.h"
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

/* no recompiled code: the interpreter runs the whole cartridge */
const uint8_t *gbl_rom;
const gbl_bank_table gbl_tables[2];
const uint16_t gbl_table_count = 2;
extern uint32_t gbl_rom_banks; /* GBL_ROM_BANKS_VAR */
extern uint8_t gbl_mbc1m;

enum { W = 160, H = 144, RATE = 44100 };
static uint8_t *image;
static uint16_t screen[H][W], line[W + 16];
static uint32_t pixels[W * H];
static jmp_buf frame_done;

uint16_t *gbl_platform_line_begin(uint8_t ly) { return ly < H ? line : NULL; }
void gbl_platform_line_end(uint8_t ly) {
    if (ly < H) memcpy(screen[ly], line, sizeof screen[ly]);
}
int gbl_platform_line_check(uint8_t ly, uint32_t sig) { (void)ly; (void)sig; return 1; }
/* gbl_run never returns: at VBlank ask for the next instruction boundary, and
 * leave from there; the next frame calls gbl_run again from gbr.pc */
void gbl_platform_vblank(void) { gbl_safe_request = 1; }
void gbl_platform_safe_point(void) { longjmp(frame_done, 1); }
int gbl_platform_save_read(uint32_t sector, uint8_t *dst) { (void)sector; (void)dst; return 0; }
int gbl_platform_save_write(uint32_t sector, const uint8_t *src) { (void)sector; (void)src; return 0; }

static int load(const uint8_t *rom, size_t size, const char **why) {
    free(image);
    image = NULL;
    if (size < 0x150 || size > 0x800000) { *why = "not a Game Boy cartridge"; return 0; }
    const uint32_t banks = gbl_cart_banks((uint32_t)size);
    if (!(image = malloc((size_t)banks * 0x4000))) { *why = "out of memory"; return 0; }
    memset(image, 0xFF, (size_t)banks * 0x4000);
    memcpy(image, rom, size);
    gbl_rom = image;
    gbl_rom_banks = banks;
    gbl_mbc1m = (uint8_t)gbl_cart_is_mbc1m(image, (uint32_t)size);
    gbl_interp_only = 1;
    static const uint16_t shades[4] = {0xE7DA, 0x8E0E, 0x334A, 0x08C4};
    memcpy(gbl_lcd_palette, shades, sizeof shades);
    gbl_ppu_palette_changed();
    gbl_reset();
    gbl_apu_set_rate(RATE);
    return 1;
}

static uint32_t map_pad(unsigned p) {
    return m0_map(p, M0_B, 1) | m0_map(p, M0_A, 2) | m0_map(p, M0_SELECT, 4) | m0_map(p, M0_START, 8) |
           m0_map(p, M0_RIGHT, 16) | m0_map(p, M0_LEFT, 32) | m0_map(p, M0_UP, 64) | m0_map(p, M0_DOWN, 128);
}

static void run_frame(uint32_t buttons) {
    gbl_set_buttons((uint8_t)buttons);
    if (!setjmp(frame_done)) gbl_run();
}

static M0Picture picture(void) {
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++) pixels[y * W + x] = m0_rgb565(screen[y][x]);
    return (M0Picture){pixels, W, H, W};
}

static void audio(int16_t *out, unsigned frames) {
    static uint8_t mono[4096];
    if (frames > sizeof mono) frames = sizeof mono;
    gbl_apu_render(mono, frames);
    m0_widen_u8(out, mono, frames, 1);
}

static const char *const buttons[] = {"a", "b", "select", "start", "right", "left", "up", "down"};
const M0Machine M0_GB_NAME = {"gb", "Game Boy", buttons, 8, RATE, 16742706,
                              load, map_pad, run_frame, picture, audio, NULL, gbl_state_io};
