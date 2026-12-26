#ifndef M0_ARMV4T_ALU_H
#define M0_ARMV4T_ALU_H
#include "armv4t_arm.h"

/* AOT operands are constants. Fold arithmetic and shifts in the caller
   independently of the size of the bus and device implementations. */
#ifndef M0_ARMV4T_FOLD
#define M0_ARMV4T_FOLD static inline
#endif

#define A4_N UINT32_C(0x80000000)
#define A4_Z UINT32_C(0x40000000)
#define A4_C UINT32_C(0x20000000)
#define A4_V UINT32_C(0x10000000)
#define A4_NZCV (A4_N | A4_Z | A4_C | A4_V)

typedef struct { uint32_t value, nzcv; } Armv4tResult;
typedef struct { uint32_t value, carry; } Armv4tShift; /* Carry uses the CPSR bit position. */

static inline int armv4t_pass(unsigned cond, uint32_t psr)
{
    int n = !!(psr & A4_N), z = !!(psr & A4_Z), c = !!(psr & A4_C), v = !!(psr & A4_V);
    int pass;
    switch (cond >> 1) {
    case 0: pass = z; break;
    case 1: pass = c; break;
    case 2: pass = n; break;
    case 3: pass = v; break;
    case 4: pass = c && !z; break;
    case 5: pass = n == v; break;
    case 6: pass = !z && n == v; break;
    default: pass = 1; break;
    }
    return pass ^ (cond & 1);
}

static inline uint32_t armv4t_nz(uint32_t x)
{
    return x ? x & A4_N : A4_Z;
}

/* Decoder normalizes immediate zero. Register counts use the low byte. */
M0_ARMV4T_FOLD Armv4tShift armv4t_shift(uint32_t x, unsigned type, unsigned count, uint32_t psr)
{
    Armv4tShift r = { x, psr & A4_C };
    unsigned n = count & 255;
    if (type == A4_RRX) {
        r.value = (r.carry << 2) | (x >> 1);
        r.carry = x & 1 ? A4_C : 0;
    } else if (n) {
        switch (type) {
        case A4_LSL:
            r.carry = n <= 32 && ((x >> (32 - n)) & 1) ? A4_C : 0;
            r.value = n < 32 ? x << n : 0;
            break;
        case A4_LSR:
            r.carry = n <= 32 && ((x >> (n - 1)) & 1) ? A4_C : 0;
            r.value = n < 32 ? x >> n : 0;
            break;
        case A4_ASR: {
            uint32_t fill = 0u - (x >> 31);
            r.carry = (n < 32 ? (x >> (n - 1)) & 1 : fill) ? A4_C : 0;
            r.value = n < 32 ? (x >> n) | (fill << (32 - n)) : fill;
            break;
        }
        case A4_ROR:
            n &= 31;
            if (n) r.value = (x >> n) | (x << (32 - n));
            r.carry = r.value & A4_N ? A4_C : 0;
            break;
        }
    }
    return r;
}

M0_ARMV4T_FOLD Armv4tResult armv4t_sum(uint32_t a, uint32_t b, unsigned carry)
{
    uint64_t wide = (uint64_t)a + b + carry;
    uint32_t x = (uint32_t)wide;
    Armv4tResult r = { x, armv4t_nz(x) };
    if (wide >> 32) r.nzcv |= A4_C;
    if ((a ^ x) & (b ^ x) & A4_N) r.nzcv |= A4_V;
    return r;
}

/* For data-processing operations only. The caller handles S, tests and PC writes. */
M0_ARMV4T_FOLD Armv4tResult armv4t_alu(Armv4tArmOp op, uint32_t a, Armv4tShift rhs, uint32_t psr)
{
    uint32_t b = rhs.value, x;
    unsigned carry = !!(psr & A4_C);
    switch (op) {
    case A4_ADD: case A4_CMN: return armv4t_sum(a, b, 0);
    case A4_ADC: return armv4t_sum(a, b, carry);
    case A4_SUB: case A4_CMP: return armv4t_sum(a, ~b, 1);
    case A4_RSB: return armv4t_sum(b, ~a, 1);
    case A4_SBC: return armv4t_sum(a, ~b, carry);
    case A4_RSC: return armv4t_sum(b, ~a, carry);
    case A4_AND: case A4_TST: x = a & b; break;
    case A4_EOR: case A4_TEQ: x = a ^ b; break;
    case A4_ORR: x = a | b; break;
    case A4_BIC: x = a & ~b; break;
    case A4_MVN: x = ~b; break;
    default: x = b; break; /* MOV */
    }
    Armv4tResult r = { x, armv4t_nz(x) | rhs.carry | (psr & A4_V) };
    return r;
}
#endif
