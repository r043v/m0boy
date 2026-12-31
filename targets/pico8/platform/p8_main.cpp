/* PICO-8 frontend for the Gamebuino META, the Pokitto and the ESP32 family
 * (ODROID-GO, Gamebuino AKA): the recompiled cartridge on the runtime in
 * ../runtime, the console's LCD, audio, clock and button drivers.
 *
 * The 128x128 picture is drawn 1:1 in the middle of the screen (the META's
 * 160x128, the Pokitto's 220x176); the ESP32's panel takes 160-wide rows and
 * resamples them onto its glass.  Buttons: the d-pad, A = O, B = X; MENU
 * (Pokitto: a tap on C) restarts the cartridge, HOME (Pokitto: C held) opens
 * the option menu. */
#include "p8main.h"
#include "p8_audio.h"
#include "p8_config.h"
#include "m0_target.h"
#include "m0_clock.h"
#include "m0_audio.h"
#include "m0_lcd.h"
#if M0_TARGET_ESPBOY
#include "espboy_hw.h"
#elif M0_TARGET_ESP32
#include "aka_hw.h"
#elif M0_TARGET_POKITTO
#include "pokitto_hw.h"
#elif M0_TARGET_PC
#include "pc_hw.h"
#include "pc_input.h"
#include <stdio.h>
#include <stdlib.h>
#else
#include "meta_hw.h"
#endif
#include "sg_frontend.h"
#include "m0_rows.h"
#if defined(P8_STATE_NAME83)
#include "m0_sd.h" /* the card's state file (the META reads it in the game's folder: meta_card.h) */
#if !M0_TARGET_POKITTO
#include "m0_card.h"
#endif
#endif
#include <string.h>

#if M0_TARGET_PC
/* The session the way the harness replays it: M0_INPUT plays a script (the
 * "at:mask:len" segments of --input / --input-file), M0_RECORD_INPUT writes
 * one — a segment closes at every button change.  A restart or a save-state
 * load ends the file there: the harness replays from power-on, what follows
 * could not replay. */
static char *p8_script;
static pc_segments_t p8_record;
static void p8_record_stop(const char *why) {
    if (!p8_record.file) return;
    fprintf(stderr, "recording ends at frame %u (%s)\n", (unsigned)p8_frames, why);
    pc_segments_finish(&p8_record, (unsigned)p8_frames);
}
static void p8_record_at_exit(void) { p8_record_stop("exit"); }

/* cartdata: one file per name, "NAME.p8d", next to the save states (the
 * consoles keep it in RAM); written only when a value changes. */
static uint8_t cartdata_written[P8_CARTDATA_BYTES];
static FILE *cartdata_file(const char *id, const char *mode) {
    char path[80];
    snprintf(path, sizeof path, "%s.p8d", id); /* the name is letters, digits and _ */
    return fopen(path, mode);
}
extern "C" int p8_cartdata_load(const char *id, uint8_t *bytes) {
    FILE *f = cartdata_file(id, "rb");
    if (!f) return 0;
    const int ok = fread(bytes, 1, P8_CARTDATA_BYTES, f) == P8_CARTDATA_BYTES;
    fclose(f);
    if (ok) memcpy(cartdata_written, bytes, P8_CARTDATA_BYTES);
    return ok;
}
extern "C" void p8_cartdata_save(const char *id, const uint8_t *bytes) {
    if (!memcmp(cartdata_written, bytes, P8_CARTDATA_BYTES)) return;
    FILE *f = cartdata_file(id, "wb");
    if (!f) return;
    if (fwrite(bytes, 1, P8_CARTDATA_BYTES, f) == P8_CARTDATA_BYTES) memcpy(cartdata_written, bytes, P8_CARTDATA_BYTES);
    fclose(f);
}
#define P8_RECORD_INTERRUPT(why) p8_record_stop(why)
#else
#define P8_RECORD_INTERRUPT(why) do { } while (0)
#endif

