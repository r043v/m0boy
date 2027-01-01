#include "dos_x86.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

_Static_assert(sizeof(float) == 4 && sizeof(double) == 8,
               "The DOS x87 bridge needs IEEE-754 binary32 and binary64 storage");

typedef struct {
    DosX86 *cpu;
    const DosX86Bus *bus;
    uint32_t addresses[32];
    uint8_t values[32];
    unsigned writes;
    unsigned length;
    bool fault;
    bool x87; /* the working copy holds the x87 registers */
} Decode;

enum { CPU_HEAD = offsetof(DosX86, x87_registers) };

/* Copied twice per instruction: 16 bytes at a time, in place.  A plain memcpy
 * of this size becomes a libc call or a slow REP MOVS. */
static inline void copy_head(DosX86 *to, const DosX86 *from) {
#if defined(__GNUC__)
    typedef uint8_t Chunk __attribute__((vector_size(16), aligned(1), may_alias));
    uint8_t *t = (uint8_t *)to;
    const uint8_t *f = (const uint8_t *)from;
#pragma GCC unroll 16
    for (unsigned i = 0; i + 16 <= CPU_HEAD; i += 16) *(Chunk *)(t + i) = *(const Chunk *)(f + i);
    *(Chunk *)(t + CPU_HEAD - 16) = *(const Chunk *)(f + CPU_HEAD - 16);
#else
    memcpy(to, from, CPU_HEAD);
#endif
}

/* addresses[] and values[] stay uninitialized: only the first `writes` count. */
static inline void decode_begin(Decode *d, DosX86 *cpu, const DosX86Bus *bus) {
    d->cpu = cpu;
    d->bus = bus;
    d->writes = 0;
    d->length = 0;
    d->fault = false;
    d->x87 = false;
}

static void x87_reset(DosX86 *cpu) {
    cpu->x87_control = 0x037f;
    cpu->x87_status = 0;
    cpu->x87_tags = 0xffff;
}

static DosX86Segment real_segment(uint16_t selector) {
    return (DosX86Segment){ selector, (uint32_t)selector << 4, 0xffff, false };
}

void dos_x86_init(DosX86 *cpu, uint16_t cs, uint16_t ip, uint16_t ss,
                  uint16_t sp, uint16_t psp) {
    *cpu = (DosX86){0};
    for (unsigned i = 0; i < 6; ++i) cpu->seg[i] = real_segment(0);
    cpu->seg[X86_CS] = real_segment(cs);
    cpu->seg[X86_SS] = real_segment(ss);
    cpu->seg[X86_DS] = cpu->seg[X86_ES] = real_segment(psp);
    cpu->reg[X86_ESP] = sp;
    cpu->eip = ip;
    cpu->eflags = 0x202;
    cpu->cr0 = 0x10;
    x87_reset(cpu);
}

void dos_x86_init_flat(DosX86 *cpu, uint32_t entry, uint32_t stack) {
    dos_x86_init(cpu, 0, 0, 0, 0, 0);
    for (unsigned i = 0; i < 6; ++i)
        cpu->seg[i] = (DosX86Segment){ i == X86_CS ? 8 : 16, 0, UINT32_MAX, true };
    cpu->cr0 |= 1;
    cpu->eip = entry;
    cpu->reg[X86_ESP] = stack;
}

static inline uint32_t little_endian(const uint8_t *p, unsigned bytes) {
    uint32_t value = p[0];
    if (bytes > 1) value |= (uint32_t)p[1] << 8;
    if (bytes > 2) value |= (uint32_t)p[2] << 16;
    if (bytes > 3) value |= (uint32_t)p[3] << 24;
    return value;
}

/* A PC gets one copy of the decoder per opcode, with the operand access inlined. */
#if (defined(__x86_64__) || defined(__aarch64__)) && defined(__GNUC__)
#define DOS_WIDE_DECODE 1
#define DOS_INLINE inline __attribute__((always_inline))
#else
#define DOS_WIDE_DECODE 0
#define DOS_INLINE
#endif

static DOS_INLINE uint32_t load(Decode *d, uint32_t linear, unsigned bytes) {
    const DosX86Bus *bus = d->bus;
    if (bus->direct && linear < bus->direct_size && bus->direct_size - linear >= bytes)
        return little_endian(bus->direct + linear, bytes);
    uint32_t value = 0;
    for (unsigned i = 0; i < bytes; ++i)
        value |= (uint32_t)d->bus->read(d->bus->context, linear + i) << (8 * i);
    return value;
}

static DOS_INLINE uint32_t fetch(Decode *d, unsigned bytes) {
    DosX86 *cpu = d->cpu;
    const DosX86Segment *code = &cpu->seg[X86_CS];
    uint32_t value = 0;
    const DosX86Bus *bus = d->bus;
    const uint32_t at = code->base + cpu->eip;
    /* 32-bit code wholly inside the limit and the direct RAM: one access */
    if (bus->direct && code->default32 && d->length + bytes <= 15 && cpu->eip <= code->limit &&
        code->limit - cpu->eip >= bytes - 1 && at < bus->direct_size && bus->direct_size - at >= bytes) {
        d->length += bytes;
        cpu->eip += bytes;
        return little_endian(bus->direct + at, bytes);
    }
    for (unsigned i = 0; i < bytes; ++i) {
        if (d->length == 15 || cpu->eip > code->limit) {
            d->fault = true;
            return 0;
        }
        ++d->length;
        DosX86Read read = d->bus->fetch ? d->bus->fetch : d->bus->read;
        value |= (uint32_t)read(d->bus->context, code->base + cpu->eip) << (8 * i);
        ++cpu->eip;
        if (!code->default32 && !(cpu->cr0 & 1)) cpu->eip &= 0xffff;
    }
    return value;
}

static void set_reg(DosX86 *cpu, unsigned reg, uint32_t value, bool wide) {
    if (wide) cpu->reg[reg] = value;
    else cpu->reg[reg] = (cpu->reg[reg] & 0xffff0000) | (value & 0xffff);
}

typedef struct {
    unsigned reg, segment;
    uint32_t linear, offset;
    bool memory;
} Operand;

static uint32_t sign_extend(uint32_t value, unsigned width) {
    uint32_t sign = 1u << (width * 8 - 1);
    return (value ^ sign) - sign;
}

static uint32_t width_mask(unsigned width) {
    return UINT32_MAX >> (32 - width * 8);
}

static uint32_t read_reg(const DosX86 *cpu, unsigned reg, unsigned width) {
    if (width == 1 && reg >= 4) return (cpu->reg[reg - 4] >> 8) & 255;
    return cpu->reg[reg] & width_mask(width);
}

static void write_reg(DosX86 *cpu, unsigned reg, unsigned width, uint32_t value) {
    if (width == 1) {
        unsigned shift = reg >= 4 ? 8 : 0;
        reg &= 3;
        cpu->reg[reg] = (cpu->reg[reg] & ~(255u << shift)) | ((value & 255) << shift);
    } else set_reg(cpu, reg, value, width == 4);
}

static Operand memory(Decode *d, uint32_t offset, unsigned segment, unsigned width) {
    const DosX86Segment *seg = &d->cpu->seg[segment];
    if (width && (((d->cpu->cr0 & 1) && !(seg->selector & 0xfffc)) || offset > seg->limit || seg->limit - offset < width - 1)) d->fault = true;
    return (Operand){ .linear = seg->base + offset, .offset = offset, .segment = segment, .memory = true };
}

static DOS_INLINE Operand decode_rm(Decode *d, unsigned modrm, bool address32,
                         unsigned segment, unsigned width) {
    unsigned mod = modrm >> 6, rm = modrm & 7;
    if (mod == 3) return (Operand){ .reg = rm };
    unsigned default_segment = X86_DS;
    const uint32_t *r = d->cpu->reg;
    uint32_t offset = 0;
    if (address32) {
        unsigned base = rm;
        if (rm == 4) {
            unsigned sib = fetch(d, 1);
            unsigned index = (sib >> 3) & 7;
            base = sib & 7;
            if (index != X86_ESP) offset = r[index] << (sib >> 6);
        }
        if (!mod && base == X86_EBP) offset += fetch(d, 4);
        else {
            offset += r[base];
            if (base == X86_EBP || base == X86_ESP) default_segment = X86_SS;
        }
    } else {
        static const uint8_t bases[] = { X86_EBX, X86_EBX, X86_EBP, X86_EBP,
                                        X86_ESI, X86_EDI, X86_EBP, X86_EBX };
        if (!mod && rm == 6) offset = fetch(d, 2);
        else {
            offset = r[bases[rm]];
            if (rm < 4) offset += r[X86_ESI + (rm & 1)];
            if (bases[rm] == X86_EBP) default_segment = X86_SS;
        }
    }
    if (mod == 1) offset += sign_extend(fetch(d, 1), 1);
    if (mod == 2) offset += fetch(d, address32 ? 4 : 2);
    if (!address32) offset &= 0xffff;
    return memory(d, offset, segment < 6 ? segment : default_segment, width);
}

static DOS_INLINE uint32_t get(Decode *d, Operand operand, unsigned width) {
    if (d->fault) return 0;
    return operand.memory ? load(d, operand.linear, width) : read_reg(d->cpu, operand.reg, width);
}

