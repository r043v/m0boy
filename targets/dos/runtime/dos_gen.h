#ifndef M0BOY_DOS_GEN_H
#define M0BOY_DOS_GEN_H

/* Helpers shared by the generated DOS C regions (src/dos_gen.c) and the
 * dispatcher in the generated host.  The guest is the flat 32-bit 386 of
 * dos_x86.h; only the decoded subset is translated, everything else goes
 * back to dos_x86_execute. */
#include <string.h>
#include "dos_services.h"
#include "dos_x86.h"

#ifdef DOS_GEN_NATIVE
#if defined(__GNUC__)
#define DOS_GEN_INLINE inline __attribute__((always_inline))
#else
#define DOS_GEN_INLINE inline
#endif
static DOS_GEN_INLINE uint8_t dos_gen_rd8(const DosX86Bus *bus, uint32_t linear) {
    if (bus->direct && linear < bus->direct_size)
        return bus->direct[linear];
    return bus->read ? bus->read(bus->context, linear) : 0;
}

static DOS_GEN_INLINE void dos_gen_wr8(const DosX86Bus *bus, uint32_t linear, uint8_t value) {
    if (bus->direct && linear < bus->direct_size)
        bus->direct[linear] = value;
    else if (bus->write)
        bus->write(bus->context, linear, value);
}

static DOS_GEN_INLINE uint32_t dos_gen_rd(const DosX86Bus *bus, uint32_t linear, unsigned width) {
    uint32_t value = 0;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    /* wholly in flat memory: one host access */
    if (bus->direct && linear < bus->direct_size && bus->direct_size - linear >= width) {
        memcpy(&value, bus->direct + linear, width);
        return value;
    }
#endif
    for (unsigned i = 0; i < width; ++i)
        value |= (uint32_t)dos_gen_rd8(bus, linear + i) << (8 * i);
    return value;
}

static DOS_GEN_INLINE void dos_gen_wr(const DosX86Bus *bus, uint32_t linear, unsigned width, uint32_t value) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if (bus->direct && linear < bus->direct_size && bus->direct_size - linear >= width) {
        memcpy(bus->direct + linear, &value, width);
        return;
    }
#endif
    for (unsigned i = 0; i < width; ++i)
        dos_gen_wr8(bus, linear + i, (uint8_t)(value >> (8 * i)));
}

static DOS_GEN_INLINE uint32_t dos_gen_seg_linear(const DosX86 *cpu, unsigned seg, uint32_t offset) {
    return cpu->seg[seg].base + offset;
}

/* Whether a byte string at a guest linear address still matches the bytes
 * the region was translated from. */
static DOS_GEN_INLINE int dos_gen_bytes_match(const DosX86Bus *bus, uint32_t linear,
                                      const uint8_t *bytes, unsigned count) {
    for (unsigned i = 0; i < count; ++i)
        if (dos_gen_rd8(bus, linear + i) != bytes[i]) return 0;
    return 1;
}


/* The interpreter's alu() semantics for 8/16/32-bit operands, updating the
 * arithmetic flags in *eflags exactly as dos_x86.c does. */
static DOS_GEN_INLINE uint32_t dos_gen_alu(uint32_t *eflags, unsigned op, unsigned width,
                                   uint32_t a, uint32_t b)
{
    const uint32_t mask = width == 4 ? 0xffffffffu : width == 2 ? 0xffffu : 0xffu;
    const uint32_t sign = (mask >> 1) + 1u;
    uint32_t carry = *eflags & 1u;
    uint32_t flags = *eflags & ~(1u | 4u | 64u | 128u | 2048u);
    uint32_t result;
    a &= mask;
    b &= mask;
    switch (op) {
    case 1: result = a | b; break;
    case 4: result = a & b; break;
    case 6: result = a ^ b; break;
    default: {
        const int subtract = op >= 5u || op == 3u;
        if (op != 2u && op != 3u) carry = 0;
        const uint64_t rhs = (uint64_t)b + carry;
        result = subtract ? (uint32_t)(a - rhs) : (uint32_t)(a + rhs);
        flags &= ~16u;
        if (subtract ? a < rhs : (uint64_t)a + rhs > mask) flags |= 1u;
        if ((a ^ b ^ result) & 16u) flags |= 16u;
        const uint32_t overflow = (a ^ result) & (subtract ? (a ^ b) : ~(a ^ b));
        if (overflow & sign) flags |= 2048u;
        break;
    }
    }
    result &= mask;
    if (!result) flags |= 64u;
    if (result & sign) flags |= 128u;
#if defined(__GNUC__)
    if (!__builtin_parity(result & 255u)) flags |= 4u;
#else
    unsigned parity = result & 255u;
    parity ^= parity >> 4;
    parity ^= parity >> 2;
    parity ^= parity >> 1;
    if (!(parity & 1u)) flags |= 4u;
#endif
    *eflags = flags;
    return result;
}

