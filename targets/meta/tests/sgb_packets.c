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
    p[0] = 0x04 << 3 | 2;
    CHECK(send(&s, p) == -1);
    CHECK(send(&s, p) == 0x04 && s.ignored == 1);
    printf("sgb packets ok\n");
    return 0;
}