static DOS_INLINE void put(Decode *d, Operand operand, unsigned width, uint32_t value) {
    if (!operand.memory) {
        write_reg(d->cpu, operand.reg, width, value);
        return;
    }
    for (unsigned i = 0; i < width; ++i) {
        d->addresses[d->writes] = operand.linear + i;
        d->values[d->writes++] = value >> (i * 8);
    }
}

enum { CF = 1, PF = 4, AF = 16, ZF = 64, SF = 128, OF = 2048 };
enum { ADD, OR, ADC, SBB, AND, SUB, XOR, CMP };

static DOS_INLINE uint32_t alu(DosX86 *cpu, unsigned op, unsigned width, uint32_t a, uint32_t b) {
    uint32_t mask = width_mask(width), sign = (mask >> 1) + 1;
    uint32_t carry = cpu->eflags & CF;
    uint32_t flags = cpu->eflags & ~(CF | PF | ZF | SF | OF);
    uint32_t result;
    switch (op) {
    case OR: result = a | b; break;
    case AND: result = a & b; break;
    case XOR: result = a ^ b; break;
    default: {
        bool subtract = op >= SUB || op == SBB;
        if (op != ADC && op != SBB) carry = 0;
        uint64_t rhs = (uint64_t)b + carry;
        result = subtract ? a - rhs : a + rhs;
        flags &= ~AF;
        if (subtract ? a < rhs : a + rhs > mask) flags |= CF;
        if ((a ^ b ^ result) & AF) flags |= AF;
        uint32_t overflow = (a ^ result) & (subtract ? a ^ b : ~(a ^ b));
        if (overflow & sign) flags |= OF;
        break;
    }
    }
    result &= mask;
    if (!result) flags |= ZF;
    if (result & sign) flags |= SF;
    unsigned parity = result & 255;
    parity ^= parity >> 4;
    parity ^= parity >> 2;
    parity ^= parity >> 1;
    if (!(parity & 1)) flags |= PF;
    cpu->eflags = flags;
    return result;
}

static bool condition(uint32_t flags, unsigned code) {
    bool signed_less = !!(flags & SF) != !!(flags & OF);
    bool taken;
    switch (code >> 1) {
    case 0: taken = flags & OF; break;
    case 1: taken = flags & CF; break;
    case 2: taken = flags & ZF; break;
    case 3: taken = flags & (CF | ZF); break;
    case 4: taken = flags & SF; break;
    case 5: taken = flags & PF; break;
    case 6: taken = signed_less; break;
    default: taken = signed_less || (flags & ZF); break;
    }
    return taken != !!(code & 1);
}

static void jump(Decode *d, uint32_t offset, bool wide) {
    if (!wide) offset &= 0xffff;
    if (offset > d->cpu->seg[X86_CS].limit) d->fault = true;
    d->cpu->eip = offset;
}

static uint32_t pop(Decode *d, unsigned width) {
    DosX86 *cpu = d->cpu;
    unsigned sp_width = cpu->seg[X86_SS].default32 ? 4 : 2;
    uint32_t sp = read_reg(cpu, X86_ESP, sp_width);
    uint32_t value = get(d, memory(d, sp, X86_SS, width), width);
    write_reg(cpu, X86_ESP, sp_width, sp + width);
    return value;
}

static void push(Decode *d, unsigned width, uint32_t value) {
    DosX86 *cpu = d->cpu;
    unsigned sp_width = cpu->seg[X86_SS].default32 ? 4 : 2;
    uint32_t sp = (read_reg(cpu, X86_ESP, sp_width) - width) & width_mask(sp_width);
    put(d, memory(d, sp, X86_SS, width), width, value);
    write_reg(cpu, X86_ESP, sp_width, sp);
}

static DosX86Result segment_load(Decode *d, unsigned reg, uint16_t selector) {
    DosX86 *cpu = d->cpu;
    DosX86Segment seg = real_segment(selector);
    if (cpu->cr0 & 1) {
        bool local = selector & 4;
        unsigned index = selector & 0xfff8;
        unsigned limit = local ? cpu->ldtr_limit : cpu->gdtr_limit;
        uint32_t base = local ? cpu->ldtr_base : cpu->gdtr_base;
        if (!(selector & 0xfffc)) {
            if (reg == X86_CS || reg == X86_SS) return DOS_X86_SEGMENT_FAULT;
            cpu->seg[reg] = (DosX86Segment){ .selector = selector };
            return DOS_X86_OK;
        }
        if (index + 7 > limit) return DOS_X86_SEGMENT_FAULT;
        uint32_t lo = load(d, base + index, 4), hi = load(d, base + index + 4, 4);
        unsigned access = (hi >> 8) & 255;
        if ((access & 0x90) != 0x90) return DOS_X86_SEGMENT_FAULT;
        bool code = access & 8, readable_or_writable = access & 2;
        if (reg == X86_CS ? !code :
            reg == X86_SS ? code || !readable_or_writable : code && !readable_or_writable)
            return DOS_X86_SEGMENT_FAULT;
        if (!code && (access & 4)) return DOS_X86_UNSUPPORTED; // Expand-down data.
        seg.base = (lo >> 16) | ((hi & 0xff) << 16) | (hi & 0xff000000);
        seg.limit = (lo & 0xffff) | (hi & 0x000f0000);
        if (hi & 0x00800000) seg.limit = (seg.limit << 12) | 0xfff;
        seg.default32 = (hi & 0x00400000) != 0;
    }
    cpu->seg[reg] = seg;
    return DOS_X86_OK;
}

DosX86Result dos_x86_load_segment(DosX86 *cpu, const DosX86Bus *bus, unsigned reg, uint16_t selector) {
    if (reg >= 6) return DOS_X86_UNSUPPORTED;
    Decode d;
    decode_begin(&d, cpu, bus);
    return segment_load(&d, reg, selector);
}

static DosX86Result far_jump(Decode *d, uint16_t selector, uint32_t offset) {
    DosX86Result result = segment_load(d, X86_CS, selector);
    if (result != DOS_X86_OK) return result;
    jump(d, offset, true);
    return DOS_X86_OK;
}

static DosX86Result far_call(Decode *d, unsigned width, uint16_t selector, uint32_t offset) {
    push(d, width, d->cpu->seg[X86_CS].selector);
    push(d, width, d->cpu->eip);
    return far_jump(d, selector, offset);
}

/* offset:selector stored at a memory operand. */
static uint16_t far_pointer(Decode *d, Operand rm, unsigned width, bool address32, uint32_t *offset) {
    *offset = get(d, rm, width);
    uint32_t next = (rm.offset + width) & width_mask(address32 ? 4 : 2);
    return (uint16_t)get(d, memory(d, next, rm.segment, 2), 2);
}

/* DAA, DAS, AAA, AAS as specified by the Intel manual. */
static void decimal_adjust(DosX86 *cpu, unsigned op) {
    unsigned al = read_reg(cpu, X86_EAX, 1), ah = read_reg(cpu, 4, 1);
    const unsigned old = al;
    const bool carry = cpu->eflags & CF, low = (al & 15) > 9 || (cpu->eflags & AF);
    bool cf = false;
    if (op == 0x27 || op == 0x2f) {
        const bool high = old > 0x99 || carry;
        const bool add = op == 0x27;
        if (low) {
            cf = carry || (add ? al > 0xf9 : al < 6);
            al = (add ? al + 6 : al - 6) & 255;
        }
        if (high) { al = (add ? al + 0x60 : al - 0x60) & 255; cf = true; }
        else if (add) cf = false;
        write_reg(cpu, X86_EAX, 1, alu(cpu, OR, 1, al, 0));
    } else {
        if (low) {
            unsigned ax = (al | ah << 8);
            ax = op == 0x37 ? ax + 0x106 : ax - 0x106;
            al = ax & 255;
            write_reg(cpu, 4, 1, (ax >> 8) & 255);
            cf = true;
        }
        write_reg(cpu, X86_EAX, 1, alu(cpu, OR, 1, al & 15, 0));
    }
    cpu->eflags = (cpu->eflags & ~(CF | AF)) | (cf ? CF : 0) | (low ? AF : 0);
}

static void commit(Decode *d, DosX86 *cpu) {
    const DosX86Bus *bus = d->bus;
    for (unsigned i = 0; i < d->writes; ++i) {
        const uint32_t at = d->addresses[i];
        if (bus->direct && at < bus->direct_size) bus->direct[at] = d->values[i];
        else bus->write(bus->context, at, d->values[i]);
    }
    copy_head(cpu, d->cpu);
    if (d->x87) memcpy(cpu->x87_registers, d->cpu->x87_registers, sizeof cpu->x87_registers);
}

DosX86Result dos_x86_irq(DosX86 *cpu, const DosX86Bus *bus, uint16_t selector, uint32_t offset) {
    if (!bus->write || !(cpu->eflags & 0x200) || cpu->halted) return DOS_X86_UNSUPPORTED;
    DosX86 next;
    copy_head(&next, cpu);
    Decode d;
    decode_begin(&d, &next, bus);
    unsigned width = next.seg[X86_CS].default32 ? 4 : 2;
    push(&d, width, next.eflags);
    push(&d, width, next.seg[X86_CS].selector);
    push(&d, width, next.eip);
    DosX86Result result = far_jump(&d, selector, offset);
    if (d.fault) return DOS_X86_SEGMENT_FAULT;
    if (result != DOS_X86_OK) return result;
    next.repeated = false;
    next.eflags &= ~0x300u;
    commit(&d, cpu);
    return DOS_X86_OK;
}

