#include "gbl_sgb.h"
#include <string.h>

void gbl_sgb_reset(GblSgb *s) {
    memset(s, 0, sizeof *s);
    s->players = 1;
}

static uint16_t color(const uint8_t *p) { return (uint16_t)((p[0] | p[1] << 8) & 0x7fff); }

/* PALab: colour 0 shared by the four palettes, then colours 1-3 of a and b */
static void set_pair(GblSgb *s, int a, int b) {
    const uint8_t *p = s->packet + 1;
    for (int i = 0; i < 4; i++) s->palette[i][0] = color(p);
    for (int i = 1; i < 4; i++) {
        s->palette[a][i] = color(p + 2 * i);
        s->palette[b][i] = color(p + 6 + 2 * i);
    }
}

static int run(GblSgb *s) {
    const int command = s->packet[0] >> 3;
    switch (command) {
    case 0x00: set_pair(s, 0, 1); break;
    case 0x01: set_pair(s, 2, 3); break;
    case 0x02: set_pair(s, 0, 3); break;
    case 0x03: set_pair(s, 1, 2); break;
    case 0x11: s->players = (s->packet[1] & 3) == 3 ? 4 : (uint8_t)((s->packet[1] & 1) + 1); break;
    case 0x17: s->mask = s->packet[1] & 3; break;
    default: s->ignored++; break;
    }
    return command;
}

int gbl_sgb_write(GblSgb *s, uint8_t value) {
    const uint8_t lines = value & 0x30;
    if (lines == 0x00) {            /* reset pulse: a packet starts */
        s->active = 1;
        s->ready = 0;
        s->bits = 0;
        return -1;
    }
    if (lines == 0x30) { s->ready = 1; return -1; }
    if (!s->active || !s->ready) return -1;
    s->ready = 0;
    const int one = lines == 0x10;  /* P15 low sends 1, P14 low sends 0 */
    if (s->bits == 128) {           /* stop bit, which must be 0 */
        s->active = 0;
        if (one) { s->done = 0; return -1; }
        if (!s->done) s->total = s->packet[0] & 7 ? s->packet[0] & 7 : 1;
        if (++s->done < s->total) return -1;
        s->done = 0;
        return run(s);
    }
    uint8_t *byte = &s->packet[16 * s->done + s->bits / 8];
    if (!(s->bits & 7)) *byte = 0;
    *byte |= (uint8_t)(one << (s->bits & 7));
    s->bits++;
    return -1;
}
