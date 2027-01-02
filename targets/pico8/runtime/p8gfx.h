/* PICO-8 drawing state and the 128x128 4-bit screen (two pixels per byte,
 * the low nibble is the left one). */
#ifndef P8GFX_H
#define P8GFX_H

#include <stdint.h>
#include "p8_rom.h"

#ifdef __cplusplus
extern "C" {
#endif

#define P8_W 128
#define P8_H 128
#define P8_CART_BYTES 0x4300u

typedef struct P8Gfx {
    int16_t cam_x, cam_y;
    int16_t clip_x0, clip_y0, clip_x1, clip_y1; /* x1, y1 exclusive */
    int16_t cur_x, cur_y, margin;
    uint8_t pen;
    uint8_t pal_draw[16];   /* low nibble: colour; 0x10: transparent */
    uint8_t pal_screen[16]; /* applied when the frame is displayed */
    uint8_t pal_simple;     /* the draw palette is the default one: colour 0 transparent, the others as they are */
    uint16_t fillp;         /* 4x4 pattern of the shapes, bit 15 top left */
    uint8_t fillp_clear;    /* pattern pixels are left alone */
    uint8_t tline[4];       /* 0x5f38: mask x and y, offset x and y, in tiles */
    uint8_t tline_precision;
} P8Gfx;

extern P8Gfx p8g;
extern uint8_t p8_screen[(P8_W * P8_H) / 2];
/* set while the platform is still sending p8_screen to the panel (META):
 * whatever writes the screen waits for it first */
extern volatile uint8_t p8_screen_busy;
#define P8_SCREEN_WRITE() do { while (p8_screen_busy) {} } while (0)
/* sprites (0x0000), map (0x2000, rows 32-63 in 0x1000), flags (0x3000),
 * music (0x3100) and sound effects (0x3200) as the cartridge holds them;
 * generated, in flash -- in RAM when the cartridge writes it (mset, sset, fset) */
#if __has_include("p8_gen_config.h")
#include "p8_gen_config.h"
#endif
#ifdef P8_CART_WRITABLE
extern uint8_t p8_cart[P8_CART_BYTES];
#else
extern const uint8_t p8_cart[P8_CART_BYTES];
#endif
#ifdef P8_CART_RELOAD
extern const uint8_t p8_cart_rom[P8_CART_BYTES];
#endif
void p8_gfx_sset(int x, int y, int colour);
void p8_gfx_mset(int celx, int cely, int tile);
void p8_gfx_fset(int n, int bit, int value); /* bit < 0: the whole byte */
extern const uint8_t p8_font_data[];

void p8_gfx_reset(void);
/* to call after the draw palette changed */
void p8_gfx_pal_changed(void);
void p8_gfx_cls(int color);
void p8_gfx_oval(int x0, int y0, int x1, int y1, int col, int fill);
void p8_gfx_rrect(int x, int y, int w, int h, int r, int col, int fill);
void p8_gfx_tline(int x0, int y0, int x1, int y1, uint32_t mx, uint32_t my, uint32_t mdx, uint32_t mdy, int layer);
int p8_gfx_sget(int x, int y);
int p8_gfx_mget(int x, int y);
int p8_gfx_fget(int n);
void p8_gfx_pset(int x, int y, int col);
int p8_gfx_pget(int x, int y);
void p8_gfx_line(int x0, int y0, int x1, int y1, int col);
void p8_gfx_rect(int x0, int y0, int x1, int y1, int col, int fill);
void p8_gfx_circ(int cx, int cy, int r, int col, int fill);
/* w and h in pixels */
void p8_gfx_spr(int n, int x, int y, int w, int h, int flip_x, int flip_y);
void p8_gfx_sspr(int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh, int flip_x, int flip_y);
void p8_gfx_map(int celx, int cely, int sx, int sy, int cw, int ch, int layers);
int p8_gfx_print(const char *s, unsigned len, int x, int y, int col, int margin, int *out_x, int *out_y);
/* RGB of the 16 base colours, 0xRRGGBB */
extern const uint32_t p8_palette_rgb[16];

/* buttons: bit 0 left, 1 right, 2 up, 3 down, 4 O, 5 X */
extern uint16_t p8_buttons, p8_btnp;
extern uint32_t p8_frames;
extern unsigned p8_fps;
/* called once per frame after _draw with the buttons now held: updates
 * btnp (with its auto-repeat) and the frame counter */
void p8_input_update(uint16_t mask);
void p8_input_reset(void);
void p8_seed_rng(uint32_t seed);

#ifdef __cplusplus
}
#endif

#endif