static uint32_t shift(DosX86 *cpu, unsigned op, unsigned width, uint32_t value, unsigned count) {
    unsigned bits = width * 8;
    uint32_t mask = width_mask(width), sign = (mask >> 1) + 1;
    count &= 31;
    if (op < 4) count %= bits + (op >= 2);
    if (!count) return value;
    unsigned carry = cpu->eflags & CF;
    uint32_t original = value;
    for (unsigned i = 0; i < count; ++i) {
        if (op == 0 || op == 2 || op == 4 || op == 6) {
            unsigned next_carry = !!(value & sign);
            unsigned low = op == 0 ? next_carry : op == 2 ? carry : 0;
            value = ((value << 1) | low) & mask;
            carry = next_carry;
        } else {
            unsigned next_carry = value & 1;
            unsigned high = op == 1 ? next_carry : op == 3 ? carry : op == 7 ? !!(value & sign) : 0;
            value = (value >> 1) | (high ? sign : 0);
            carry = next_carry;
        }
    }
    uint32_t old_flags = cpu->eflags;
    if (op >= 4) alu(cpu, OR, width, value, 0);
    cpu->eflags = (cpu->eflags & ~(CF | OF)) | carry | (old_flags & OF);
    if (count == 1) {
        bool overflow;
        switch (op) {
        case 1: case 3: overflow = !!((value ^ (value << 1)) & sign); break;
        case 5: overflow = original & sign; break;
        case 7: overflow = false; break;
        default: overflow = !!(value & sign) != !!carry; break;
        }
        cpu->eflags = (cpu->eflags & ~OF) | (overflow ? OF : 0);
    }
    return value;
}

static void string_step(Decode *d, unsigned op, unsigned width, bool address32,
                        unsigned segment, unsigned repeat, uint32_t start) {
    DosX86 *cpu = d->cpu;
    unsigned index_width = address32 ? 4 : 2;
    uint32_t count = read_reg(cpu, X86_ECX, index_width);
    if (repeat && !count) return;
    uint32_t si = read_reg(cpu, X86_ESI, index_width), di = read_reg(cpu, X86_EDI, index_width);
    uint32_t advance = cpu->eflags & 0x400 ? 0u - width : width;
    bool source = op <= 0xa7 || op == 0xac || op == 0xad;
    bool dest = op != 0xac && op != 0xad;
    uint32_t value = read_reg(cpu, X86_EAX, width);
    if (source) {
        value = get(d, memory(d, si, segment < 6 ? segment : X86_DS, width), width);
        write_reg(cpu, X86_ESI, index_width, si + advance);
    }
    bool compare = op == 0xa6 || op == 0xa7 || op >= 0xae;
    if (dest) {
        Operand at = memory(d, di, X86_ES, width);
        if (compare) alu(cpu, CMP, width, value, get(d, at, width));
        else put(d, at, width, value);
        write_reg(cpu, X86_EDI, index_width, di + advance);
    } else write_reg(cpu, X86_EAX, width, value);
    if (repeat) {
        write_reg(cpu, X86_ECX, index_width, --count);
        if (count && (!compare || !!(cpu->eflags & ZF) == (repeat == 0xf3))) {
            cpu->eip = start;
            cpu->repeated = true;
        }
    }
}

static unsigned x87_top(const DosX86 *cpu) {
    return (cpu->x87_status >> 11) & 7;
}

static unsigned x87_tag(const DosX86 *cpu, unsigned slot) {
    return (cpu->x87_tags >> (slot * 2)) & 3;
}

static void x87_set_tag(DosX86 *cpu, unsigned slot, unsigned tag) {
    cpu->x87_tags = (cpu->x87_tags & ~(3u << (slot * 2))) | (tag << (slot * 2));
}

static void x87_pop(DosX86 *cpu) {
    unsigned top = x87_top(cpu);
    x87_set_tag(cpu, top, 3);
    cpu->x87_status = (cpu->x87_status & ~0x3800u) | (((top + 1) & 7) << 11);
}

static long double x87_number(const uint8_t *value) {
    uint64_t significand = 0;
    for (unsigned i = 0; i < 8; ++i) significand |= (uint64_t)value[i] << (8 * i);
    unsigned exponent = ((value[9] & 127) << 8) | value[8];
    long double number = exponent == 0x7fff ?
        (significand == UINT64_C(0x8000000000000000) ? INFINITY : NAN) :
        ldexpl((long double)significand, (int)(exponent ? exponent : 1) - 16446);
    return value[9] & 0x80 ? -number : number;
}

static void x87_write_number(DosX86 *cpu, unsigned slot, long double number) {
    uint8_t *value = cpu->x87_registers[slot];
    unsigned sign = signbit(number) ? 128 : 0, exponent = 0, tag = 1;
    uint64_t significand = 0;
    if (!isfinite(number)) {
        exponent = 0x7fff;
        significand = isnan(number) ? UINT64_C(0xc000000000000000) : UINT64_C(0x8000000000000000);
        tag = 2;
    } else if (number != 0) {
        int power;
        long double fraction = frexpl(fabsl(number), &power);
        int biased = power + 16382;
        if (biased >= 0x7fff) {
            exponent = 0x7fff;
            significand = UINT64_C(0x8000000000000000);
            tag = 2;
        } else if (biased > 0) {
            exponent = biased;
            significand = (uint64_t)ldexpl(fraction, 64);
            tag = 0;
        } else {
            significand = (uint64_t)ldexpl(fraction, 63 + biased);
            tag = significand ? 2 : 1;
        }
    }
    for (unsigned i = 0; i < 8; ++i) value[i] = significand >> (8 * i);
    value[8] = exponent;
    value[9] = (exponent >> 8) | sign;
    x87_set_tag(cpu, slot, tag);
}

