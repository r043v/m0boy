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

static void paint(GblSgb *s, int x, int y, int palette) {
    if (x >= 0 && x < 20 && y >= 0 && y < 18) s->attr[y][x] = (uint8_t)(palette & 3);
}

/* ATTR_BLK: rectangles, their inside, border and outside */
static void attr_block(GblSgb *s) {
    const int bytes = 16 * s->total;
    int count = s->packet[1] & 0x1f;
    for (const uint8_t *d = s->packet + 2; count-- && d + 6 <= s->packet + bytes; d += 6) {
        const int control = d[0] & 7, x1 = d[2] & 31, y1 = d[3] & 31, x2 = d[4] & 31, y2 = d[5] & 31;
        const int inside = d[1] & 3, outside = d[1] >> 4 & 3;
        int border = d[1] >> 2 & 3, lined = control & 2;
        /* inside or outside alone takes the border with it */
        if (control == 1) { border = inside; lined = 1; }
        if (control == 4) { border = outside; lined = 1; }
        for (int y = 0; y < 18; y++)
            for (int x = 0; x < 20; x++) {
                if (x > x1 && x < x2 && y > y1 && y < y2) { if (control & 1) paint(s, x, y, inside); }
                else if (x < x1 || x > x2 || y < y1 || y > y2) { if (control & 4) paint(s, x, y, outside); }
                else if (lined) paint(s, x, y, border);
            }
    }
}

/* ATTR_LIN: whole rows or columns */
static void attr_line(GblSgb *s) {
    int count = s->packet[1];
    if (count > 16 * s->total - 2) count = 16 * s->total - 2;
    for (int i = 0; i < count; i++) {
        const uint8_t d = s->packet[2 + i];
        for (int k = 0; k < 20; k++)
            if (d & 0x80) paint(s, k, d & 31, d >> 5); else paint(s, d & 31, k, d >> 5);
    }
}

/* ATTR_DIV: two halves and the dividing line */
static void attr_divide(GblSgb *s) {
    const uint8_t d = s->packet[1];
    const int at = s->packet[2] & 31;
    for (int y = 0; y < 18; y++)
        for (int x = 0; x < 20; x++) {
            const int c = d & 0x40 ? y : x;
            paint(s, x, y, c < at ? d >> 2 : c > at ? d : d >> 4);
        }
}

/* ATTR_CHR: a run of tiles, two bits each, first in the high bits */
static void attr_chr(GblSgb *s) {
    int x = s->packet[1], y = s->packet[2], count = s->packet[3] | s->packet[4] << 8;
    const int down = s->packet[5] & 1, room = (16 * s->total - 6) * 4;
    if (count > room) count = room;
    if (count > 360) count = 360;
    if (x >= 20 || y >= 18) return;
    for (int i = 0; i < count; i++) {
        paint(s, x, y, s->packet[6 + i / 4] >> (6 - 2 * (i & 3)));
        if (down) { if (++y == 18) { y = 0; if (++x == 20) x = 0; } }
        else if (++x == 20) { x = 0; if (++y == 18) y = 0; }
    }
}

/* an ATTR file: 18 rows of 5 bytes, the first tile in the high bits */
static void attr_file(GblSgb *s, int n) {
    if (n >= 45) return;
    for (int i = 0; i < 360; i++) paint(s, i % 20, i / 20, s->files[n][i / 4] >> (6 - 2 * (i & 3)));
}

/* PAL_SET: four system palettes by number, then possibly an ATTR file */
static void pal_set(GblSgb *s) {
    for (int i = 0; i < 4; i++)
        memcpy(s->palette[i], s->system[(s->packet[1 + 2 * i] | s->packet[2 + 2 * i] << 8) & 511], sizeof s->palette[i]);
    for (int i = 1; i < 4; i++) s->palette[i][0] = s->palette[0][0];
    if (s->packet[9] & 0x80) attr_file(s, s->packet[9] & 63);
    if (s->packet[9] & 0x40) s->mask = 0;
}