/* The META sends rows of the picture's 128 columns (narrowed window); the ESPboy's and the ESP32 panels' adapters take 160-wide rows and the picture is at column 16; the Pokitto's row writer takes the picture's 128 columns. */
#if M0_TARGET_ESPBOY || M0_TARGET_PC || M0_TARGET_ESP32
#define P8_OUT_WIDTH 160
#else
#define P8_OUT_WIDTH 128
#endif
#define P8_PIXELS 128
#define P8_MARGIN 16 /* columns left of the picture (META) */
#if M0_TARGET_META
extern "C" void m0_lcd_set_columns(uint8_t x0, uint8_t x1);
#endif
#define P8_BATCH 1

#if M0_TARGET_POKITTO
/* one row: the Pokitto's bus is synchronous, each row is pushed as it is
 * filled; 256 entries span the menu's 160-pixel rows and the states' 512
 * bytes of sector scratch */
static uint16_t line_buffer[256] __attribute__((aligned(4)));
#else
static uint16_t line_buffers[2][P8_BATCH][P8_OUT_WIDTH] __attribute__((aligned(4)));
static m0_rows rows;
#endif
static uint32_t deadline;
#if !M0_TARGET_POKITTO
static unsigned menu_was_down;
#endif
static const char version[] __attribute__((used)) = "m0boy-pico8-" M0_TARGET_NAME " " GBL_GEN_VERSION;

#if defined(P8_STATE_SLOTS)
/* Save states hold the heap's absolute pointers: they load only into this
 * very firmware, known by a hash of its code (computed once, then kept).
 * The PC and the ESP32 consoles take the identity the generator computed
 * from the generated code (P8_STATE_ID): their heap layout follows the
 * generated code, not the firmware's build. */
#if M0_TARGET_PC || M0_TARGET_ESP32
extern "C" uint32_t p8_state_identity(void) { return P8_STATE_ID; }
#elif M0_TARGET_ESPBOY
extern "C" const uint32_t _irom0_text_start[], _irom0_text_end[];
extern "C" uint32_t p8_state_identity(void) {
    static uint32_t id;
    if (id) return id;
    const uint32_t *p = _irom0_text_start, *e = _irom0_text_end; /* word loads: the mapped flash takes no other */
    uint32_t h = 2166136261u;
    for (; p < e; p++) h = (h ^ *p) * 16777619u;
    return id = h | 1u;
}
#elif M0_TARGET_POKITTO
extern "C" const uint32_t _sidata[]; /* the .data load image: the flash before it is this firmware's code */
extern "C" uint32_t p8_state_identity(void) {
    static uint32_t id;
    if (id) return id;
    const uint32_t *p = (const uint32_t *)0, *e = _sidata; /* the app runs from 0 */
    uint32_t h = 2166136261u;
    for (; p < e; p++) h = (h ^ *p) * 16777619u;
    return id = h | 1u;
}
#else
extern "C" const uint32_t __etext[];
extern "C" uint32_t p8_state_identity(void) {
    static uint32_t id;
    if (id) return id;
    const uint32_t *p = (const uint32_t *)META_APP_START, *e = __etext;
    uint32_t h = 2166136261u;
    for (; p < e; p++) h = (h ^ *p) * 16777619u;
    return id = h | 1u;
}
#endif
#endif

/* ---- option menu (sg_menu.h): HOME (Pokitto: C) held half a second, MENU (a tap on C) restarts ----- */
extern "C" uint16_t *m0_menu_scratch(unsigned *rows) {
#if M0_TARGET_POKITTO
    *rows = 1; /* the single line buffer: bands sliced to one row */
    return line_buffer;
#elif M0_TARGET_ESPBOY || M0_TARGET_ESP32
    *rows = 2u * P8_BATCH; /* the ESPboy's and ESP32 panels' rows take the whole 160 columns */
    return line_buffers[0][0];
#else
    *rows = 1; /* the picture's two 128-pixel buffers hold one 160-pixel row (RAM is short) */
    return line_buffers[0][0];
#endif
}
#if M0_TARGET_POKITTO
/* a tap on C, the menu's HOME: the cartridge again (the META's MENU tap) */
#define SG_MENU_TAP() do { \
        p8_start(); \
        deadline = m0_micros(); \
    } while (0)
