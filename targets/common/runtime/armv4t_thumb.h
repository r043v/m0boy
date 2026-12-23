#ifndef M0_ARMV4T_THUMB_H
#define M0_ARMV4T_THUMB_H
#include <stdint.h>

/* Contiguous groups follow the encoded operation fields. */
typedef enum {
    T4_INVALID,
    T4_LSL, T4_LSR, T4_ASR,
    T4_ADD, T4_SUB, T4_MOV, T4_CMP,
    T4_AND, T4_EOR, T4_LSL_REG, T4_LSR_REG, T4_ASR_REG, T4_ADC, T4_SBC, T4_ROR,
    T4_TST, T4_NEG, T4_CMP_REG, T4_CMN, T4_ORR, T4_MUL, T4_BIC, T4_MVN,
    T4_ADD_HI, T4_CMP_HI, T4_MOV_HI, T4_BX,
    T4_STR, T4_STRH, T4_STRB, T4_LDRSB, T4_LDR, T4_LDRH, T4_LDRB, T4_LDRSH,
    T4_ADDRESS, T4_ADJUST_SP, T4_PUSH, T4_POP, T4_STM, T4_LDM,
    T4_BRANCH, T4_SWI, T4_BL_HIGH, T4_BL_LOW
} Armv4tThumbOp;

enum { T4_NONE = 255 };
typedef struct {
    Armv4tThumbOp op;
    int32_t imm; /* Byte displacement or literal. Branch base is PC+4, BL low uses LR. */
    uint16_t list;
    uint8_t rd, rn, rm, cond; /* rd also names store data. rm absent for immediate offsets. */
} Armv4tThumb;

static inline Armv4tThumb armv4t_thumb(uint16_t h)
{
    Armv4tThumb t = { T4_INVALID, 0, 0, T4_NONE, T4_NONE, T4_NONE, 14 };
    unsigned d = h & 7, s = h >> 3 & 7, a = h >> 8 & 7, k = h >> 6 & 7;
    unsigned load = h >> 11 & 1;
    switch (h >> 12) {
    case 0: case 1:
        t.rd = d;
        t.rn = s;
        if (h < 0x1800) {
            t.op = (Armv4tThumbOp)(T4_LSL + (h >> 11));
            t.imm = h >> 6 & 31;
            if (!t.imm && t.op != T4_LSL) t.imm = 32;
        } else {
            t.op = h & 512 ? T4_SUB : T4_ADD;
            if (h & 1024) t.imm = k;
            else t.rm = k;
        }
        break;
    case 2: case 3:
        t.op = h < 0x3000 ? (load ? T4_CMP : T4_MOV) : (load ? T4_SUB : T4_ADD);
        t.rd = a;
        if (t.op != T4_MOV) t.rn = a;
        t.imm = h & 255;
        break;
    case 4:
        if (h & 2048) {
            t.op = T4_LDR;
            t.rd = a;
            t.rn = 15; /* Word-aligned visible PC, also used by ADDRESS. */
            t.imm = (h & 255) * 4;
        } else if (h & 1024) {
            if ((h & 0x300) == 0x300) {
                if (h & 0x87) break; /* Reserved or BLX. */
                t.op = T4_BX;
            } else {
                t.op = (Armv4tThumbOp)(T4_ADD_HI + (a & 3));
                t.rd = d + ((h >> 4) & 8);
                if (t.op != T4_MOV_HI) t.rn = t.rd;
            }
            t.rm = h >> 3 & 15;
        } else {
            t.op = (Armv4tThumbOp)(T4_AND + ((h >> 6) & 15));
            t.rd = d;
            if (t.op != T4_NEG && t.op != T4_MVN) t.rn = d;
            t.rm = s;
        }
        break;
    case 5:
        t.op = (Armv4tThumbOp)(T4_STR + ((h >> 9) & 7));
        t.rd = d;
        t.rn = s;
        t.rm = k;
        break;
    case 6: case 7: case 8:
        t.rd = d;
        t.rn = s;
        t.op = h >= 0x8000 ? (load ? T4_LDRH : T4_STRH)
             : h >= 0x7000 ? (load ? T4_LDRB : T4_STRB) : (load ? T4_LDR : T4_STR);
        t.imm = ((h >> 6) & 31) * (h >= 0x8000 ? 2 : h >= 0x7000 ? 1 : 4);
        break;
    case 9: case 10:
        t.op = h >= 0xa000 ? T4_ADDRESS : (load ? T4_LDR : T4_STR);
        t.rd = a;
        t.rn = h >= 0xa000 && !load ? 15 : 13;
        t.imm = (h & 255) * 4;
        break;
    case 11:
        if ((h >> 8) == 0xb0) {
            t.op = T4_ADJUST_SP;
            t.rd = t.rn = 13;
            t.imm = (h & 127) * (h & 128 ? -4 : 4);
        } else if ((a & 6) == 4) {
            t.op = load ? T4_POP : T4_PUSH;
            t.rn = 13;
            t.list = h & 255;
            if (a & 1) t.list |= load ? 0x8000 : 0x4000;
        }
        break;
    case 12:
        t.op = load ? T4_LDM : T4_STM;
        t.rn = a;
        t.list = h & 255;
        break;
    case 13:
        if ((h >> 8) == 0xdf) {
            t.op = T4_SWI;
            t.imm = h & 255;
        } else if ((h >> 8) != 0xde) {
            t.op = T4_BRANCH;
            t.cond = h >> 8 & 15;
            t.imm = ((h & 255) - (h & 128) * 2) * 2;
        }
        break;
    case 14: case 15:
        if (h >= 0xf800) {
            t.op = T4_BL_LOW;
            t.imm = (h & 2047) * 2;
        } else if (h < 0xe800 || h >= 0xf000) {
            t.op = h < 0xe800 ? T4_BRANCH : T4_BL_HIGH;
            t.imm = ((h & 2047) - (h & 1024) * 2) * (h < 0xe800 ? 2 : 4096);
        }
        break;
    }
    return t;
}
#endif