static DOS_GEN_INLINE int dos_gen_cond(uint32_t flags, unsigned code)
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
    return taken != ((code & 1u) != 0);
}

static DOS_GEN_INLINE int dos_gen_mem_ok(const DosX86 *cpu, unsigned seg, uint32_t offset, unsigned width)
{
    const DosX86Segment *s = &cpu->seg[seg];
    if ((cpu->cr0 & 1u) && !(s->selector & 0xfffcu)) return 0;
    if (width && (offset > s->limit || s->limit - offset < width - 1u)) return 0;
    return 1;
}


static DOS_GEN_INLINE uint32_t dos_gen_sext(uint32_t value, unsigned width)
{
    const unsigned bits = width * 8u;
    const uint32_t mask = bits == 32u ? 0xffffffffu : ((1u << bits) - 1u);
    const uint32_t sign = 1u << (bits - 1u);
    value &= mask;
    return bits == 32u ? value : (value ^ sign) - sign;
}

/* The interpreter's shift() semantics, including its flag rules. */
static DOS_GEN_INLINE uint32_t dos_gen_shift(uint32_t *eflags, unsigned op, unsigned width,
                                             uint32_t value, unsigned count)
{
    const unsigned bits = width * 8u;
    const uint32_t mask = width == 4u ? 0xffffffffu : width == 2u ? 0xffffu : 0xffu;
    const uint32_t sign = (mask >> 1) + 1u;
    count &= 31u;
    if (op < 4u) count %= bits + (op >= 2u);
    if (!count) return value & mask;
    uint32_t carry = *eflags & 1u;
    const uint32_t original = value & mask;
    value = original;
    for (unsigned i = 0; i < count; ++i) {
        if (op == 0u || op == 2u || op == 4u || op == 6u) {
            const unsigned next_carry = !!(value & sign);
            const unsigned low = op == 0u ? next_carry : op == 2u ? carry : 0u;
            value = ((value << 1) | low) & mask;
            carry = next_carry;
        } else {
            const unsigned next_carry = value & 1u;
            const unsigned high = op == 1u ? next_carry : op == 3u ? carry :
                                  op == 7u ? !!(value & sign) : 0u;
            value = (value >> 1) | (high ? sign : 0u);
            carry = next_carry;
        }
    }
    const uint32_t old_flags = *eflags;
    if (op >= 4u) (void)dos_gen_alu(eflags, 1u, width, value, 0u);
    *eflags = (*eflags & ~(1u | 2048u)) | carry | (old_flags & 2048u);
    if (count == 1u) {
        int overflow;
        switch (op) {
        case 1u: case 3u: overflow = !!((value ^ (value << 1)) & sign); break;
        case 5u: overflow = original & sign; break;
        case 7u: overflow = 0; break;
        default: overflow = !!(value & sign) != !!carry; break;
        }
        *eflags = (*eflags & ~2048u) | (overflow ? 2048u : 0u);
    }
    return value & mask;
}

/* MUL / IMUL from the interpreter: one input in AL/AX/EAX, the other in the
 * operand; returns the low and high halves and sets CF/OF only. */