#else
#define SG_MENU_TAP() do { } while (0)
#endif
#define SG_MENU_RESTART() do { \
        P8_RECORD_INTERRUPT("restart"); \
        p8_start(); /* the cartridge again */ \
        deadline = m0_micros(); \
    } while (0)
#if defined(P8_STATE_NAME83)
#define P8_MENU_SD_DESELECT() m0_sd_deselect()
#else
#define P8_MENU_SD_DESELECT() do { } while (0)
#endif
#if M0_TARGET_ESPBOY
#define SG_MENU_QUIT() do { espboy_restart(); } while (0)
#elif M0_TARGET_ESP32
#define SG_MENU_QUIT() do { esp32_restart(); } while (0)
#elif M0_TARGET_PC
#define SG_MENU_QUIT() do { exit(0); } while (0)
#elif M0_TARGET_POKITTO
#define SG_MENU_QUIT() do { \
        m0_audio_stop(); \
        P8_MENU_SD_DESELECT(); \
        pokitto_enter_loader(); \
        m0_audio_init(); /* the loader may be absent: the cartridge again */ \
    } while (0)
#else
#if META_USB_SERIAL
#define SG_MENU_USB_STOP() meta_usb_stop()
#else
#define SG_MENU_USB_STOP() do { } while (0)
#endif
/* The USB bootloader (sam-ba) directly, as the Game Gear frontend does. */
#define SG_MENU_BOOTLOADER() do { \
        m0_audio_stop(); \
        NVIC_DisableIRQ(DMAC_IRQn); \
        m0_watchdog_stop(); \
        SG_MENU_USB_STOP(); \
        P8_MENU_SD_DESELECT(); \
        *(volatile uint32_t *)0x20007FFC = 0x3aecfd88u; \
        NVIC_SystemReset(); \
    } while (0)
#if META_USB_SD
#include "meta_usb_msc.h"
#define SG_MENU_USB_SD() do { \
        m0_lcd_end_frame(); \
        m0_audio_stop(); \
        NVIC_DisableIRQ(DMAC_IRQn); \
        m0_watchdog_stop(); \
        unsigned rows; \
        uint8_t *sector = (uint8_t *)m0_menu_scratch(&rows); \
        meta_usb_msc_enter(sector); \
    } while (0)
#endif
/* Hand the console back to the Gamebuino loader (the Game Boy frontend's
 * enter_loader). */
#define SG_MENU_QUIT() do { \
        m0_lcd_end_frame(); \
        m0_clock_set_lcd_spi(24); /* the loader expects the core's clocks */ \
        m0_clock_set(48); \
        m0_audio_stop(); \
        NVIC_DisableIRQ(DMAC_IRQn); \
        m0_watchdog_stop(); \
        SG_MENU_USB_STOP(); \
        P8_MENU_SD_DESELECT(); \
        ((void (*)(void))(*((uint32_t *)0x3FF4)))(); \
    } while (0)
#endif
#if M0_TARGET_POKITTO
#define SG_MENU_RESUME() do { \
        m0_lcd_fill(0); /* the menu's rows outside the picture */ \
        deadline = m0_micros(); \
    } while (0)
/* the menu's 160-pixel rows go out as they are: no column window here */
#else
/* a state transfer borrows the line buffers, which also hold the margins beside
 * the picture: black again */
#define SG_MENU_RESUME() do { \
        memset(line_buffers, 0, sizeof line_buffers); \
        deadline = m0_micros(); \
    } while (0)
