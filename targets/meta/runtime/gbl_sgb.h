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
    uint32_t ignored;       /* complete commands this module does not run */
    uint16_t system[512][4]; /* PAL_TRN: the palettes PAL_SET picks from */
    uint8_t files[45][90];  /* ATTR_TRN: the screens ATTR_SET picks from */
} GblSgb;

void gbl_sgb_reset(GblSgb *s);
/* One write to $FF00.  Returns the command number when a command just
 * completed, else -1. */
int gbl_sgb_write(GblSgb *s, uint8_t value);
/* The 4 KiB a transfer command reads from the picture: PAL_TRN ($0B) and
 * ATTR_TRN ($15).  Returns 1 when `command` is one of them. */
int gbl_sgb_transfer(GblSgb *s, int command, const uint8_t data[4096]);
/* P1's low nibble with both select lines high: $F pad 1, $E pad 2... */
static inline uint8_t gbl_sgb_pad_id(const GblSgb *s) { return (uint8_t)(0x0f - s->player); }
#endif