static long double x87_load_float(Decode *d, uint32_t linear, unsigned width) {
    if (width == 4) {
        uint32_t bits = load(d, linear, 4);
        float value;
        memcpy(&value, &bits, sizeof value);
        return value;
    }
    uint64_t bits = load(d, linear, 4) | ((uint64_t)load(d, linear + 4, 4) << 32);
    double value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

static void x87_store_float(Decode *d, Operand mem, unsigned width, long double number) {
    if (width == 4) {
        float value = (float)number;
        uint32_t bits;
        memcpy(&bits, &value, sizeof bits);
        put(d, mem, 4, bits);
    } else {
        double value = (double)number;
        uint64_t bits;
        memcpy(&bits, &value, sizeof bits);
        put(d, mem, 4, bits);
        mem.linear += 4;
        put(d, mem, 4, bits >> 32);
    }
}

static long double x87_round(const DosX86 *cpu, long double value) {
    switch ((cpu->x87_control >> 10) & 3) {
    case 1: return floorl(value);
    case 2: return ceill(value);
    case 3: return truncl(value);
    default: {
        long double lower = floorl(value), fraction = value - lower;
        return fraction > 0.5L || (fraction == 0.5L && fmodl(lower, 2) != 0) ? lower + 1 : lower;
    }
    }
}

static long double x87_load_int(Decode *d, uint32_t linear, unsigned width) {
    if (width <= 4) return (int32_t)sign_extend(load(d, linear, width), width);
    return (int64_t)(load(d, linear, 4) | ((uint64_t)load(d, linear + 4, 4) << 32));
}

static bool x87_store_int(Decode *d, Operand mem, unsigned width, long double value) {
    long double rounded = x87_round(d->cpu, value), bound = ldexpl(1.0L, width * 8 - 1);
    uint64_t bits;
    if (!isfinite(rounded) || rounded >= bound || rounded < -bound) {
        if (!(d->cpu->x87_control & 1)) return false;
        d->cpu->x87_status |= 1;
        bits = UINT64_C(1) << (width * 8 - 1);
    } else bits = (uint64_t)(int64_t)rounded;
    put(d, mem, width == 8 ? 4 : width, bits);
    if (width == 8) { mem.linear += 4; put(d, mem, 4, bits >> 32); }
    return true;
}

static void x87_compare(DosX86 *cpu, long double lhs, long double rhs) {
    cpu->x87_status &= ~0x4700u;
    if (isnan(lhs) || isnan(rhs)) cpu->x87_status |= 0x4501;
    else if (lhs == rhs) cpu->x87_status |= 0x4000;
    else if (lhs < rhs) cpu->x87_status |= 0x100;
}

static bool x87_arithmetic(DosX86 *cpu, unsigned slot, unsigned group,
                           long double lhs, long double rhs) {
    if (group == 2 || group == 3) {
        if ((isnan(lhs) || isnan(rhs)) && !(cpu->x87_control & 1)) return false;
        x87_compare(cpu, lhs, rhs);
        return true;
    }
    long double value;
    if (group == 0) value = lhs + rhs;
    else if (group == 1) value = lhs * rhs;
    else if (group == 4) value = lhs - rhs;
    else if (group == 5) value = rhs - lhs;
    else {
        if (group == 7) { long double swap = lhs; lhs = rhs; rhs = swap; }
        if (rhs == 0 && isfinite(lhs) && lhs != 0) {
            if (!(cpu->x87_control & 4)) return false;
            cpu->x87_status |= 4;
            value = !!signbit(lhs) != !!signbit(rhs) ? -INFINITY : INFINITY;
        } else if (rhs == 0 && lhs == 0) value = NAN;
        else value = lhs / rhs;
    }
    if (isnan(value)) {
        if (!(cpu->x87_control & 1)) return false;
        cpu->x87_status |= 1;
    }
    x87_write_number(cpu, slot, value);
    return true;
}

static DosX86Result x87(Decode *d, unsigned op, bool address32, unsigned segment) {
    DosX86 *cpu = d->cpu;
    unsigned modrm = fetch(d, 1);
    unsigned top = x87_top(cpu), next = (top + 1) & 7;
    uint8_t *st0 = cpu->x87_registers[top], *st1 = cpu->x87_registers[next];
    if (op == 0xdb && modrm == 0xe3) {
        x87_reset(cpu);
        return DOS_X86_OK;
    }
    if (op == 0xd9 && (modrm == 0xee || modrm == 0xe8 || (modrm & 0xf8) == 0xc0)) {
        unsigned slot = (top - 1) & 7;
        if (x87_tag(cpu, slot) != 3) return DOS_X86_UNSUPPORTED;
        cpu->x87_status = (cpu->x87_status & ~0x3a00u) | (slot << 11);
        uint8_t *value = cpu->x87_registers[slot];
        if ((modrm & 0xf8) == 0xc0) {
            unsigned source = (top + (modrm & 7)) & 7;
            unsigned tag = x87_tag(cpu, source);
            if (tag == 3) return DOS_X86_UNSUPPORTED;
            memcpy(value, cpu->x87_registers[source], 10);
            x87_set_tag(cpu, slot, tag);
        } else {
            memset(value, 0, 10);
            x87_set_tag(cpu, slot, modrm == 0xee ? 1 : 0);
            if (modrm == 0xe8) { value[7] = 0x80; value[8] = 0xff; value[9] = 0x3f; }
        }
        return DOS_X86_OK;
    }
    if (op == 0xd9 && modrm == 0xe0 && x87_tag(cpu, top) != 3) {
        st0[9] ^= 0x80;
        cpu->x87_status &= ~0x0200u;
        return DOS_X86_OK;
    }
    if (op == 0xd9 && modrm == 0xf3) {
        if (x87_tag(cpu, top) == 3 || x87_tag(cpu, next) == 3) return DOS_X86_UNSUPPORTED;
        x87_write_number(cpu, next, atan2l(x87_number(st1), x87_number(st0)));
        x87_pop(cpu);
        return DOS_X86_OK;
    }
    if (op == 0xd9 && (modrm == 0xfa || modrm == 0xfc || modrm == 0xfe || modrm == 0xff)) {
        if (x87_tag(cpu, top) == 3) return DOS_X86_UNSUPPORTED;
        long double before = x87_number(st0), result;
        if (modrm == 0xfa) {
            if (before < 0 && !(cpu->x87_control & 1)) return DOS_X86_UNSUPPORTED;
            if (before < 0) cpu->x87_status |= 1;
            result = before < 0 ? NAN : sqrtl(before);
        } else if (modrm == 0xfc) {
            result = x87_round(cpu, before);
            if (isfinite(before) && result != before) {
                if (!(cpu->x87_control & 0x20)) return DOS_X86_UNSUPPORTED;
                cpu->x87_status |= 0x20;
            }
        } else {
            if (isfinite(before) && fabsl(before) >= 0x1p63L) {
                cpu->x87_status |= 0x400;
                return DOS_X86_OK;
            }
            cpu->x87_status &= ~0x400u;
            if (isinf(before) && !(cpu->x87_control & 1)) return DOS_X86_UNSUPPORTED;
            if (isinf(before)) cpu->x87_status |= 1;
            result = isinf(before) ? NAN : modrm == 0xfe ? sinl(before) : cosl(before);
        }
        x87_write_number(cpu, top, result);
        return DOS_X86_OK;
    }
    if (op == 0xde && modrm == 0xd9) {
        if (x87_tag(cpu, top) == 3 || x87_tag(cpu, next) == 3) return DOS_X86_UNSUPPORTED;
        if (!x87_arithmetic(cpu, top, 3, x87_number(st0), x87_number(st1)))
            return DOS_X86_UNSUPPORTED;
        x87_pop(cpu);
        x87_pop(cpu);
        return DOS_X86_OK;
    }
    if (op == 0xdf && modrm == 0xe0) {
        write_reg(cpu, X86_EAX, 2, cpu->x87_status);
        return DOS_X86_OK;
    }
    unsigned group = (modrm >> 3) & 7;
    if (modrm >= 0xc0) {
        unsigned other = (top + (modrm & 7)) & 7;
        unsigned other_tag = x87_tag(cpu, other);
        if (op == 0xdd && group == 0) {
            x87_set_tag(cpu, other, 3);
            return DOS_X86_OK;
        }
        if (op == 0xd9 && group == 1 && x87_tag(cpu, top) != 3 && other_tag != 3) {
            uint8_t buffer[10], *value = cpu->x87_registers[other];
            memcpy(buffer, value, 10);
            memcpy(value, st0, 10);
            memcpy(st0, buffer, 10);
            x87_set_tag(cpu, other, x87_tag(cpu, top));
            x87_set_tag(cpu, top, other_tag);
            return DOS_X86_OK;
        }
        if (x87_tag(cpu, top) == 3) return DOS_X86_UNSUPPORTED;
        if (op == 0xdd && (group == 2 || group == 3)) {
            if (other != top) memcpy(cpu->x87_registers[other], st0, 10);
            x87_set_tag(cpu, other, x87_tag(cpu, top));
            if (group == 3) x87_pop(cpu);
            return DOS_X86_OK;
        }
        if ((op != 0xd8 && op != 0xdc && op != 0xde) || other_tag == 3)
            return DOS_X86_UNSUPPORTED;
        long double lhs = x87_number(st0), rhs = x87_number(cpu->x87_registers[other]);
        if (op != 0xd8 && group != 2 && group != 3) {
            unsigned operation = group >= 4 ? group ^ 1 : group;
            if (!x87_arithmetic(cpu, other, operation, rhs, lhs)) return DOS_X86_UNSUPPORTED;
        } else if (!x87_arithmetic(cpu, top, group, lhs, rhs)) return DOS_X86_UNSUPPORTED;
        if (op == 0xde || group == 3) x87_pop(cpu);
        return DOS_X86_OK;
    }
    bool integer = op == 0xdb || op == 0xdf || op == 0xda || op == 0xde;
    unsigned width = op == 0xdc || op == 0xdd ? 8 : 4;
    if (op == 0xdf || op == 0xde) width = 2;
    if (op == 0xdf && (group == 5 || group == 7)) width = 8;
    if ((op == 0xd9 && group >= 5) || (op == 0xdd && group == 7)) width = 2;
    Operand mem = decode_rm(d, modrm, address32, segment, width);
    if (d->fault) return DOS_X86_SEGMENT_FAULT;
    if (op == 0xd9 && group == 5) cpu->x87_control = get(d, mem, 2);
    else if (op == 0xd9 && group == 7) put(d, mem, 2, cpu->x87_control);
    else if (op == 0xdd && group == 7) put(d, mem, 2, cpu->x87_status);
    else if (((op == 0xd9 || op == 0xdd || op == 0xdb || op == 0xdf) && group == 0) ||
             (op == 0xdf && group == 5)) {
        unsigned slot = (top - 1) & 7;
        if (x87_tag(cpu, slot) != 3) return DOS_X86_UNSUPPORTED;
        x87_write_number(cpu, slot, integer ? x87_load_int(d, mem.linear, width) :
                                                x87_load_float(d, mem.linear, width));
        cpu->x87_status = (cpu->x87_status & ~0x3a00u) | (slot << 11);
    } else if (((op == 0xd9 || op == 0xdd || op == 0xdb || op == 0xdf) && (group == 2 || group == 3)) ||
               (op == 0xdf && group == 7)) {
        if (x87_tag(cpu, top) == 3) return DOS_X86_UNSUPPORTED;
        long double value = x87_number(st0);
        if (integer) {
            if (!x87_store_int(d, mem, width, value)) return DOS_X86_UNSUPPORTED;
        } else x87_store_float(d, mem, width, value);
        if (group == 3 || group == 7) x87_pop(cpu);
    } else if (op == 0xd8 || op == 0xdc || op == 0xda || op == 0xde) {
        if (x87_tag(cpu, top) == 3) return DOS_X86_UNSUPPORTED;
        long double value = integer ? x87_load_int(d, mem.linear, width) : x87_load_float(d, mem.linear, width);
        if (!x87_arithmetic(cpu, top, group, x87_number(st0), value))
            return DOS_X86_UNSUPPORTED;
        if (group == 3) x87_pop(cpu);
    } else return DOS_X86_UNSUPPORTED;
    return DOS_X86_OK;
}

static void imul(DosX86 *cpu, unsigned width, unsigned dst, uint32_t a, uint32_t b) {
    int64_t product = (int64_t)(int32_t)sign_extend(a, width) * (int32_t)sign_extend(b, width);
    uint32_t low = (uint32_t)product & width_mask(width);
    write_reg(cpu, dst, width, low);
    cpu->eflags &= ~(CF | OF);
    if (product != (int32_t)sign_extend(low, width)) cpu->eflags |= CF | OF;
}

static DosX86Result group3(Decode *d, unsigned op, unsigned width,
                            bool address32, unsigned segment) {
    DosX86 *cpu = d->cpu;
    unsigned modrm = fetch(d, 1), group = (modrm >> 3) & 7;
    unsigned size = op & 1 ? width : 1, bits = size * 8;
    uint32_t mask = width_mask(size);
    Operand rm = decode_rm(d, modrm, address32, segment, size);
    uint32_t value = get(d, rm, size);
    if (group <= 1) { /* /1 is the alias of TEST that processors execute */
        uint32_t immediate = fetch(d, size);
        alu(cpu, AND, size, value, immediate);
    } else if (group == 2) put(d, rm, size, ~value);
    else if (group == 3) put(d, rm, size, alu(cpu, SUB, size, 0, value));
    else if (group == 4 || group == 5) {
        uint32_t a = read_reg(cpu, X86_EAX, size);
        uint64_t product = group == 4 ? (uint64_t)a * value :
            (uint64_t)((int64_t)(int32_t)sign_extend(a, size) * (int32_t)sign_extend(value, size));
        uint32_t low = product & mask, high = (product >> bits) & mask;
        bool overflow = group == 4 ? high != 0 : high != (low & (1u << (bits - 1)) ? mask : 0);
        cpu->eflags = (cpu->eflags & ~(CF | OF)) | (overflow ? CF | OF : 0);
        if (size == 1) write_reg(cpu, X86_EAX, 2, product);
        else {
            write_reg(cpu, X86_EAX, size, low);
            write_reg(cpu, X86_EDX, size, high);
        }
    } else if (group >= 6) {
        uint64_t numerator = size == 1 ? read_reg(cpu, X86_EAX, 2) :
            ((uint64_t)read_reg(cpu, X86_EDX, size) << bits) | read_reg(cpu, X86_EAX, size);
        if (!value) return DOS_X86_DIVIDE_ERROR;
        uint32_t quotient, remainder;
        if (group == 6) {
            uint64_t q = numerator / value;
            if (q > mask) return DOS_X86_DIVIDE_ERROR;
            quotient = q;
            remainder = numerator % value;
        } else {
            uint64_t sign = UINT64_C(1) << (bits * 2 - 1);
            int64_t a = (int64_t)((numerator ^ sign) - sign);
            int64_t b = (int32_t)sign_extend(value, size);
            if (a == INT64_MIN && b == -1) return DOS_X86_DIVIDE_ERROR;
            int64_t q = a / b, bound = INT64_C(1) << (bits - 1);
            if (q < -bound || q >= bound) return DOS_X86_DIVIDE_ERROR;
            quotient = q;
            remainder = a % b;
        }
        write_reg(cpu, X86_EAX, size, quotient);
        write_reg(cpu, size == 1 ? 4 : X86_EDX, size, remainder);
    } else return DOS_X86_UNSUPPORTED;
    return DOS_X86_OK;
}

static DosX86Result extended(Decode *d, bool operand32, bool address32, unsigned segment) {
    DosX86 *cpu = d->cpu;
    unsigned op = fetch(d, 1);
    unsigned width = operand32 ? 4 : 2;
    if (op >= 0x80 && op <= 0x8f) {
        uint32_t delta = fetch(d, width);
        if (condition(cpu->eflags, op & 15)) jump(d, cpu->eip + sign_extend(delta, width), operand32);
        return DOS_X86_OK;
    }
    if (op == 0xa0 || op == 0xa8) {
        push(d, width, cpu->seg[op == 0xa0 ? X86_FS : X86_GS].selector);
        return DOS_X86_OK;
    }
    if (op == 0xa1 || op == 0xa9)
        return segment_load(d, op == 0xa1 ? X86_FS : X86_GS, pop(d, width));
    unsigned modrm = fetch(d, 1);
    if (op == 0xbc || op == 0xbd) {
        Operand source = decode_rm(d, modrm, address32, segment, width);
        uint32_t value = get(d, source, width);
        cpu->eflags = (cpu->eflags & ~ZF) | (value ? 0 : ZF);
        if (value) {
            unsigned bit = op == 0xbc ? 0 : width * 8 - 1;
            while (!(value & (1u << bit))) bit = op == 0xbc ? bit + 1 : bit - 1;
            write_reg(cpu, (modrm >> 3) & 7, width, bit);
        }
        return DOS_X86_OK;
    }
    if (op == 0x02 || op == 0x03) {
        Operand source = decode_rm(d, modrm, address32, segment, 2);
        uint16_t selector = get(d, source, 2);
        bool local = selector & 4;
        unsigned limit = local ? cpu->ldtr_limit : cpu->gdtr_limit;
        unsigned offset = selector & 0xfff8;
        cpu->eflags &= ~ZF;
        if (!(cpu->cr0 & 1)) return DOS_X86_UNSUPPORTED;
        if (!(selector & 0xfffcu) || offset + 7 > limit || d->fault) return DOS_X86_OK;
        uint32_t address = (local ? cpu->ldtr_base : cpu->gdtr_base) + offset;
        uint32_t hi = load(d, address + 4, 4);
        if (!(hi & 0x1000)) return DOS_X86_UNSUPPORTED;
        unsigned privilege = selector & 3;
        if ((cpu->seg[X86_CS].selector & 3) > privilege) privilege = cpu->seg[X86_CS].selector & 3;
        if (privilege > ((hi >> 13) & 3) && ((hi >> 8) & 12) != 12) return DOS_X86_OK;
        uint32_t value = hi & 0x00f0ff00;
        if (op == 0x03) {
            value = (load(d, address, 2) | (hi & 0x000f0000));
            if (hi & 0x00800000) value = (value << 12) | 0xfff;
        }
        write_reg(cpu, (modrm >> 3) & 7, width, value);
        cpu->eflags |= ZF;
        return DOS_X86_OK;
    }
    if (op == 0xa3 || op == 0xab || op == 0xb3 || op == 0xbb || op == 0xba) {
        unsigned sub = (modrm >> 3) & 7;
        unsigned operation = op == 0xba ? sub : (op >> 3) - 16;
        if (operation < 4) return DOS_X86_UNSUPPORTED;
        Operand dst = decode_rm(d, modrm, address32, segment, 0);
        uint32_t index = op == 0xba ? fetch(d, 1) : read_reg(cpu, sub, width);
        unsigned bits = width * 8;
        if (dst.memory) {
            uint32_t offset = dst.offset;
            if (op != 0xba) {
                int32_t signed_index = (int32_t)sign_extend(index, width);
                offset += (signed_index / (int)bits - (signed_index % (int)bits < 0)) * (int)width;
                if (!address32) offset &= 0xffff;
            }
            dst = memory(d, offset, dst.segment, width);
        }
        uint32_t mask = 1u << (index & (bits - 1));
        uint32_t value = get(d, dst, width);
        cpu->eflags = (cpu->eflags & ~CF) | !!(value & mask);
        if (operation == 5) put(d, dst, width, value | mask);
        if (operation == 6) put(d, dst, width, value & ~mask);
        if (operation == 7) put(d, dst, width, value ^ mask);
        return DOS_X86_OK;
    }
    if (op == 0xaf) {
        Operand rm = decode_rm(d, modrm, address32, segment, width);
        unsigned reg = (modrm >> 3) & 7;
        imul(cpu, width, reg, read_reg(cpu, reg, width), get(d, rm, width));
        return DOS_X86_OK;
    }
    if (op == 0xb6 || op == 0xb7 || op == 0xbe || op == 0xbf ||
        (op >= 0x90 && op <= 0x9f)) {
        unsigned source_width = (op & 1) && op >= 0xb6 ? 2 : 1;
        Operand source = decode_rm(d, modrm, address32, segment, source_width);
        if (op < 0xb6) {
            if (modrm & 0x38) return DOS_X86_UNSUPPORTED;
            put(d, source, 1, condition(cpu->eflags, op & 15));
        } else {
            uint32_t value = get(d, source, source_width);
            if (op >= 0xbe) value = sign_extend(value, source_width);
            write_reg(cpu, (modrm >> 3) & 7, width, value);
        }
        return DOS_X86_OK;
    }
    if (d->fault) return DOS_X86_SEGMENT_FAULT;
    if ((op == 0x20 || op == 0x22) && (modrm & 0xf8) == 0xc0) {
        unsigned reg = modrm & 7;
        if (op == 0x20) cpu->reg[reg] = cpu->cr0;
        else {
            // Paging and protected-mode privilege changes require the full MMU.
            if (cpu->reg[reg] & ~0x11u) return DOS_X86_UNSUPPORTED;
            cpu->cr0 = cpu->reg[reg] | 0x10;
        }
        return DOS_X86_OK;
    }
    if (op != 0x01) return DOS_X86_UNSUPPORTED;
    unsigned group = (modrm >> 3) & 7;
    if (group == 4) {
        unsigned size = modrm >= 0xc0 ? width : 2;
        Operand dst = decode_rm(d, modrm, address32, segment, size);
        put(d, dst, size, cpu->cr0 & 0xffff);
        return DOS_X86_OK;
    }
    if (modrm >= 0xc0 || group > 3) return DOS_X86_UNSUPPORTED;
    Operand at = decode_rm(d, modrm, address32, segment, 6);
    if (d->fault) return DOS_X86_SEGMENT_FAULT;
    uint16_t *limit = group & 1 ? &cpu->idtr_limit : &cpu->gdtr_limit;
    uint32_t *base = group & 1 ? &cpu->idtr_base : &cpu->gdtr_base;
    if (group < 2) {
        put(d, at, 2, *limit);
        at.linear += 2;
        put(d, at, 4, operand32 ? *base : *base & 0xffffffu);
    } else {
        *limit = load(d, at.linear, 2);
        *base = load(d, at.linear + 2, operand32 ? 4 : 3);
    }
    return DOS_X86_OK;
}

/* With the opcode constant the range tests and the switch fold away.  Small
 * targets keep a single copy. */
/* set on the result when the body ran to its end and still has to commit */
#define DOS_FINISH 0x100

/* Everything after the prefixes.  An early return gives up without commit. */
static DOS_INLINE unsigned execute_opcode(DosX86 *cpu, const DosX86Bus *bus, unsigned *length,
                                          Decode *decode, const unsigned op, unsigned repeat,
                                          const unsigned segment, const bool operand_override,
                                          const bool address_override) {
#define d (*decode)
#define next (*decode->cpu)
    (void)cpu;
    (void)bus;
    (void)length;
    if (repeat && op == 0x90 && repeat == 0xf3) repeat = 0; // PAUSE
    if (repeat && !(op >= 0xa4 && op <= 0xaf && op != 0xa8 && op != 0xa9))
        return DOS_X86_UNSUPPORTED;
    bool operand32 = next.seg[X86_CS].default32 != operand_override;
    bool address32 = next.seg[X86_CS].default32 != address_override;
    unsigned width = operand32 ? 4 : 2;
    DosX86Result result = DOS_X86_OK;
    if (op < 0x40 && (op & 7) <= 5) {
        unsigned size = op & 1 ? width : 1;
        Operand dst = {0};
        uint32_t rhs;
        if (op & 4) rhs = fetch(&d, size);
        else {
            unsigned modrm = fetch(&d, 1);
            Operand rm = decode_rm(&d, modrm, address32, segment, size);
            Operand reg = { .reg = (modrm >> 3) & 7 };
            dst = op & 2 ? reg : rm;
            rhs = get(&d, op & 2 ? rm : reg, size);
        }
        unsigned operation = op >> 3;
        uint32_t value = alu(&next, operation, size, get(&d, dst, size), rhs);
        if (operation != CMP) put(&d, dst, size, value);
    } else if (op >= 0x40 && op <= 0x4f) {
        unsigned reg = op & 7;
        unsigned carry = next.eflags & CF;
        write_reg(&next, reg, width, alu(&next, op & 8 ? SUB : ADD, width,
                                        read_reg(&next, reg, width), 1));
        next.eflags = (next.eflags & ~CF) | carry;
    } else if (op >= 0x50 && op <= 0x57) push(&d, width, read_reg(&next, op & 7, width));
    else if (op >= 0x58 && op <= 0x5f) write_reg(&next, op & 7, width, pop(&d, width));
    else if (op >= 0x70 && op <= 0x7f) {
        uint32_t delta = sign_extend(fetch(&d, 1), 1);
        if (condition(next.eflags, op & 15))
            jump(&d, next.eip + delta, next.seg[X86_CS].default32);
    } else if (op >= 0x91 && op <= 0x97) {
        uint32_t value = read_reg(&next, op & 7, width);
        write_reg(&next, op & 7, width, next.reg[X86_EAX]);
        write_reg(&next, X86_EAX, width, value);
    } else if (op >= 0xb0 && op <= 0xbf) {
        unsigned size = op & 8 ? width : 1;
        write_reg(&next, op & 7, size, fetch(&d, size));
    } else switch (op) {
    case 0x06: case 0x0e: case 0x16: case 0x1e:
        push(&d, width, next.seg[op >> 3].selector);
        break;
    case 0x07: case 0x17: case 0x1f:
        result = segment_load(&d, op >> 3, pop(&d, width));
        break;
    case 0x0f: result = extended(&d, operand32, address32, segment); break;
    case 0x27: case 0x2f: case 0x37: case 0x3f: decimal_adjust(&next, op); break;
    case 0x9a: {
        uint32_t offset = fetch(&d, width);
        uint16_t selector = (uint16_t)fetch(&d, 2);
        if (!d.fault) result = far_call(&d, width, selector, offset);
        break;
    }
    case 0xc4: case 0xc5: { // LES, LDS
        unsigned modrm = fetch(&d, 1);
        Operand rm = decode_rm(&d, modrm, address32, segment, width);
        if (!rm.memory) { result = DOS_X86_UNSUPPORTED; break; }
        uint32_t offset;
        uint16_t selector = far_pointer(&d, rm, width, address32, &offset);
        if (d.fault) break;
        result = segment_load(&d, op == 0xc4 ? X86_ES : X86_DS, selector);
        if (result == DOS_X86_OK) write_reg(&next, (modrm >> 3) & 7, width, offset);
        break;
    }
    case 0xc8: { // ENTER; nesting is bounded by the write buffer
        uint32_t frame = fetch(&d, 2);
        unsigned level = fetch(&d, 1) & 31;
        if (level > 7) { result = DOS_X86_UNSUPPORTED; break; }
        unsigned sp_width = next.seg[X86_SS].default32 ? 4 : 2;
        push(&d, width, read_reg(&next, X86_EBP, width));
        uint32_t top = read_reg(&next, X86_ESP, sp_width);
        uint32_t bp = read_reg(&next, X86_EBP, sp_width);
        for (unsigned i = 1; i < level; ++i) {
            bp = (bp - width) & width_mask(sp_width);
            push(&d, width, get(&d, memory(&d, bp, X86_SS, width), width));
        }
        if (level) push(&d, width, top);
        write_reg(&next, X86_EBP, width, top);
        write_reg(&next, X86_ESP, sp_width, next.reg[X86_ESP] - frame);
        break;
    }
    case 0xca: case 0xcb: {
        unsigned adjust = op == 0xca ? fetch(&d, 2) : 0;
        uint32_t offset = pop(&d, width);
        uint16_t selector = pop(&d, width);
        unsigned sp_width = next.seg[X86_SS].default32 ? 4 : 2;
        write_reg(&next, X86_ESP, sp_width, next.reg[X86_ESP] + adjust);
        if (!d.fault) result = far_jump(&d, selector, offset);
        break;
    }
    case 0xcc: case 0xce:
        if (op == 0xce && !(next.eflags & OF)) break;
        if (!d.fault && (!bus->interrupt || !bus->interrupt(bus, &next, op == 0xcc ? 3 : 4)))
            result = DOS_X86_UNSUPPORTED;
        break;
    case 0xd4: { // AAM
        unsigned base = fetch(&d, 1), al = read_reg(&next, X86_EAX, 1);
        if (!base) { result = DOS_X86_DIVIDE_ERROR; break; }
        write_reg(&next, 4, 1, al / base);
        write_reg(&next, X86_EAX, 1, alu(&next, OR, 1, al % base, 0));
        break;
    }
    case 0xd5: { // AAD
        unsigned base = fetch(&d, 1);
        unsigned al = read_reg(&next, X86_EAX, 1) + read_reg(&next, 4, 1) * base;
        write_reg(&next, 4, 1, 0);
        write_reg(&next, X86_EAX, 1, alu(&next, OR, 1, al & 255, 0));
        break;
    }
    case 0xd7: { // XLAT
        uint32_t offset = (next.reg[X86_EBX] + read_reg(&next, X86_EAX, 1)) &
                          width_mask(address32 ? 4 : 2);
        Operand mem = memory(&d, offset, segment < 6 ? segment : X86_DS, 1);
        write_reg(&next, X86_EAX, 1, get(&d, mem, 1));
        break;
    }
    case 0x60: {
        uint32_t sp = read_reg(&next, X86_ESP, width);
        for (unsigned i = 0; i < 8; ++i)
            push(&d, width, i == X86_ESP ? sp : read_reg(&next, i, width));
        break;
    }
    case 0x61:
        for (unsigned i = 8; i-- > 0;) {
            uint32_t value = pop(&d, width);
            if (i != X86_ESP) write_reg(&next, i, width, value);
        }
        break;
    case 0x69: case 0x6b: {
        unsigned modrm = fetch(&d, 1);
        Operand rm = decode_rm(&d, modrm, address32, segment, width);
        unsigned size = op == 0x69 ? width : 1;
        uint32_t rhs = sign_extend(fetch(&d, size), size) & width_mask(width);
        imul(&next, width, (modrm >> 3) & 7, get(&d, rm, width), rhs);
        break;
    }
    case 0x68: case 0x6a: {
        unsigned size = op == 0x68 ? width : 1;
        uint32_t immediate = fetch(&d, size);
        push(&d, width, sign_extend(immediate, size));
        break;
    }
    case 0x80: case 0x81: case 0x83: {
        unsigned modrm = fetch(&d, 1), operation = (modrm >> 3) & 7;
        unsigned size = op == 0x80 ? 1 : width;
        Operand dst = decode_rm(&d, modrm, address32, segment, size);
        uint32_t rhs = fetch(&d, op == 0x83 ? 1 : size);
        if (op == 0x83) rhs = sign_extend(rhs, 1) & width_mask(size);
        uint32_t value = alu(&next, operation, size, get(&d, dst, size), rhs);
        if (operation != CMP) put(&d, dst, size, value);
        break;
    }
    case 0x84: case 0x85: case 0x86: case 0x87:
    case 0x88: case 0x89: case 0x8a: case 0x8b: case 0x8d: {
        unsigned modrm = fetch(&d, 1), size = op & 1 ? width : 1;
        Operand rm = decode_rm(&d, modrm, address32, segment, op == 0x8d ? 0 : size);
        Operand reg = { .reg = (modrm >> 3) & 7 };
        if (op == 0x8d) {
            // LEA calculates the offset without consulting the selected segment.
            if (!rm.memory) { result = DOS_X86_UNSUPPORTED; break; }
            put(&d, reg, width, rm.offset);
        } else if (op <= 0x85) alu(&next, AND, size, get(&d, rm, size), get(&d, reg, size));
        else if (op <= 0x87) {
            uint32_t value = get(&d, rm, size);
            put(&d, rm, size, get(&d, reg, size));
            put(&d, reg, size, value);
        } else if (op & 2) put(&d, reg, size, get(&d, rm, size));
        else put(&d, rm, size, get(&d, reg, size));
        break;
    }
    case 0x8c: case 0x8e: {
        unsigned modrm = fetch(&d, 1), selector = (modrm >> 3) & 7;
        unsigned size = op == 0x8c && modrm >= 0xc0 ? width : 2;
        Operand rm = decode_rm(&d, modrm, address32, segment, size);
        if (selector >= 6 || (op == 0x8e && selector == X86_CS)) result = DOS_X86_UNSUPPORTED;
        else if (op == 0x8c) put(&d, rm, size, next.seg[selector].selector);
        else result = segment_load(&d, selector, get(&d, rm, size));
        break;
    }
    case 0x8f: {
        unsigned modrm = fetch(&d, 1);
        if (modrm & 0x38) { result = DOS_X86_UNSUPPORTED; break; }
        uint32_t value = pop(&d, width);
        Operand dst = decode_rm(&d, modrm, address32, segment, width);
        put(&d, dst, width, value);
        break;
    }
    case 0x90: break;
    case 0x98:
        write_reg(&next, X86_EAX, width, sign_extend(read_reg(&next, X86_EAX, width / 2), width / 2));
        break;
    case 0x99:
        write_reg(&next, X86_EDX, width, read_reg(&next, X86_EAX, width) &
                  (1u << (width * 8 - 1)) ? UINT32_MAX : 0);
        break;
    case 0x9b: break; // No pending asynchronous x87 operations.
    case 0x9e: next.eflags = (next.eflags & ~0xd5u) | ((next.reg[X86_EAX] >> 8) & 0xd5); break;
    case 0x9f: write_reg(&next, 4, 1, (next.eflags & 0xd5) | 2); break;
    case 0x9c: push(&d, width, next.eflags); break;
    case 0x9d: {
        uint32_t flags = pop(&d, width);
        uint32_t mask = width_mask(width) & 0x00000fd5;
        next.eflags = (next.eflags & ~mask) | (flags & mask) | 2;
        break;
    }
    case 0xa0: case 0xa1: case 0xa2: case 0xa3: {
        unsigned size = op & 1 ? width : 1;
        uint32_t offset = fetch(&d, address32 ? 4 : 2);
        Operand mem = memory(&d, offset, segment < 6 ? segment : X86_DS, size);
        if (op & 2) put(&d, mem, size, read_reg(&next, X86_EAX, size));
        else write_reg(&next, X86_EAX, size, get(&d, mem, size));
        break;
    }
    case 0xa4: case 0xa5: case 0xa6: case 0xa7:
    case 0xaa: case 0xab: case 0xac: case 0xad: case 0xae: case 0xaf:
        string_step(&d, op, op & 1 ? width : 1, address32, segment, repeat, cpu->eip);
        break;
    case 0xa8: case 0xa9: {
        unsigned size = op & 1 ? width : 1;
        alu(&next, AND, size, read_reg(&next, X86_EAX, size), fetch(&d, size));
        break;
    }
    case 0xc6: case 0xc7: {
        unsigned modrm = fetch(&d, 1), size = op & 1 ? width : 1;
        if (modrm & 0x38) { result = DOS_X86_UNSUPPORTED; break; }
        Operand dst = decode_rm(&d, modrm, address32, segment, size);
        put(&d, dst, size, fetch(&d, size));
        break;
    }
    case 0xc0: case 0xc1: case 0xd0: case 0xd1: case 0xd2: case 0xd3: {
        unsigned modrm = fetch(&d, 1), size = op & 1 ? width : 1;
        Operand dst = decode_rm(&d, modrm, address32, segment, size);
        unsigned count = op <= 0xc1 ? fetch(&d, 1) : op <= 0xd1 ? 1 : next.reg[X86_ECX] & 255;
        if (count & 31) put(&d, dst, size, shift(&next, (modrm >> 3) & 7, size, get(&d, dst, size), count));
        break;
    }
    case 0xc9: {
        unsigned sp_width = next.seg[X86_SS].default32 ? 4 : 2;
        write_reg(&next, X86_ESP, sp_width, next.reg[X86_EBP]);
        write_reg(&next, X86_EBP, width, pop(&d, width));
        break;
    }
    case 0xc2: case 0xc3: {
        unsigned adjust = op == 0xc2 ? fetch(&d, 2) : 0;
        jump(&d, pop(&d, width), operand32);
        unsigned sp_width = next.seg[X86_SS].default32 ? 4 : 2;
        write_reg(&next, X86_ESP, sp_width, next.reg[X86_ESP] + adjust);
        break;
    }
    case 0xcf: {
        uint32_t offset = pop(&d, width);
        uint16_t selector = pop(&d, width);
        uint32_t flags = pop(&d, width);
        result = far_jump(&d, selector, offset);
        uint32_t mask = width_mask(width) & 0x00257fd5;
        next.eflags = (next.eflags & ~mask) | (flags & mask) | 2;
        break;
    }
    case 0xcd: {
        uint8_t vector = fetch(&d, 1);
        if (!d.fault && (!bus->interrupt || !bus->interrupt(bus, &next, vector)))
            result = DOS_X86_UNSUPPORTED;
        break;
    }
    case 0xd8: case 0xd9: case 0xda: case 0xdb:
    case 0xdc: case 0xdd: case 0xde: case 0xdf:
        memcpy(next.x87_registers, cpu->x87_registers, sizeof next.x87_registers);
        d.x87 = true;
        result = x87(&d, op, address32, segment);
        break;
    case 0xe0: case 0xe1: case 0xe2: case 0xe3: {
        uint32_t displacement = sign_extend(fetch(&d, 1), 1);
        unsigned count_width = address32 ? 4 : 2;
        uint32_t count = read_reg(&next, X86_ECX, count_width);
        if (op != 0xe3) {
            count = (count - 1) & width_mask(count_width);
            write_reg(&next, X86_ECX, count_width, count);
        }
        bool taken = op == 0xe3 ? !count : count &&
            (op == 0xe2 || (!!(next.eflags & ZF) == (op == 0xe1)));
        if (taken) jump(&d, next.eip + displacement, next.seg[X86_CS].default32);
        break;
    }
    case 0xe4: case 0xe5: case 0xe6: case 0xe7:
    case 0xec: case 0xed: case 0xee: case 0xef: {
        uint16_t port = op < 0xec ? fetch(&d, 1) : next.reg[X86_EDX];
        unsigned size = op & 1 ? width : 1;
        uint32_t value = read_reg(&next, X86_EAX, size);
        bool output = op & 2;
        if (!d.fault && (!bus->port || !bus->port(bus, &next, port, size, output, &value)))
            result = DOS_X86_UNSUPPORTED;
        else if (!output) write_reg(&next, X86_EAX, size, value);
        break;
    }
    case 0xe8: case 0xe9: {
        uint32_t delta = sign_extend(fetch(&d, width), width);
        if (op == 0xe8) push(&d, width, next.eip);
        jump(&d, next.eip + delta, operand32);
        break;
    }
    case 0xea: {
        uint32_t offset = fetch(&d, width);
        uint16_t selector = (uint16_t)fetch(&d, 2);
        if (!d.fault) result = far_jump(&d, selector, offset);
        break;
    }
    case 0xeb: {
        uint32_t displacement = fetch(&d, 1);
        if (displacement & 0x80) displacement -= 0x100;
        next.eip += displacement;
        if (!next.seg[X86_CS].default32) next.eip &= 0xffff;
        if (next.eip > next.seg[X86_CS].limit) d.fault = true;
        break;
    }
    case 0xf6: case 0xf7:
        result = group3(&d, op, width, address32, segment);
        break;
    case 0xfe: case 0xff: {
        unsigned modrm = fetch(&d, 1), group = (modrm >> 3) & 7;
        unsigned size = op == 0xfe ? 1 : width;
        Operand rm = decode_rm(&d, modrm, address32, segment, size);
        uint32_t value = get(&d, rm, size);
        if (group <= 1) {
            unsigned carry = next.eflags & CF;
            put(&d, rm, size, alu(&next, group ? SUB : ADD, size, value, 1));
            next.eflags = (next.eflags & ~CF) | carry;
        } else if (op == 0xfe) result = DOS_X86_UNSUPPORTED;
        else if (group == 3 || group == 5) {
            if (!rm.memory) { result = DOS_X86_UNSUPPORTED; break; }
            uint32_t offset;
            uint16_t selector = far_pointer(&d, rm, width, address32, &offset);
            if (!d.fault) result = group == 3 ? far_call(&d, width, selector, offset)
                                              : far_jump(&d, selector, offset);
        } else if (group == 2 || group == 4) {
            if (group == 2) push(&d, width, next.eip);
            jump(&d, value, operand32);
        } else if (group == 6) push(&d, width, value);
        else result = DOS_X86_UNSUPPORTED;
        break;
    }
    case 0xf5: next.eflags ^= CF; break;
    case 0xf8: next.eflags &= ~CF; break;
    case 0xf9: next.eflags |= CF; break;
    case 0xfc: next.eflags &= ~0x400u; break;
    case 0xfd: next.eflags |= 0x400u; break;
    case 0xf4: next.halted = true; break;
    case 0xfa: next.eflags &= ~0x200u; break;
    case 0xfb: next.eflags |= 0x200u; break;
    default: result = DOS_X86_UNSUPPORTED; break;
    }
    return DOS_FINISH | (unsigned)result;
#undef next
#undef d
}

DosX86Result dos_x86_execute(DosX86 *cpu, const DosX86Bus *bus, unsigned *length) {
    if (cpu->halted) return DOS_X86_HALTED;
    DosX86 next;
    copy_head(&next, cpu);
    next.repeated = false;
    Decode d;
    decode_begin(&d, &next, bus);
    bool operand_override = false, address_override = false;
    unsigned repeat = 0;
    unsigned segment = 6;
    unsigned op;
    for (;;) {
        op = fetch(&d, 1);
        switch (op) {
        case 0x26: segment = X86_ES; continue;
        case 0x2e: segment = X86_CS; continue;
        case 0x36: segment = X86_SS; continue;
        case 0x3e: segment = X86_DS; continue;
        case 0x64: segment = X86_FS; continue;
        case 0x65: segment = X86_GS; continue;
        case 0x66: operand_override = true; continue;
        case 0x67: address_override = true; continue;
        case 0xf2: case 0xf3: repeat = op; continue;
        }
        break;
    }
#if DOS_WIDE_DECODE
#define DOS_1(n) case (n): done = execute_opcode(cpu, bus, length, &d, (n), repeat, segment, \
                                                operand_override, address_override); break;
#define DOS_4(n) DOS_1(n) DOS_1((n) + 1) DOS_1((n) + 2) DOS_1((n) + 3)
#define DOS_16(n) DOS_4(n) DOS_4((n) + 4) DOS_4((n) + 8) DOS_4((n) + 12)
#define DOS_64(n) DOS_16(n) DOS_16((n) + 16) DOS_16((n) + 32) DOS_16((n) + 48)
    unsigned done;
    switch (op) {
    DOS_64(0) DOS_64(64) DOS_64(128) DOS_64(192)
    default: __builtin_unreachable();
    }
#else
    unsigned done = execute_opcode(cpu, bus, length, &d, op, repeat, segment,
                                   operand_override, address_override);
#endif
    if (!(done & DOS_FINISH)) return (DosX86Result)done;
    DosX86Result result = (DosX86Result)(done & ~DOS_FINISH);
    if (length) *length = d.length;
    if (d.fault) return DOS_X86_SEGMENT_FAULT;
    if (result == DOS_X86_OK) {
        if (d.writes && !bus->write) return DOS_X86_UNSUPPORTED;
        ++next.ticks;
        commit(&d, cpu);
        if (bus->clock) bus->clock(bus, cpu);
    }
    return result;
}