#if M0_TARGET_PC
#define SG_MENU_SCREEN_ENTER() do { } while (0)
#define SG_MENU_SCREEN_LEAVE() do { } while (0)
#elif M0_TARGET_ESPBOY || M0_TARGET_ESP32
/* the adapter takes the picture's 128 columns at 16 of each row, and the
 * menu's 160 narrowed while it is open (p8_main.cpp; the generator's patch
 * of the console's row writer reads p8_menu_wide) */
extern "C" { unsigned char p8_menu_wide; }
#define SG_MENU_SCREEN_ENTER() do { p8_menu_wide = 1; } while (0)
#define SG_MENU_SCREEN_LEAVE() do { p8_menu_wide = 0; } while (0)
#else
/* the menu is 160 columns wide: the whole panel while it is open, then
 * the margins cleared and the picture's columns again */
#define SG_MENU_SCREEN_ENTER() do { \
        m0_lcd_end_frame(); \
        m0_lcd_set_columns(0, 159); \
    } while (0)
#define SG_MENU_SCREEN_LEAVE() do { \
        m0_lcd_end_frame(); \
        m0_lcd_fill(0); \
        m0_lcd_set_columns(P8_MARGIN, P8_MARGIN + P8_PIXELS - 1); \
    } while (0)
#endif
#endif /* the column window (ESPboy, META) */
#if defined(P8_STATE_SLOTS)
/* Save states (sg_menu.h's Etat lines), between two frames: the card's
 * state file in the game's folder (the Pokitto looks it up in the root and
 * the first-level folders; ESPboy: the flash, espboy_flash.cpp), the menu's
 * rows as the sector scratch. */
#if M0_TARGET_POKITTO
#define SG_MENU_STATE_BUF() ((uint8_t *)line_buffer)
#else
#define SG_MENU_STATE_BUF() ((uint8_t *)line_buffers) /* 512 bytes and more */
#endif
#define SG_MENU_STATE_SLOTS P8_STATE_SLOTS
#define SG_MENU_STATE_LOADED() do { \
        P8_RECORD_INTERRUPT("state load"); \
        deadline = m0_micros(); \
    } while (0)
#endif
#if defined(P8_STATE_NAME83)
static int p8_card_open(void) {
    if (!m0_sd_init()) return 0;
#if M0_TARGET_META /* the META loader's app start identifies the game's folder */
    m0_fat_dir = m0_fat_game_dir(m0_card_sector, SG_MENU_STATE_BUF(), P8_BIN_NAME83, META_APP_START);
#endif
    return 1;
}
#endif
#include "sg_menu.h"

/* the 16 base colours through the screen palette, as the panel takes them */
static void colour_table(uint16_t *tab) {
    for (unsigned i = 0; i < 16; i++) tab[i] = M0_COLOR(p8_palette_rgb[p8g.pal_screen[i] & 15]);
}

/* The panel takes the screen bytes as they are: both pixels of a byte come from
 * one table in ROM, for the screen palette games almost always leave alone. */
#if M0_TARGET_META
/* the left pixel is the byte's low nibble; one row per right colour */
#define PAIR(l, r) ((uint32_t)M0_COLOR(l) | (uint32_t)M0_COLOR(r) << 16)
#define PAIR_ROW(r)                                                                                     \
    PAIR(0x000000, r), PAIR(0x1d2b53, r), PAIR(0x7e2553, r), PAIR(0x008751, r), PAIR(0xab5236, r),      \
    PAIR(0x5f574f, r), PAIR(0xc2c3c7, r), PAIR(0xfff1e8, r), PAIR(0xff004d, r), PAIR(0xffa300, r),      \
    PAIR(0xffec27, r), PAIR(0x00e436, r), PAIR(0x29adff, r), PAIR(0x83769c, r), PAIR(0xff77a8, r),      \
    PAIR(0xffccaa, r)