int gbl_sgb_transfer(GblSgb *s, int command, const uint8_t data[4096]) {
    if (command == 0x0b) {
        for (int i = 0; i < 2048; i++) s->system[i / 4][i & 3] = color(data + 2 * i);
        return 1;
    }
    if (command == 0x13) {      /* bit 0: the second 128 tiles */
        memcpy(s->chr[(s->packet[1] & 1) * 128], data, 4096);
        return 1;
    }
    if (command == 0x14) {
        for (int i = 0; i < 32 * 32; i++) s->map[i] = (uint16_t)(data[2 * i] | data[2 * i + 1] << 8);
        for (int i = 0; i < 3 * 16; i++) s->border[i] = color(data + 0x800 + 2 * i);
        return 1;
    }
    if (command == 0x15) {
        memcpy(s->files, data, sizeof s->files);
        return 1;
    }
    return 0;
}

static int run(GblSgb *s) {
    const int command = s->packet[0] >> 3;
    switch (command) {
    case 0x00: set_pair(s, 0, 1); break;
    case 0x01: set_pair(s, 2, 3); break;
    case 0x02: set_pair(s, 0, 3); break;
    case 0x03: set_pair(s, 1, 2); break;
    case 0x04: attr_block(s); break;
    case 0x05: attr_line(s); break;
    case 0x06: attr_divide(s); break;
    case 0x07: attr_chr(s); break;
    case 0x0a: pal_set(s); break;
    case 0x0b: case 0x13: case 0x14: case 0x15: break;    /* the caller brings the data: gbl_sgb_transfer */
    case 0x11:
        s->players = (s->packet[1] & 3) == 3 ? 4 : (uint8_t)((s->packet[1] & 1) + 1);
        s->player = 0;
        break;
    case 0x16:
        attr_file(s, s->packet[1] & 63);
        if (s->packet[1] & 0x40) s->mask = 0;
        break;
    case 0x17: s->mask = s->packet[1] & 3; break;
    default: s->ignored++; s->ignored_ids |= 1u << command; break;
    }
    return command;
}

void gbl_sgb_border(const GblSgb *s, uint16_t out[224][256]) {
    for (int y = 0; y < 224; y++)
        for (int x = 0; x < 256; x++) {
            const uint16_t e = s->map[y / 8 * 32 + x / 8];
            const uint8_t *t = s->chr[e & 255];
            const int row = e & 0x8000 ? 7 - (y & 7) : y & 7;
            const int bit = e & 0x4000 ? x & 7 : 7 - (x & 7);
            const int c = (t[2 * row] >> bit & 1) | (t[2 * row + 1] >> bit & 1) << 1 |
                          (t[16 + 2 * row] >> bit & 1) << 2 | (t[17 + 2 * row] >> bit & 1) << 3;
            const int palette = (e >> 10 & 7) - 4;
            if (c && palette >= 0 && palette < 3) out[y][x] = s->border[16 * palette + c];
            else if (x < 48 || x >= 208 || y < 40 || y >= 184) out[y][x] = s->palette[0][0];
        }
}

void gbl_sgb_compose(const GblSgb *s, const uint16_t shades[144][160], uint16_t out[224][256]) {
    if (s->mask != 1)
        for (int y = 0; y < 144; y++)
            for (int x = 0; x < 160; x++) {
                const int shade = s->mask ? 0 : shades[y][x] & 3;
                /* colour 0 is shared: palette 0's */
                out[40 + y][48 + x] = s->mask == 2 ? 0 : s->palette[shade ? s->attr[y / 8][x / 8] & 3 : 0][shade];
            }
    gbl_sgb_border(s, out);
}

int gbl_sgb_write(GblSgb *s, uint8_t value) {
    const uint8_t lines = value & 0x30;
    const uint8_t p15 = (lines & 0x20) != 0;
    if (p15 && !s->p15 && s->players > 1) s->player = (uint8_t)((s->player + 1) % s->players);
    s->p15 = p15;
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
