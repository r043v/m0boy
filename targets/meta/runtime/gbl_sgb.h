/* Super Game Boy command reception: the bits a cartridge clocks out on P1.
 * From public documentation (Pan Docs), not measured here. */
#ifndef GBL_SGB_H
#define GBL_SGB_H
#include <stdint.h>

typedef struct {
    uint8_t packet[16 * 7];
    uint16_t bits;          /* bits received of the current 16-byte packet */
    uint8_t active, ready;  /* between a reset pulse and the stop bit; P1 back to $30 */
    uint8_t done, total;    /* packets of the current command */
    uint16_t palette[4][4]; /* BGR555 */
    uint8_t mask;           /* MASK_EN: 0 off, 1 freeze, 2 black, 3 colour 0 */
    uint8_t players;        /* MLT_REQ: 1, 2 or 4 */
    uint8_t attr[18][20];   /* palette of each screen tile (ATTR_BLK/LIN/DIV/CHR) */
    uint8_t player, p15;    /* MLT_REQ rotation: current pad, last P15 level */
    uint8_t chr[256][32];   /* CHR_TRN: the border's 4bpp tiles */
    uint16_t map[32 * 32];  /* PCT_TRN: its tile map... */
    uint16_t border[3 * 16];/* ...and SNES palettes 4-6 */
    uint32_t ignored;       /* complete commands this module does not run */
    uint32_t ignored_ids;   /* one bit per command number among them */
    uint16_t system[512][4]; /* PAL_TRN: the palettes PAL_SET picks from */
    uint8_t files[45][90];  /* ATTR_TRN: the screens ATTR_SET picks from */
} GblSgb;

void gbl_sgb_reset(GblSgb *s);
/* One write to $FF00.  Returns the command number when a command just
 * completed, else -1. */
int gbl_sgb_write(GblSgb *s, uint8_t value);
/* The 4 KiB a transfer command reads from the picture: PAL_TRN ($0B),
 * CHR_TRN ($13), PCT_TRN ($14) and ATTR_TRN ($15).  Returns 1 when `command`
 * is one of them. */
int gbl_sgb_transfer(GblSgb *s, int command, const uint8_t data[4096]);
/* The 256x224 border in BGR555.  Transparent pixels take the backdrop,
 * palette 0's colour 0, except in the 160x144 window at (48,40) where they
 * are left alone for the Game Boy picture. */
void gbl_sgb_border(const GblSgb *s, uint16_t out[224][256]);
/* The whole SGB picture: the Game Boy screen (shades 0-3) through the tile
 * attributes and MASK_EN, the border over it.  `out` is kept between frames:
 * MASK_EN 1 leaves the last window there. */
void gbl_sgb_compose(const GblSgb *s, const uint16_t shades[144][160], uint16_t out[224][256]);
/* The core's receiver when it runs a cartridge declaring SGB, else null. */
const GblSgb *gbl_sgb_core(void);
/* P1's low nibble with both select lines high: $F pad 1, $E pad 2... */
static inline uint8_t gbl_sgb_pad_id(const GblSgb *s) { return (uint8_t)(0x0f - s->player); }
#endif