static const uint32_t default_pairs[256] = {
    PAIR_ROW(0x000000),
    PAIR_ROW(0x1d2b53),
    PAIR_ROW(0x7e2553),
    PAIR_ROW(0x008751),
    PAIR_ROW(0xab5236),
    PAIR_ROW(0x5f574f),
    PAIR_ROW(0xc2c3c7),
    PAIR_ROW(0xfff1e8),
    PAIR_ROW(0xff004d),
    PAIR_ROW(0xffa300),
    PAIR_ROW(0xffec27),
    PAIR_ROW(0x00e436),
    PAIR_ROW(0x29adff),
    PAIR_ROW(0x83769c),
    PAIR_ROW(0xff77a8),
    PAIR_ROW(0xffccaa),
};
#undef PAIR_ROW
#undef PAIR
#endif

#define P8_ASYNC_LCD (M0_TARGET_META && META_LCD_DMA)

#if M0_TARGET_META
static void screen_row(uint32_t *out, unsigned y) {
    const uint8_t *in = &p8_screen[y * 64];
    for (uint32_t *const end = out + 64; out != end; out += 4, in += 4) {
        out[0] = default_pairs[in[0]];
        out[1] = default_pairs[in[1]];
        out[2] = default_pairs[in[2]];
        out[3] = default_pairs[in[3]];
    }
}
#endif

#if P8_ASYNC_LCD
/* The picture goes out while the next frame runs: the DMA interrupt converts
 * a row once the row before it has left, one buffer being enough. */
static volatile uint8_t feed_row = P8_H;

static void feed(void) {
    const unsigned y = feed_row;
    screen_row(reinterpret_cast<uint32_t *>(&line_buffers[0][0][0]), y);
    feed_row = (uint8_t)(y + 1);
    if (y == P8_H - 1) p8_screen_busy = 0; /* the panel has its copy of every row */
    m0_lcd_send_rows(line_buffers[0][0], (uint8_t)y, 1);
}

extern "C" void p8_lcd_refill(void) {
    if (feed_row < P8_H) feed();
}
#endif

static void draw_screen(void) {
#if M0_TARGET_META
    unsigned same = 0;
    while (same < 16 && p8g.pal_screen[same] == same) same++;
    if (same == 16) {
#if P8_ASYNC_LCD
        m0_lcd_wait();
        p8_screen_busy = 1;
        feed_row = 0;
        feed();
#else
        for (unsigned y = 0; y < P8_H; y++) {
            uint16_t (*lines)[P8_OUT_WIDTH] = line_buffers[rows.slot];
            screen_row(reinterpret_cast<uint32_t *>(&lines[0][0]), y);
            m0_rows_send(&rows, lines, y, 1);
        }
#endif
        return;
    }
    m0_lcd_wait(); /* the rows of the frame before have left the buffers */
#endif
    uint16_t tab[16];
    colour_table(tab);
#if M0_TARGET_POKITTO
    for (unsigned y = 0; y < P8_H; y++) {
        const uint8_t *in = &p8_screen[y * 64];
        uint16_t *out = line_buffer;
        for (unsigned x = 0; x < 64; x++) {
            const unsigned b = in[x];
            *out++ = tab[b & 15];
            *out++ = tab[b >> 4];
        }
        pokitto_lcd_row128(y, line_buffer);
    }
#else
    for (unsigned y = 0; y < P8_H; y += P8_BATCH) {
        uint16_t (*lines)[P8_OUT_WIDTH] = line_buffers[rows.slot];
        for (unsigned r = 0; r < P8_BATCH; r++) {
            uint16_t *out = lines[r];
#if M0_TARGET_ESPBOY || M0_TARGET_PC || M0_TARGET_ESP32
            out += P8_MARGIN;
#endif
            const uint8_t *in = &p8_screen[(y + r) * 64];
            for (unsigned x = 0; x < 64; x++) {
                const unsigned b = in[x];
                *out++ = tab[b & 15];
                *out++ = tab[b >> 4];
            }
        }
        m0_rows_send(&rows, lines, y, P8_BATCH);
    }
#endif
}

