#include "../../common/runtime/armv4t_thumb.h"
#include <stdio.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%04x: %s\n", h, #x); return 1; } } while (0)

int main(void)
{
    unsigned h;
    unsigned seen[T4_BL_LOW + 1] = {0};
    for (h = 0; h <= 65535; ++h) {
        Armv4tThumb t = armv4t_thumb(h);
        unsigned page = h >> 8;
        int reserved = (page == 0x47 && (h & 135)) ||
            (page >= 0xb1 && page <= 0xbf && page != 0xb4 && page != 0xb5 &&
             page != 0xbc && page != 0xbd) || page == 0xde || (page >= 0xe8 && page <= 0xef);
        CHECK((t.op == T4_INVALID) == reserved);
        CHECK((unsigned)t.op <= T4_BL_LOW);
        ++seen[t.op];
        CHECK(t.rd < 16 || t.rd == T4_NONE);
        CHECK(t.rn < 16 || t.rn == T4_NONE);
        CHECK(t.rm < 16 || t.rm == T4_NONE);
        if (page >= 0x50 && page <= 0x5f) {
            static const Armv4tThumbOp memory[] = { T4_STR, T4_STRH, T4_STRB, T4_LDRSB,
                                                  T4_LDR, T4_LDRH, T4_LDRB, T4_LDRSH };
            CHECK(t.op == memory[(page - 0x50) / 2]);
            CHECK(t.rm == ((h >> 6) & 7));
        }
        if (page >= 0xd0 && page <= 0xdd) {
            CHECK(t.op == T4_BRANCH && t.cond == page - 0xd0);
            CHECK(t.imm == (int8_t)h * 2);
        }
        if (page >= 0xe0 && !reserved) {
            int offset = (int)(h % 2048);
            if (offset >= 1024) offset -= 2048;
            if (page < 0xe8) CHECK(t.op == T4_BRANCH && t.imm == offset * 2);
            else if (page < 0xf8) CHECK(t.op == T4_BL_HIGH && t.imm == offset * 4096);
            else CHECK(t.op == T4_BL_LOW && t.imm == (int)(h % 2048) * 2);
        }
    }
    for (h = 0; h <= T4_BL_LOW; ++h) CHECK(seen[h]);
    CHECK(armv4t_thumb(0x0800).imm == 32);
    CHECK(armv4t_thumb(0x46fe).rd == 14 && armv4t_thumb(0x46fe).rm == 15);
    CHECK(armv4t_thumb(0x5eff).op == T4_LDRSH);
    CHECK(armv4t_thumb(0x6fff).imm == 124);
    CHECK(armv4t_thumb(0xb0ff).imm == -508);
    CHECK(armv4t_thumb(0xb501).list == 0x4001);
    CHECK(armv4t_thumb(0xbd81).list == 0x8081);
    return 0;
}
