#ifndef M0_ARMV4T_ARM_H
#define M0_ARMV4T_ARM_H
#include <stdint.h>

/* The first sixteen operations are indexed by the data-processing opcode. */
typedef enum {
    A4_AND, A4_EOR, A4_SUB, A4_RSB, A4_ADD, A4_ADC, A4_SBC, A4_RSC,
    A4_TST, A4_TEQ, A4_CMP, A4_CMN, A4_ORR, A4_MOV, A4_BIC, A4_MVN,
    A4_MRS, A4_MSR, A4_BX, A4_B, A4_BL, A4_SWI,
    A4_MUL, A4_MLA, A4_UMULL, A4_UMLAL, A4_SMULL, A4_SMLAL,
    A4_SWP, A4_SWPB, A4_STR, A4_LDR, A4_STRB, A4_LDRB,
    A4_STRH, A4_LDRH, A4_LDRSB, A4_LDRSH, A4_STM, A4_LDM,
    A4_MCR, A4_MRC, A4_CDP, A4_STC, A4_LDC, A4_INVALID
} Armv4tArmOp;

enum { A4_LSL, A4_LSR, A4_ASR, A4_ROR, A4_RRX, A4_NONE = 255 };
typedef struct {
    Armv4tArmOp op;
    uint32_t imm; /* Rotated constant, byte offset, signed branch delta modulo 2^32 or SWI number. */
    uint16_t list;
    uint8_t cond, rd, rn, rm, rs; /* Long products use rd:rn (high:low), MLA adds rn. */
    uint8_t shift, amount; /* Immediate rotation retained for carry. rs selects register shift. */
    uint8_t flags, pre, up, writeback, user; /* W is encoded, post-index also updates base. */
    uint8_t saved, mask; /* SPSR selector and MSR fields. */
    uint8_t cp, opc1, opc2, long_transfer;
} Armv4tArm;

static inline Armv4tArm armv4t_arm(uint32_t w)
{
    Armv4tArm t = { A4_INVALID, 0, 0, (uint8_t)(w >> 28), A4_NONE, A4_NONE, A4_NONE, A4_NONE,
                    A4_LSL, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    if (t.cond == 15) return t;
    unsigned group = w >> 25 & 7, load = w >> 20 & 1, bit22 = w >> 22 & 1;
    unsigned d = w >> 12 & 15, n = w >> 16 & 15, m = w & 15, s = w >> 8 & 15;
    if (group == 5) {
        t.op = w & (1u << 24) ? A4_BL : A4_B;
        t.imm = ((w & 0xffffffu) ^ 0x800000u) * 4u - 0x2000000u;
        return t;
    }
    if (group == 7) {
        if (w & (1u << 24)) {
            t.op = A4_SWI;
            t.imm = w & 0xffffffu;
        } else {
            t.op = w & 16 ? (load ? A4_MRC : A4_MCR) : A4_CDP;
            t.cp = s;
            t.opc1 = w & 16 ? (w >> 21 & 7) : (w >> 20 & 15);
            t.opc2 = w >> 5 & 7;
            t.rd = d;
            t.rn = n;
            t.rm = m;
        }
        return t;
    }
    if (!group && (w & 0x0ffffff0u) == 0x012fff10u) {
        t.op = A4_BX;
        t.rm = m;
        return t;
    }
    if (!group && (w & 0x90) == 0x90 && !(w & 0x60)) {
        if ((w & 0x0fb00ff0u) == 0x01000090u) {
            t.op = bit22 ? A4_SWPB : A4_SWP;
            t.rd = d;
            t.rn = n;
        } else {
            if ((w & 0x0fc00000u) == 0)
                t.op = w & (1u << 21) ? A4_MLA : A4_MUL;
            else if ((w & 0x0f800000u) == 0x00800000u)
                t.op = (Armv4tArmOp)(A4_UMULL + (w >> 21 & 3));
            else return t;
            t.flags = load;
            t.rd = n;
            if (t.op != A4_MUL) t.rn = d;
            t.rs = s;
        }
        t.rm = m;
        return t;
    }
    if (group >= 2 || (!group && (w & 0x90) == 0x90)) {
        t.pre = w >> 24 & 1;
        t.up = w >> 23 & 1;
        t.writeback = w >> 21 & 1;
        t.rn = n;
        if (group == 4) {
            t.op = load ? A4_LDM : A4_STM;
            t.list = w & 65535;
            t.user = bit22; /* LDM with PC instead restores CPSR. */
            return t;
        }
        t.rd = d;
        if (group == 6) {
            t.op = load ? A4_LDC : A4_STC;
            t.long_transfer = bit22;
            t.cp = s;
            t.imm = (w & 255) * 4;
            return t;
        }
        if (!group) {
            unsigned kind = w >> 5 & 3;
            if ((!load && kind != 1) || (!bit22 && s)) return t;
            t.op = kind == 1 ? (load ? A4_LDRH : A4_STRH) : kind == 2 ? A4_LDRSB : A4_LDRSH;
            if (bit22) t.imm = s * 16 + m;
            else t.rm = m;
            return t;
        }
        if (group == 3 && (w & 16)) return t;
        t.op = bit22 ? (load ? A4_LDRB : A4_STRB) : (load ? A4_LDR : A4_STR);
        t.user = !t.pre && t.writeback;
        if (group == 2) {
            t.imm = w & 4095;
            return t;
        }
    } else {
        unsigned code = w >> 21 & 15;
        if (code >= 8 && code <= 11 && !load) {
            t.saved = bit22;
            if ((w & 0x0fbf0fffu) == 0x010f0000u) {
                t.op = A4_MRS;
                t.rd = d;
                return t;
            }
            if ((w & 0x0fb0fff0u) != 0x0120f000u && (w & 0x0fb0f000u) != 0x0320f000u)
                return t;
            t.op = A4_MSR;
            t.mask = n;
        } else {
            t.op = (Armv4tArmOp)code;
            t.flags = load;
            if (code < 8 || code > 11) t.rd = d;
            else t.user = d == 15; /* the old TSTP...CMNP restore CPSR */
            if (code != A4_MOV && code != A4_MVN) t.rn = n;
        }
        if (group == 1) {
            t.amount = s * 2;
            t.imm = w & 255;
            if (t.amount) t.imm = (t.imm >> t.amount) | (t.imm << (32 - t.amount));
            return t;
        }
    }
    /* Register operand shared between data processing and scaled addressing. */
    t.rm = m;
    t.shift = w >> 5 & 3;
    if (w & 16) t.rs = s;
    else {
        t.amount = w >> 7 & 31;
        if (!t.amount && t.shift == A4_ROR) t.shift = A4_RRX;
        if (!t.amount && (t.shift == A4_ASR || t.shift == A4_LSR)) t.amount = 32;
    }
    return t;
}
#endif