/* A runtime error stops the cartridge: the message stays on the screen. */
extern "C" void p8_error(const char *msg, const char *what) {
    char text[96];
    unsigned n = 0;
    for (const char *s = "error: "; *s && n < sizeof text - 1; s++) text[n++] = *s;
    for (const char *s = msg; *s && n < sizeof text - 1; s++) text[n++] = *s;
    if (*what) text[n++] = ' ';
    for (const char *s = what; *s && n < sizeof text - 1; s++) text[n++] = *s;
    /* wrapped at 30 characters */
    int x, y = 2;
    p8_gfx_cls(0);
    p8g.cam_x = p8g.cam_y = 0;
    for (unsigned i = 0; i < n; i += 30) p8_gfx_print(text + i, n - i > 30 ? 30 : n - i, 2, y += 7, 7, 2, &x, &y);
    /* where it happened */
    char info[40];
    unsigned m = 0;
    for (const char *t = "frame "; *t; t++) info[m++] = *t;
    for (unsigned v = p8_frames, d = 100000; d; d /= 10) if (v / d || m > 6) info[m++] = (char)('0' + v / d % 10);
    info[m++] = ' ';
    for (const char *t = "free "; *t; t++) info[m++] = *t;
    for (size_t v = p8_heap_free_bytes(), d = 100000; d; d /= 10) if (v / d || m > 13) info[m++] = (char)('0' + v / d % 10);
    p8_gfx_print(info, m, 2, y + 7, 6, 2, &x, &y);
#ifdef P8_ERROR_STATS
    {
        extern void p8_heap_stats(size_t out[8][2]);
        size_t st[8][2];
        p8_heap_stats(st);
        const char *names = ".STCUVNc";
        unsigned line = 0;
        const int y0 = 30;
        for (unsigned k = 1; k < 8; k++) {
            char row[40];
            unsigned q = 0;
            row[q++] = names[k];
            row[q++] = ' ';
            for (size_t v = st[k][0], d = 1000; d; d /= 10) if (v / d || q > 2) row[q++] = (char)('0' + v / d % 10);
            row[q++] = ' ';
            for (size_t v = st[k][1], d = 100000; d; d /= 10) if (v / d || q > 8) row[q++] = (char)('0' + v / d % 10);
            int ry; p8_gfx_print(row, q, 2, y0 + 7 * (int)line++, 7, 2, &x, &ry);
        }
    }
#endif
    draw_screen();
    m0_lcd_end_frame();
    for (;;) {
#if !M0_TARGET_POKITTO /* no watchdog on the Pokitto: the message just stays */
        m0_watchdog_feed();
#endif
    }
}

/* the p8 pad from the console's buttons (meta_pad.h): 1 left, 2 right,
 * 4 up, 8 down, 16 O, 32 X */
static uint16_t game_buttons(uint8_t mb) {
    return (uint16_t)(((mb & M0_MB_LEFT) ? 1u : 0u) | ((mb & M0_MB_RIGHT) ? 2u : 0u) |
                      ((mb & M0_MB_UP) ? 4u : 0u) | ((mb & M0_MB_DOWN) ? 8u : 0u) |
                      ((mb & M0_MB_A) ? 16u : 0u) | ((mb & M0_MB_B) ? 32u : 0u));
}

#ifdef P8_STACK_CHECK /* debug: the deepest the C stack went, drawn in a corner of the picture */
static void stack_check(void) {
    uint32_t *p = (uint32_t *)(((uintptr_t)&end + 3u) & ~(uintptr_t)3u);
    while (p < (uint32_t *)&__StackTop && *p == SG_STACK_PAINT_WORD) p++;
    const unsigned used = (unsigned)((uintptr_t)&__StackTop - (uintptr_t)p);
    /* a bar on the top row: 128 pixels = 4096 bytes (a red pixel per 32 bytes) */
    for (unsigned x = 0; x < used / 32 && x < 128; x++) p8_screen[x >> 1] = (uint8_t)((x & 1) ? (p8_screen[x >> 1] & 0x0f) | 0x80 : (p8_screen[x >> 1] & 0xf0) | 0x08);
}
#endif

