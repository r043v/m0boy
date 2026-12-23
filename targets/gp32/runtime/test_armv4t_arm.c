#include "../../common/runtime/armv4t_arm.h"
#include <stdio.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)
int main(void)
{
    static const struct { uint32_t bits; Armv4tArmOp op; } examples[] = {
        {0x012fff1e,A4_BX}, {0x012fff30,A4_INVALID}, {0x016f0f10,A4_INVALID},
        {0x010f1000,A4_MRS}, {0x016ff003,A4_MSR}, {0x0328f480,A4_MSR},
        {0x00010293,A4_MUL}, {0x00214293,A4_MLA}, {0x00814293,A4_UMULL},
        {0x00a14293,A4_UMLAL}, {0x00c14293,A4_SMULL}, {0x00e14293,A4_SMLAL},
        {0x01010092,A4_SWP}, {0x01410092,A4_SWPB}, {0x01010192,A4_INVALID},
        {0x01c120b3,A4_STRH}, {0x019120b3,A4_LDRH}, {0x019120d3,A4_LDRSB},
        {0x01d12aff,A4_LDRSH}, {0x01c120d3,A4_INVALID}, {0x019121b3,A4_INVALID},
        {0x079ff100,A4_LDR}, {0x079ff110,A4_INVALID}, {0x04212004,A4_STR},
        {0x05d10000,A4_LDRB}, {0x05c10000,A4_STRB}, {0x092d4010,A4_STM},
        {0x08bd8010,A4_LDM}, {0x0affffff,A4_B}, {0x0b800000,A4_BL},
        {0x0f123456,A4_SWI}, {0x0e110f10,A4_MRC}, {0x0e010f10,A4_MCR},
        {0x0e010f00,A4_CDP}, {0x0c100000,A4_LDC}, {0x0c000000,A4_STC}
    };
    for (unsigned c = 0; c < 16; ++c) {
        for (unsigned i = 0; i < sizeof examples / sizeof *examples; ++i) {
            Armv4tArm t = armv4t_arm(c << 28 | examples[i].bits);
            CHECK(t.cond == c && t.op == (c == 15 ? A4_INVALID : examples[i].op));
        }
    }
    for (unsigned code = 0; code < 16; ++code)
        for (unsigned v = 0; v < 4096; ++v) {
            Armv4tArm t = armv4t_arm(0xe2100000u | code << 21 | v);
            uint32_t expected = v & 255;
            for (unsigned i = 0; i < (v >> 8); ++i) expected = expected >> 2 | expected << 30;
            CHECK(t.op == (Armv4tArmOp)code && t.imm == expected && t.amount == (v >> 8) * 2);
            CHECK(t.flags && t.rm == A4_NONE && (t.rd == A4_NONE) == (code >= 8 && code <= 11));
        }
    CHECK(armv4t_arm(0xea7fffff).imm == 33554428);
    CHECK(armv4t_arm(0xeb800000).imm == 0xfe000000);
    CHECK(armv4t_arm(0xeaffffff).imm == 0xfffffffc);
    CHECK(armv4t_arm(0xe1a00061).shift == A4_RRX);
    CHECK(armv4t_arm(0xe1a00021).amount == 32);
    CHECK(armv4t_arm(0xe1a00321).amount == 6);
    CHECK(armv4t_arm(0xe1a00331).rs == 3);
    Armv4tArm t = armv4t_arm(0xe0e14293);
    CHECK(t.rd == 1 && t.rn == 4 && t.rm == 3 && t.rs == 2);
    t = armv4t_arm(0xe1d12aff);
    CHECK(t.pre && t.up && !t.writeback && t.imm == 175 && t.rm == A4_NONE);
    t = armv4t_arm(0xee110f10);
    CHECK(t.cp == 15 && !t.opc1 && !t.opc2 && t.rn == 1 && !t.rm && !t.rd);
    CHECK(armv4t_arm(0xe4212004).user);
    return 0;
}