DosX86Result dos_x86_step(DosX86 *cpu, DosX86Read read, void *context) {
    const DosX86Bus bus = { .read = read, .context = context };
    return dos_x86_execute(cpu, &bus, NULL);
}

/* ---- wait loops ------------------------------------------------------------ */

enum {
    IDLE_REACH = 64,  /* bytes a loop's closing jump may go back */
    IDLE_LAP = 64,    /* instructions in a lap */
    IDLE_RETRY = 256, /* backward jumps ignored after a loop that did work */
    IDLE_HEADS = 64   /* loops remembered as doing work (a power of two) */
};

/* the caller's bus, watched for anything a skipped lap would lose */
typedef struct {
    const DosX86Bus *real;
    bool busy;
} IdleBus;

static uint8_t idle_read(void *context, uint32_t at) {
    const DosX86Bus *bus = ((IdleBus *)context)->real;
    return at < bus->direct_size ? bus->direct[at] : bus->read(bus->context, at);
}

static uint8_t idle_fetch(void *context, uint32_t at) {
    const DosX86Bus *bus = ((IdleBus *)context)->real;
    if (at < bus->direct_size) return bus->direct[at];
    return (bus->fetch ? bus->fetch : bus->read)(bus->context, at);
}

static void idle_write(void *context, uint32_t at, uint8_t value) {
    IdleBus *watch = context;
    const DosX86Bus *bus = watch->real;
    if (idle_read(context, at) != value) watch->busy = true;
    if (at < bus->direct_size) bus->direct[at] = value;
    else bus->write(bus->context, at, value);
}