#if M0_TARGET_ESPBOY
int espboy_main() {
#elif M0_TARGET_ESP32
extern "C" int m0boy_console_main(void); /* the console file's setup() */
int m0boy_console_main() {
#else
int main() {
#endif
#ifdef P8_STACK_CHECK
    SG_STACK_PAINT();
#endif
    SG_PLATFORM_INIT();
    m0_lcd_fill(0); /* the margins, once */
#if M0_TARGET_META
    m0_lcd_set_columns(P8_MARGIN, P8_MARGIN + P8_PIXELS - 1);
#endif
#if defined(P8_STATE_NAME83)
    m0_state_init(p8_card_open(), SG_MENU_STATE_BUF());
#elif defined(P8_STATE_SLOTS)
    m0_state_init(1, SG_MENU_STATE_BUF());
#endif
    p8_start();
    m0_audio_init();
#if M0_TARGET_PC
    if (const char *path = getenv("M0_INPUT")) {
        p8_script = pc_script_file(path);
        if (!p8_script) return 1;
    }
    if (const char *path = getenv("M0_RECORD_INPUT")) {
        if (!pc_segments_open(&p8_record, path)) return 1;
        atexit(p8_record_at_exit);
    }
#endif
    deadline = m0_micros();
    __asm__ volatile("" : : "r"(version));
    uint8_t mb = M0_PAD(SG_PAD_RAW());
    for (;;) {
#if !P8_ASYNC_LCD
        mb = M0_PAD(SG_PAD_RAW());
#endif
        SG_PAD_WDT();
        uint16_t buttons = game_buttons(mb);
#if M0_TARGET_PC
        buttons |= (uint16_t)pc_scripted(p8_script, (unsigned)p8_frames);
        pc_segments_note(&p8_record, (unsigned)p8_frames, buttons);
#endif
        p8_frame(buttons);
#ifdef P8_STACK_CHECK
        stack_check();
#endif
#if P8_ASYNC_LCD
        /* The pad shares the panel's bus: read it before the picture leaves,
         * so that the next frame runs while it does. */
        m0_lcd_end_frame();
        mb = M0_PAD(SG_PAD_RAW());
#endif
        draw_screen();
        /* a driver call makes the samples of one 1/60 s frame (59.7 Hz) */
        m0_audio_frame();
        if (p8_fps == 30) m0_audio_frame();
#if !P8_ASYNC_LCD
        m0_lcd_end_frame();
#endif
#ifdef P8_STOP_AFTER_US /* debug: stop at a time and show the frame count (gm0 profiling) */
        if (m0_micros() > P8_STOP_AFTER_US) p8_error("stopped", "");
#endif
        sg_menu_frame();
        sg_menu_poll(mb);
        if (sg_menu_request) m0_lcd_end_frame(); /* the menu draws */
        sg_menu_tick();
#if M0_TARGET_POKITTO
        /* MENU's role is SG_MENU_TAP's: a tap on C, already handled */
#else
        if ((mb & M0_MB_MENU) && !menu_was_down) {
            P8_RECORD_INTERRUPT("restart");
            p8_start();
        }
        menu_was_down = mb & M0_MB_MENU;
#endif
        if (!sg_menu_fast) {
            deadline += p8_fps == 60 ? 16667u : 33333u;
            while ((int32_t)(m0_micros() - deadline) < 0) m0_audio_idle();
            if ((int32_t)(m0_micros() - deadline) > 100000) deadline = m0_micros();
        } else {
            deadline = m0_micros();
        }
    }
}
