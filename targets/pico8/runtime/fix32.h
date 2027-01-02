/* PICO-8 numbers: signed 16.16 fixed point in 32 bits, from -32768 to
 * 32767.99998. Addition, subtraction, negation and multiplication wrap;
 * division saturates. Wrapping goes through unsigned so that no operation is
 * undefined in C. */
#ifndef FIX32_H
#define FIX32_H

#include <stdint.h>
#include <math.h>

typedef int32_t fix32_t;

#define FIX32_ZERO ((fix32_t)0)
#define FIX32_ONE  ((fix32_t)0x00010000)
#define FIX32_MAX  INT32_MAX        /* 0x7fff.ffff */
#define FIX32_MIN  (-INT32_MAX)     /* 0x8000.0001, the negative saturation */

static inline fix32_t fix32_from_int(int x) { return (fix32_t)((uint32_t)x << 16); }
static inline int fix32_to_int(fix32_t x) { return x >> 16; } /* towards -inf */
static inline double fix32_to_double(fix32_t x) { return x / 65536.0; }

/* Truncates towards zero and keeps the low 32 bits; not a number and values
 * beyond 64 bits give 0. */
static inline fix32_t fix32_from_double(double d)
{
    const double scaled = d * 65536.0;
    return scaled > -0x1p63 && scaled < 0x1p63 ? (fix32_t)(uint32_t)(int64_t)scaled : 0;
}

static inline fix32_t fix32_add(fix32_t a, fix32_t b) { return (fix32_t)((uint32_t)a + (uint32_t)b); }
static inline fix32_t fix32_sub(fix32_t a, fix32_t b) { return (fix32_t)((uint32_t)a - (uint32_t)b); }
static inline fix32_t fix32_neg(fix32_t a) { return (fix32_t)(0u - (uint32_t)a); }
static inline fix32_t fix32_mul(fix32_t a, fix32_t b) { return (fix32_t)(((int64_t)a * b) >> 16); }

/* A quotient out of range, and any division by zero, saturates with the sign of
 * the operands. Dividing by one keeps 0x8000. */
static inline fix32_t fix32_div(fix32_t a, fix32_t b)
{
    if (b == FIX32_ONE) return a;
    if (b != 0) {
        const int64_t q = ((int64_t)a * FIX32_ONE) / b;
        if (q >= -(int64_t)INT32_MAX && q <= INT32_MAX) return (fix32_t)q;
    }
    return (a ^ b) < 0 ? FIX32_MIN : FIX32_MAX;
}

/* Never negative for a divisor other than 0x8000; x % 0 is 0. */
static inline fix32_t fix32_mod(fix32_t a, fix32_t b)
{
    if (b == 0) return 0;
    const fix32_t m = b < 0 ? fix32_neg(b) : b;
    const fix32_t r = m == -1 ? 0 : a % m;
    return r < 0 ? fix32_add(r, m) : r;
}

static inline fix32_t fix32_flr(fix32_t x) { return (fix32_t)((uint32_t)x & 0xffff0000u); }
static inline fix32_t fix32_ceil(fix32_t x) { return fix32_neg(fix32_flr(fix32_neg(x))); }
static inline fix32_t fix32_idiv(fix32_t a, fix32_t b) { return fix32_flr(fix32_div(a, b)); }

static inline fix32_t fix32_band(fix32_t a, fix32_t b) { return a & b; }
static inline fix32_t fix32_bor(fix32_t a, fix32_t b) { return a | b; }
static inline fix32_t fix32_bxor(fix32_t a, fix32_t b) { return a ^ b; }
static inline fix32_t fix32_bnot(fix32_t a) { return ~a; }

/* Shifts: a negative count shifts the other way. Beyond 31 bits nothing is
 * left, except the sign for the arithmetic shift. */
static inline uint32_t fix32_left(uint32_t x, int n) { return n < 32 ? x << n : 0; }
static inline uint32_t fix32_right(uint32_t x, int n) { return n < 32 ? x >> n : 0; }

static inline fix32_t fix32_shl(fix32_t x, int n)
{
    return (fix32_t)(n < 0 ? fix32_right((uint32_t)x, -n) : fix32_left((uint32_t)x, n));
}

static inline fix32_t fix32_lshr(fix32_t x, int n)
{
    return (fix32_t)(n < 0 ? fix32_left((uint32_t)x, -n) : fix32_right((uint32_t)x, n));
}

static inline fix32_t fix32_shr(fix32_t x, int n)
{
    if (n < 0) return fix32_shl(x, -n);
    return x >> (n < 31 ? n : 31);
}

/* Rotations take the count modulo 32. */
static inline fix32_t fix32_rotl(fix32_t x, int n)
{
    const unsigned u = (uint32_t)x;
    return (fix32_t)((u << (n & 31)) | (u >> (-(unsigned)n & 31)));
}

static inline fix32_t fix32_rotr(fix32_t x, int n) { return fix32_rotl(x, (int)(-(unsigned)n & 31)); }

/* abs(0x8000) is 0x7fff.ffff; sgn(0) is 1. */
static inline fix32_t fix32_abs(fix32_t a)
{
    return a >= 0 ? a : a == INT32_MIN ? FIX32_MAX : -a;
}

static inline fix32_t fix32_sgn(fix32_t x) { return x < 0 ? -FIX32_ONE : FIX32_ONE; }
static inline fix32_t fix32_min(fix32_t a, fix32_t b) { return a < b ? a : b; }
static inline fix32_t fix32_max(fix32_t a, fix32_t b) { return a > b ? a : b; }

static inline fix32_t fix32_mid(fix32_t a, fix32_t b, fix32_t c)
{
    return fix32_max(fix32_min(a, b), fix32_min(fix32_max(a, b), c));
}

static inline fix32_t fix32_pow(fix32_t x, fix32_t y)
{
    return fix32_from_double(pow(fix32_to_double(x), fix32_to_double(y)));
}

#endif