static bool same_cpu(const DosX86 *a, const DosX86 *b) {
    if (memcmp(a->reg, b->reg, sizeof a->reg) || a->eip != b->eip || a->eflags != b->eflags ||
        a->cr0 != b->cr0 || a->gdtr_base != b->gdtr_base || a->ldtr_base != b->ldtr_base ||
        a->idtr_base != b->idtr_base || a->gdtr_limit != b->gdtr_limit ||
        a->ldtr_limit != b->ldtr_limit || a->idtr_limit != b->idtr_limit)
        return false;
    for (unsigned i = 0; i < 6; i++)
        if (a->seg[i].selector != b->seg[i].selector || a->seg[i].base != b->seg[i].base ||
            a->seg[i].limit != b->seg[i].limit || a->seg[i].default32 != b->seg[i].default32)
            return false;
    return a->x87_control == b->x87_control && a->x87_status == b->x87_status &&
           a->x87_tags == b->x87_tags && a->repeated == b->repeated && a->halted == b->halted &&
           !memcmp(a->x87_registers, b->x87_registers, sizeof a->x87_registers);
}

/* the watched bus's port, interrupt and clock: the real ones, remembered */
static bool idle_port(const DosX86Bus *bus, const DosX86 *cpu, uint16_t port, unsigned width,
                      bool output, uint32_t *value) {
    IdleBus *watch = bus->context;
    watch->busy = true;
    return watch->real->port(watch->real, cpu, port, width, output, value);
}