static DOS_GEN_INLINE void dos_gen_mul(uint32_t *eflags, unsigned width, uint32_t a,
                                       uint32_t value, int sign, uint32_t *lo, uint32_t *hi)
{
    const unsigned bits = width * 8u;
    const uint32_t mask = width == 4u ? 0xffffffffu : width == 2u ? 0xffffu : 0xffu;
    a &= mask;
    value &= mask;
    uint64_t product = sign ? (uint64_t)((int64_t)(int32_t)dos_gen_sext(a, width) *
                                         (int64_t)(int32_t)dos_gen_sext(value, width))
                            : (uint64_t)a * value;
    *lo = (uint32_t)product & mask;
    *hi = (uint32_t)(product >> bits) & mask;
    const int overflow = sign ? *hi != ((*lo & (1u << (bits - 1u))) ? mask : 0u) : *hi != 0u;
    *eflags = (*eflags & ~(1u | 2048u)) | (overflow ? (1u | 2048u) : 0u);
}

/* The two/three-operand IMUL form: product of two width-byte operands. */
static DOS_GEN_INLINE uint32_t dos_gen_imul_r(uint32_t *eflags, unsigned width, uint32_t a, uint32_t b)
{
    const unsigned bits = width * 8u;
    const uint32_t mask = width == 4u ? 0xffffffffu : width == 2u ? 0xffffu : 0xffu;
    const int64_t product = (int64_t)(int32_t)dos_gen_sext(a, width) *
                            (int64_t)(int32_t)dos_gen_sext(b, width);
    const uint32_t low = (uint32_t)product & mask;
    const int overflow = product != (int32_t)dos_gen_sext(low, width);
    *eflags = (*eflags & ~(1u | 2048u)) | (overflow ? (1u | 2048u) : 0u);
    return low;
}

/* DIV / IDIV: validates the quotient before any state is committed. */
static DOS_GEN_INLINE int dos_gen_div(unsigned width, uint32_t eax, uint32_t edx, uint32_t value,
                                      int sign, uint32_t *quotient, uint32_t *remainder)
{
    const unsigned bits = width * 8u;
    const uint32_t mask = width == 4u ? 0xffffffffu : width == 2u ? 0xffffu : 0xffu;
    value &= mask;
    if (!value) return 0;
    const uint64_t numerator = width == 1u ? (uint64_t)(eax & 0xffffu) :
        (((uint64_t)(edx & mask) << bits) | (uint64_t)(eax & mask));
    if (!sign) {
        const uint64_t q = numerator / value;
        if (q > mask) return 0;
        *quotient = (uint32_t)q;
        *remainder = (uint32_t)(numerator % value);
    } else {
        const uint64_t signbit = UINT64_C(1) << (bits * 2u - 1u);
        const int64_t a = (int64_t)((numerator ^ signbit) - signbit);
        const int64_t b = (int32_t)dos_gen_sext(value, width);
        if (b == 0 || (a == (-INT64_C(9223372036854775807) - 1) && b == -1)) return 0;
        const int64_t q = a / b;
        const int64_t bound = INT64_C(1) << (bits - 1u);
        if (q < -bound || q >= bound) return 0;
        *quotient = (uint32_t)q;
        *remainder = (uint32_t)(a % b);
    }
    return 1;
}

/* After an instruction's effect and new EIP: the interpreter's commit tail
 * (the clock sees the incremented tick count and the new EIP).  The DOS
 * services' clock and ports only read ticks and memory; registers stay in
 * the region's locals until it exits. */
static DOS_GEN_INLINE void dos_gen_after(DosX86 *cpu, const DosX86Bus *bus, uint32_t eip)
{
    const uint32_t ticks = ++cpu->ticks;
    /* dos_services_clock returns at once outside its chunk boundary; keeping
     * the same guard here is exact for the DOS runtime's clock. */
    if ((ticks & (DOS_AUDIO_CHUNK_STEPS - 1u)) == 0 && bus->clock) {
        cpu->eip = eip;
        bus->clock(bus, cpu);
    }
}

/* INT imm8 as the interpreter commits it: the services work on a copy, which
 * stands only when they answer; then the tick and the clock.  cpu holds the
 * registers and the EIP after the instruction. */
static DOS_GEN_INLINE int dos_gen_int(DosX86 *cpu, const DosX86Bus *bus, uint8_t vector)
{
    DosX86 next = *cpu;
    if (!bus->interrupt || !bus->interrupt(bus, &next, vector)) return 0;
    ++next.ticks;
    *cpu = next;
    if (bus->clock) bus->clock(bus, cpu);
    return 1;
}
#endif
#endif
