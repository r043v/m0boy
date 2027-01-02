/* Runtime helpers shared by the translated x86 code: the WonderSwan (V30MZ)
 * and DOS (8086/386) runtimes.  Only what has the same meaning on every x86
 * belongs here; shifts, multiplications, divisions, bus accesses and cycle
 * counts stay with each machine. */
#ifndef M0BOY_X86_GEN_H
#define M0BOY_X86_GEN_H

#include <stdint.h>

/* PF: even number of ones in the low byte of a result. */
static inline int x86_gen_parity_even(uint32_t value)
{
#if defined(__GNUC__) || defined(__clang__)
    return !__builtin_parity(value & 255u);
#else
    unsigned p = (unsigned)value & 255u;
    p ^= p >> 4;
    p ^= p >> 2;
    p ^= p >> 1;
    return !(p & 1u);
#endif
}

/* The low `bits` (8, 16 or 32) of a value, sign-extended to 32 bits. */
static inline uint32_t x86_gen_sext(uint32_t value, unsigned bits)
{
    if (bits >= 32u)
        return value;
    const uint32_t sign = UINT32_C(1) << (bits - 1u);
    return ((value & ((sign << 1) - 1u)) ^ sign) - sign;
}

/* Condition `code` of Jcc / SETcc on a FLAGS image (CF 1, PF 4, ZF 64,
 * SF 128, OF 2048); odd codes negate.  Constant codes fold away. */
static inline int x86_gen_cond(uint32_t flags, unsigned code)
{
    const int signed_less = ((flags & 128u) != 0) != ((flags & 2048u) != 0);
    int taken;
    switch (code >> 1) {
    case 0: taken = (flags & 2048u) != 0; break;
    case 1: taken = (flags & 1u) != 0; break;
    case 2: taken = (flags & 64u) != 0; break;
    case 3: taken = (flags & (1u | 64u)) != 0; break;
    case 4: taken = (flags & 128u) != 0; break;
    case 5: taken = (flags & 4u) != 0; break;
    case 6: taken = signed_less; break;
    default: taken = signed_less || (flags & 64u) != 0; break;
    }
    return taken != (int)(code & 1u);
}

#endif