static bool idle_interrupt(const DosX86Bus *bus, DosX86 *cpu, uint8_t vector) {
    IdleBus *watch = bus->context;
    watch->busy = true;
    return watch->real->interrupt(watch->real, cpu, vector);
}

static void idle_clock(const DosX86Bus *bus, const DosX86 *cpu) {
    const IdleBus *watch = bus->context;
    watch->real->clock(watch->real, cpu);
}

/* At a loop head: runs one watched lap, then the laps left before the next
 * clock event.  Returns the instructions spent; *idle tells whether the loop
 * qualified. */
#if defined(__GNUC__)
__attribute__((noinline))
#endif
static uint64_t idle_loop(DosX86 *cpu, const DosX86Bus *bus, uint64_t max_steps,
                          uint32_t event_steps, DosX86Result *result, bool *idle) {
    IdleBus watch = { bus, false };
    DosX86Bus watched = *bus;
    watched.read = idle_read;
    watched.fetch = idle_fetch;
    watched.write = bus->write ? idle_write : NULL;
    watched.port = bus->port ? idle_port : NULL;
    watched.interrupt = bus->interrupt ? idle_interrupt : NULL;
    watched.clock = bus->clock ? idle_clock : NULL;
    watched.context = &watch;
    watched.direct = NULL;
    watched.direct_size = 0;
    const DosX86 head = *cpu;
    uint64_t used = 0;
    *idle = false;
    while (used < IDLE_LAP && used < max_steps) {
        *result = dos_x86_execute(cpu, &watched, NULL);
        if (*result != DOS_X86_OK) return used;
        used++;
        if (cpu->eip == head.eip || watch.busy) break;
    }
    /* a lap that met the clock saw it act: not comparable */
    if (watch.busy || cpu->eip != head.eip || !used ||
        (head.ticks & (event_steps - 1u)) + used >= event_steps || !same_cpu(cpu, &head))
        return used;
    *idle = true;
    uint64_t laps = (event_steps - 1u - (cpu->ticks & (event_steps - 1u))) / used;
    if (laps > (max_steps - used) / used) laps = (max_steps - used) / used;
    cpu->ticks += (uint32_t)(laps * used);
    return used + laps * used;
}

