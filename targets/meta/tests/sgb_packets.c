/* packets clocked through P1: palettes, mask, players, a two-packet command */
#include <stdio.h>
#include <string.h>
#include "gbl_sgb.h"

static int send(GblSgb *s, const uint8_t p[16]) {
    int r = gbl_sgb_write(s, 0x00);
    r = gbl_sgb_write(s, 0x30);
    for (int i = 0; i <= 128; i++) {
        const int one = i < 128 && (p[i / 8] >> (i & 7) & 1);
        r = gbl_sgb_write(s, one ? 0x10 : 0x20);
        gbl_sgb_write(s, 0x30);
    }
    return r;
}

#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); return 1; } } while (0)

int main(void) {
    GblSgb s;
    gbl_sgb_reset(&s);
    uint8_t p[16] = {0x01 << 3 | 1, 0xff, 0x7f, 1, 0, 2, 0, 3, 0, 4, 0, 5, 0, 6, 0x80};
    CHECK(send(&s, p) == 0x01);
    CHECK(s.palette[0][0] == 0x7fff && s.palette[2][1] == 1 && s.palette[2][3] == 3);
    CHECK(s.palette[3][1] == 4 && s.palette[3][3] == 6);
    memset(p, 0, sizeof p); p[0] = 0x17 << 3 | 1; p[1] = 2;
    CHECK(send(&s, p) == 0x17 && s.mask == 2);
    p[0] = 0x11 << 3 | 1; p[1] = 3;
    CHECK(send(&s, p) == 0x11 && s.players == 4);
    /* the pads rotate on each rising edge of P15 */
    const int first = gbl_sgb_pad_id(&s);
    gbl_sgb_write(&s, 0x10);
    gbl_sgb_write(&s, 0x30);
    CHECK(gbl_sgb_pad_id(&s) == (first == 0x0c ? 0x0f : first - 1));
    /* block 2..5 x 3..6: inside 1, border 2, outside 3 */
    memset(p, 0, sizeof p);
    p[0] = 0x04 << 3 | 1; p[1] = 1; p[2] = 7; p[3] = 1 | 2 << 2 | 3 << 4; p[4] = 2; p[5] = 3; p[6] = 5; p[7] = 6;
    CHECK(send(&s, p) == 0x04 && s.attr[4][3] == 1 && s.attr[3][2] == 2 && s.attr[0][0] == 3);
    memset(p, 0, sizeof p);             /* row 9 takes palette 2 */
    p[0] = 0x05 << 3 | 1; p[1] = 1; p[2] = 0x80 | 2 << 5 | 9;
    CHECK(send(&s, p) == 0x05 && s.attr[9][0] == 2 && s.attr[9][19] == 2 && s.attr[8][0] != 2);
    memset(p, 0, sizeof p);             /* split at column 10 */
    p[0] = 0x06 << 3 | 1; p[1] = 1 | 2 << 2 | 3 << 4; p[2] = 10;
    CHECK(send(&s, p) == 0x06 && s.attr[5][0] == 2 && s.attr[5][10] == 3 && s.attr[5][19] == 1);
    memset(p, 0, sizeof p);             /* 3 tiles from (18,0), over the row's end */
    p[0] = 0x07 << 3 | 1; p[1] = 18; p[3] = 3; p[6] = 0x1b;
    CHECK(send(&s, p) == 0x07 && s.attr[0][18] == 0 && s.attr[0][19] == 1 && s.attr[1][0] == 2);
    static uint8_t data[4096];
    data[2 * 4 * 300] = 0x1f;           /* system palette 300, colour 0 */
    data[2 * 4 * 300 + 2] = 0xe0;       /* colour 1 */
    CHECK(gbl_sgb_transfer(&s, 0x0b, data));
    memset(data, 0, sizeof data);
    data[90 * 2 + 5] = 0x6c;            /* file 2, row 1: 1 2 3 0 */
    CHECK(gbl_sgb_transfer(&s, 0x15, data) && !gbl_sgb_transfer(&s, 0x04, data));
    memset(p, 0, sizeof p);             /* four times palette 300, file 2, mask off */
    p[0] = 0x0a << 3 | 1;
    for (int i = 0; i < 4; i++) { p[1 + 2 * i] = 300 & 255; p[2 + 2 * i] = 300 >> 8; }
    p[9] = 0xc0 | 2;
    s.mask = 2;
    CHECK(send(&s, p) == 0x0a && s.palette[3][0] == 0x1f && s.palette[2][1] == 0xe0 && s.mask == 0);
    CHECK(s.attr[1][0] == 1 && s.attr[1][1] == 2 && s.attr[1][2] == 3 && s.attr[1][3] == 0);
    memset(s.attr, 0, sizeof s.attr);
    memset(p, 0, sizeof p);
    p[0] = 0x16 << 3 | 1; p[1] = 2;
    CHECK(send(&s, p) == 0x16 && s.attr[1][2] == 3);
    memset(data, 0, sizeof data);       /* tile 129: colour 9 at its left pixel */
    data[32] = 0x80;
    data[32 + 17] = 0x80;
    memset(p, 0, sizeof p);
    p[0] = 0x13 << 3 | 1; p[1] = 1;
    CHECK(send(&s, p) == 0x13 && gbl_sgb_transfer(&s, 0x13, data));
    memset(data, 0, sizeof data);       /* tile 129 at (0,0), flipped at (7,6) */
    data[0] = 129; data[1] = 5 << 2;
    data[2 * (6 * 32 + 7)] = 129; data[2 * (6 * 32 + 7) + 1] = 5 << 2 | 0x40;
    data[0x800 + 2 * (16 + 9)] = 0x34;
    CHECK(gbl_sgb_transfer(&s, 0x14, data));
    static uint16_t out[224][256];
    for (int y = 0; y < 224; y++)
        for (int x = 0; x < 256; x++) out[y][x] = 0x1234;
    gbl_sgb_border(&s, out);
    CHECK(out[0][0] == 0x34 && out[0][1] == s.palette[0][0]);
    CHECK(out[48][63] == 0x34 && out[48][62] == 0x1234 && out[40][47] == s.palette[0][0]);
    {   /* the composed picture: tile attributes, the shared colour 0, MASK_EN */
        static uint16_t shades[144][160], pic[224][256];
        const uint16_t (*lines)[160] = (const uint16_t (*)[160])shades;
        shades[0][0] = 3;
        s.attr[0][0] = 1;
        s.palette[1][3] = 0x0421;
        s.mask = 0;
        gbl_sgb_compose(&s, lines, pic);
        CHECK(pic[40][48] == 0x0421 && pic[183][207] == s.palette[0][0] && pic[0][0] == out[0][0]);
        shades[0][0] = 0;
        s.mask = 1;
        gbl_sgb_compose(&s, lines, pic);
        CHECK(pic[40][48] == 0x0421);
        s.mask = 2;
        gbl_sgb_compose(&s, lines, pic);
        CHECK(pic[140][148] == 0);
    }
    memset(p, 0, sizeof p);
    p[0] = 0x08 << 3 | 2;
    CHECK(send(&s, p) == -1);
    CHECK(send(&s, p) == 0x08 && s.ignored == 1 && s.ignored_ids == 1u << 0x08);
    printf("sgb packets ok\n");
    return 0;
}
