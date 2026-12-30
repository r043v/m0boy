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
    uint32_t ignored;       /* complete commands this module does not run */
} GblSgb;

void gbl_sgb_reset(GblSgb *s);
/* One write to $FF00.  Returns the command number when a command just
 * completed, else -1. */
int gbl_sgb_write(GblSgb *s, uint8_t value);
#endif