/* the interpreter inlined in the hot loop, as in a host that loops itself */
#if defined(__GNUC__)
__attribute__((flatten))
#endif
DosX86Result dos_x86_run(DosX86 *cpu, const DosX86Bus *bus, uint64_t max_steps,
                         uint32_t event_steps, uint64_t *done) {
    DosX86Result result = DOS_X86_OK;
    uint64_t n = 0;
    struct { uint32_t head, ignore; } busy[IDLE_HEADS] = {{0, 0}};
    while (n < max_steps) {
        const uint32_t from = cpu->eip;
        result = dos_x86_execute(cpu, bus, NULL);
        if (result != DOS_X86_OK) break;
        n++;
        if (from - cpu->eip - 1u >= IDLE_REACH) continue; /* not a short jump back */
        const uint32_t head = cpu->eip, slot = head & (IDLE_HEADS - 1);
        if (busy[slot].head == head && busy[slot].ignore) {
            busy[slot].ignore--;
            continue;
        }
        bool idle;
        n += idle_loop(cpu, bus, max_steps - n, event_steps, &result, &idle);
        if (result != DOS_X86_OK) break;
        if (!idle) {
            busy[slot].head = head;
            busy[slot].ignore = IDLE_RETRY;
        }
    }
    *done = n;
    return result;
}
