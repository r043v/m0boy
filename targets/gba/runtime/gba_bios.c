/* The services of the GBA BIOS, written from their documented behaviour. No
   byte of the BIOS is included: reading its addresses gives zero. A service is
   not interrupted; its cost is the one of its bus accesses plus a flat call. */
#include "gba_core.h"

enum { CALL_CYCLES = 45, IRQ_ENTRY = 0x18, IRQ_RETURN = 0x138, WAIT = 0x200 };

static uint32_t load(GbaBus *g, uint32_t a, unsigned size)
{
    uint32_t v = 0;
    gba_memory(g, a, size, 0, &v);
    return v;
}

static void store(GbaBus *g, uint32_t a, unsigned size, uint32_t v)
{
    gba_memory(g, a, size, A4_WRITE, &v);
}

static int32_t s16(uint32_t v) { return (int32_t)((v & 0xffff) ^ 0x8000) - 0x8000; }

static void start(GbaBus *g, uint32_t entry)
{
    Armv4tState *cpu = &g->cpu;
    armv4t_status(cpu, A4_SVC | A4_I | A4_F);
    cpu->r[13] = 0x03007fe0;
    cpu->r[14] = cpu->spsr[3] = 0;
    armv4t_status(cpu, A4_IRQ | A4_I | A4_F);
    cpu->r[13] = 0x03007fa0;
    cpu->r[14] = cpu->spsr[2] = 0;
    armv4t_status(cpu, A4_SYS);
    memset(cpu->r, 0, 13 * sizeof *cpu->r);
    cpu->r[13] = 0x03007f00;
    cpu->r[14] = cpu->r[15] = entry;
}

void gba_bios_boot(GbaBus *g, uint32_t entry)
{
    start(g, entry);
    g->io[0x20 / 2] = g->io[0x26 / 2] = g->io[0x30 / 2] = g->io[0x36 / 2] = 0x100;
    g->io[0x134 / 2] = 0x8000;
    g->io[0x21e / 2] = 1; /* POSTFLG */
}

/* round(sin(i * pi / 128) * 2^14) for the first quarter */
static const uint16_t quarter[65] = {
    0, 402, 804, 1205, 1606, 2006, 2404, 2801, 3196, 3590, 3981, 4370,
    4756, 5139, 5520, 5897, 6270, 6639, 7005, 7366, 7723, 8076, 8423, 8765,
    9102, 9434, 9760, 10080, 10394, 10702, 11003, 11297, 11585, 11866, 12140, 12406,
    12665, 12916, 13160, 13395, 13623, 13842, 14053, 14256, 14449, 14635, 14811, 14978,
    15137, 15286, 15426, 15557, 15679, 15791, 15893, 15986, 16069, 16143, 16207, 16261,
    16305, 16340, 16364, 16379, 16384
};

static int32_t sine(unsigned angle)
{
    unsigned i = angle & 127, half = angle & 128;
    int32_t v = quarter[i > 64 ? 128 - i : i];
    return half ? -v : v;
}

static uint32_t root(uint32_t x)
{
    uint32_t result = 0;
    for (uint32_t bit = 1u << 30; bit; bit >>= 2) {
        if (x >= result + bit) {
            x -= result + bit;
            result = (result >> 1) + bit;
        } else {
            result >>= 1;
        }
    }
    return result;
}

static int32_t arctan(int32_t tangent)
{
    static const int16_t terms[] = {0x390, 0x91c, 0xfb6, 0x16aa, 0x2081, 0x3651};
    int32_t square = -((tangent * tangent) >> 14), sum = 0xa9;
    for (unsigned i = 0; i < 6; ++i) sum = ((sum * square) >> 14) + terms[i];
    sum = ((sum * square) >> 14) + 0xa2f9;
    return (int32_t)(((int64_t)tangent * sum) >> 16);
}

static uint32_t arctan2(int32_t x, int32_t y)
{
    if (!y) return x >= 0 ? 0 : 0x8000;
    if (!x) return y >= 0 ? 0x4000 : 0xc000;
    int32_t ax = x < 0 ? -x : x, ay = y < 0 ? -y : y;
    int steep = ay > ax;
    int32_t angle = steep ? arctan((x * 16384) / y) : arctan((y * 16384) / x);
    if (steep) return (uint32_t)((y > 0 ? 0x4000 : 0xc000) - angle) & 0xffff;
    return (uint32_t)(angle + (x < 0 ? 0x8000 : y < 0 ? 0x10000 : 0)) & 0xffff;
}

static void divide(Armv4tState *cpu, uint32_t top, uint32_t bottom)
{
    uint32_t a = top >> 31 ? -top : top, b = bottom >> 31 ? -bottom : bottom;
    uint32_t quotient = b ? a / b : 1, rest = b ? a - quotient * b : a;
    cpu->r[0] = (top ^ bottom) >> 31 ? -quotient : quotient;
    cpu->r[1] = top >> 31 ? -rest : rest;
    cpu->r[3] = quotient;
}

static void copy(GbaBus *g, int fast)
{
    uint32_t from = g->cpu.r[0], to = g->cpu.r[1], control = g->cpu.r[2];
    unsigned size = fast || (control & (1u << 26)) ? 4 : 2;
    uint32_t count = control & 0x1fffff, fill = control & (1u << 24);
    if (fast) count = (count + 7) & ~7u;
    if ((from & 0x0e000000) == 0) return;
    from &= ~(size - 1);
    to &= ~(size - 1);
    uint32_t v = fill && count ? load(g, from, size) : 0;
    for (; count; --count, to += size) {
        if (!fill) {
            v = load(g, from, size);
            from += size;
        }
        store(g, to, size, v);
        if (!fast) gba_advance(g, 6); /* the loop around each transfer */
    }
}

static void clear(GbaBus *g, uint32_t a, uint32_t bytes)
{
    for (; bytes; bytes -= 4, a += 4) store(g, a, 4, 0);
}

static void reset_memory(GbaBus *g, unsigned what)
{
    store(g, 0x04000000, 2, 0x80);
    if (what & 1) clear(g, 0x02000000, 0x40000);
    if (what & 2) clear(g, 0x03000000, 0x7e00); /* keeps the BIOS area */
    if (what & 4) clear(g, 0x05000000, 0x400);
    if (what & 8) clear(g, 0x06000000, 0x18000);
    if (what & 16) clear(g, 0x07000000, 0x400);
    if (what & 32) {
        clear(g, 0x04000120, 0x10);
        store(g, 0x04000134, 2, 0x8000);
        store(g, 0x04000140, 2, 0);
    }
    if (what & 64) {
        store(g, 0x04000084, 2, 0);
        store(g, 0x04000088, 2, 0x200);
        store(g, 0x04000082, 2, 0x880e);
    }
    if (what & 128) {
        clear(g, 0x04000004, 0x1c);
        clear(g, 0x04000028, 8);
        clear(g, 0x04000038, 8);
        clear(g, 0x04000040, 0x18);
        for (unsigned a = 0x20; a < 0x40; a += 16) {
            store(g, 0x04000000 + a, 4, 0x100);
            store(g, 0x04000004 + a, 4, 0x1000000);
        }
        clear(g, 0x040000b0, 0x30);
        clear(g, 0x04000100, 0x10);
        store(g, 0x04000200, 4, 0xffff0000);
        store(g, 0x04000204, 2, 0);
        store(g, 0x04000208, 2, 0);
    }
}

/* Output of the expanding services: bytes, or halfwords for video memory. */
typedef struct {
    GbaBus *g;
    uint32_t at, held;
    unsigned wide;
} Output;

static void put(Output *o, uint32_t byte)
{
    if (!o->wide) store(o->g, o->at, 1, byte);
    else if (o->at & 1) store(o->g, o->at - 1, 2, o->held | byte << 8);
    else o->held = byte;
    ++o->at;
}

static uint32_t back(Output *o, uint32_t distance)
{
    uint32_t a = o->at - distance;
    if (o->wide && a == (o->at & ~1u) && (o->at & 1)) return o->held;
    return load(o->g, a, 1);
}

static void flush(Output *o)
{
    if (o->wide && (o->at & 1)) store(o->g, o->at - 1, 2, o->held);
}

static void expand_lz(GbaBus *g, Output o, uint32_t from)
{
    uint32_t left = load(g, from, 4) >> 8;
    from += 4;
    while (left) {
        unsigned flags = load(g, from++, 1);
        for (unsigned i = 0; i < 8 && left; ++i, flags <<= 1) {
            if (!(flags & 128)) {
                put(&o, load(g, from++, 1));
                --left;
                continue;
            }
            unsigned pair = load(g, from, 1) << 8 | load(g, from + 1, 1);
            from += 2;
            for (unsigned n = (pair >> 12) + 3; n && left; --n, --left)
                put(&o, back(&o, (pair & 0xfff) + 1));
        }
    }
    flush(&o);
}

static void expand_runs(GbaBus *g, Output o, uint32_t from)
{
    uint32_t left = load(g, from, 4) >> 8;
    from += 4;
    while (left) {
        unsigned flag = load(g, from++, 1), n = (flag & 127) + (flag & 128 ? 3 : 1);
        uint32_t byte = flag & 128 ? load(g, from++, 1) : 0;
        for (; n && left; --n, --left) put(&o, flag & 128 ? byte : load(g, from++, 1));
    }
    flush(&o);
}

static void expand_difference(GbaBus *g, Output o, uint32_t from, unsigned size)
{
    uint32_t left = load(g, from, 4) >> 8, sum = 0;
    for (from += 4; left; from += size) {
        sum += load(g, from, size);
        if (size == 2) {
            store(g, o.at, 2, sum);
            o.at += 2;
        } else put(&o, sum & 255);
        left = left > size ? left - size : 0;
    }
    flush(&o);
}

static void expand_huffman(GbaBus *g, uint32_t from, uint32_t to)
{
    uint32_t header = load(g, from, 4), left = header >> 8;
    unsigned width = header & 15, filled = 0;
    if (!width) return;
    uint32_t root_at = from + 5, node_at = root_at, out = 0;
    unsigned node = load(g, root_at, 1), first = node;
    from += 4 + (load(g, from + 4, 1) + 1) * 2;
    while (left) {
        uint32_t bits = load(g, from, 4);
        from += 4;
        for (unsigned i = 0; i < 32 && left; ++i, bits <<= 1) {
            unsigned right = bits >> 31, leaf = node & (right ? 0x40 : 0x80);
            node_at = (node_at & ~1u) + (node & 63) * 2 + 2 + right;
            node = load(g, node_at, 1);
            if (!leaf) continue;
            out |= node << filled;
            filled += width;
            node = first;
            node_at = root_at;
            if (filled < 32) continue;
            store(g, to, 4, out);
            to += 4;
            out = filled = 0;
            left = left > 4 ? left - 4 : 0;
        }
    }
}

static void unpack_bits(GbaBus *g)
{
    uint32_t from = g->cpu.r[0], to = g->cpu.r[1], info = g->cpu.r[2];
    unsigned bytes = load(g, info, 2), in = load(g, info + 2, 1), wide = load(g, info + 3, 1);
    uint32_t offset = load(g, info + 4, 4), zero = offset >> 31, out = 0;
    unsigned filled = 0;
    offset &= 0x7fffffff;
    if (!in || in > 8 || !wide || wide > 32) return;
    for (; bytes; --bytes) {
        uint32_t data = load(g, from++, 1);
        for (unsigned bit = 0; bit < 8; bit += in) {
            uint32_t v = (data >> bit) & ((1u << in) - 1);
            if (v || zero) v += offset;
            out |= v << filled;
            filled += wide;
            if (filled < 32) continue;
            store(g, to, 4, out);
            to += 4;
            out = filled = 0;
        }
    }
}

static void background_matrices(GbaBus *g)
{
    uint32_t from = g->cpu.r[0], to = g->cpu.r[1];
    for (uint32_t n = g->cpu.r[2]; n; --n, from += 20, to += 16) {
        uint32_t cx = load(g, from, 4), cy = load(g, from + 4, 4);
        int32_t dx = s16(load(g, from + 8, 2)), dy = s16(load(g, from + 10, 2));
        int32_t sx = s16(load(g, from + 12, 2)), sy = s16(load(g, from + 14, 2));
        unsigned angle = load(g, from + 16, 2) >> 8;
        int32_t s = sine(angle), c = sine(angle + 64);
        int32_t a = (sx * c) >> 14, b = -((sx * s) >> 14), k = (sy * s) >> 14, d = (sy * c) >> 14;
        store(g, to, 2, (uint32_t)a);
        store(g, to + 2, 2, (uint32_t)b);
        store(g, to + 4, 2, (uint32_t)k);
        store(g, to + 6, 2, (uint32_t)d);
        store(g, to + 8, 4, cx - (uint32_t)(a * dx + b * dy));
        store(g, to + 12, 4, cy - (uint32_t)(k * dx + d * dy));
    }
}

static void sprite_matrices(GbaBus *g)
{
    uint32_t from = g->cpu.r[0], to = g->cpu.r[1], step = g->cpu.r[3];
    for (uint32_t n = g->cpu.r[2]; n; --n, from += 8) {
        int32_t sx = s16(load(g, from, 2)), sy = s16(load(g, from + 2, 2));
        unsigned angle = load(g, from + 4, 2) >> 8;
        int32_t s = sine(angle), c = sine(angle + 64);
        int32_t m[4] = {(sx * c) >> 14, -((sx * s) >> 14), (sy * s) >> 14, (sy * c) >> 14};
        for (unsigned i = 0; i < 4; ++i, to += step) store(g, to, 2, (uint32_t)m[i]);
    }
}

/* A frequency lowered by 180 - key - fine/256 semitones. */
static uint32_t key_frequency(GbaBus *g)
{
    static const uint32_t semitone[13] = { /* 2^(31 + i/12), the last one saturated */
    0x80000000u, 0x879c7c97u, 0x8facd61eu, 0x9837f052u, 0xa14517ccu, 0xaadc0848u,
    0xb504f334u, 0xbfc886bbu, 0xcb2ff52au, 0xd744fccbu, 0xe411f03au, 0xf1a1bf39u,
    0xffffffffu
    };
    uint32_t frequency = load(g, g->cpu.r[0] + 4, 4);
    unsigned key = g->cpu.r[1] & 255, fine = g->cpu.r[2] & 255, octave = 0;
    if (key > 178) { key = 178; fine = 255; }
    for (; key >= 12; key -= 12) ++octave;
    uint32_t ratio = semitone[key];
    ratio += (uint32_t)(((uint64_t)(semitone[key + 1] - ratio) * fine) >> 8);
    return (uint32_t)(((uint64_t)frequency * ratio) >> 32) >> (14 - octave);
}

static void begin_wait(GbaBus *g, uint32_t pc, uint32_t flags, int drop)
{
    Armv4tState *cpu = &g->cpu;
    if (drop) store(g, 0x03007ff8, 2, load(g, 0x03007ff8, 2) & ~flags);
    armv4t_exception(cpu, A4_SOFTWARE, pc);
    /* An interrupt handler may call a service while this one sleeps. */
    cpu->r[13] -= 12;
    store(g, cpu->r[13], 4, flags);
    store(g, cpu->r[13] + 4, 4, cpu->spsr[3]);
    store(g, cpu->r[13] + 8, 4, cpu->r[14]);
    cpu->cpsr &= ~(uint32_t)A4_I;
    cpu->r[15] = WAIT;
}

int gba_bios_swi(void *context, Armv4tState *cpu, uint32_t number, uint32_t pc)
{
    GbaBus *g = context;
    uint32_t *r = cpu->r;
    if (!(cpu->cpsr & A4_T)) number >>= 16;
    number &= 255;
    gba_advance(g, CALL_CYCLES);
    switch (number) {
    case 0x00: case 0x26: {
        uint32_t entry = load(g, 0x03007ffa, 1) ? 0x02000000 : 0x08000000;
        clear(g, 0x03007e00, 0x200);
        start(g, entry);
        break;
    }
    case 0x01: reset_memory(g, r[0]); break;
    case 0x02: gba_halt(g, 0); break;
    case 0x03: gba_halt(g, 1); break;
    case 0x04: begin_wait(g, pc, r[1] & 0x3fff, r[0] != 0); break;
    case 0x05:
        r[0] = r[1] = 1;
        begin_wait(g, pc, 1, 1);
        break;
    case 0x06: divide(cpu, r[0], r[1]); break;
    case 0x07: divide(cpu, r[1], r[0]); break;
    case 0x08: r[0] = root(r[0]); break;
    case 0x09: r[0] = (uint32_t)arctan(s16(r[0])); break;
    case 0x0a: r[0] = arctan2(s16(r[0]), s16(r[1])); break;
    case 0x0b: copy(g, 0); break;
    case 0x0c: copy(g, 1); break;
    case 0x0d: r[0] = 0xbaae187f; break; /* the published checksum of the AGB */
    case 0x0e: background_matrices(g); break;
    case 0x0f: sprite_matrices(g); break;
    case 0x10: unpack_bits(g); break;
    case 0x11: case 0x12: expand_lz(g, (Output){g, r[1], 0, number == 0x12}, r[0]); break;
    case 0x13: expand_huffman(g, r[0], r[1]); break;
    case 0x14: case 0x15: expand_runs(g, (Output){g, r[1], 0, number == 0x15}, r[0]); break;
    case 0x16: case 0x17:
        expand_difference(g, (Output){g, r[1], 0, number == 0x17}, r[0], 1);
        break;
    case 0x18: expand_difference(g, (Output){g, r[1], 0, 0}, r[0], 2); break;
    case 0x19: {
        uint32_t bias = load(g, 0x04000088, 2);
        store(g, 0x04000088, 2, (bias & ~0x3ffu) | (r[0] ? 0x200 : 0));
        break;
    }
    case 0x1f: r[0] = key_frequency(g); break;
    case 0x27: store(g, 0x04000301, 1, r[2]); break;
    default:
        g->hle_missing |= 1u << (number < 0x1a || number > 0x2a ? 31 : number - 0x1a);
        break;
    }
    return 1;
}

/* An address of the BIOS reached by the program: interrupts and sleeping. */
Armv4tExit gba_bios_step(GbaBus *g)
{
    Armv4tState *cpu = &g->cpu;
    static const uint8_t saved[6] = {0, 1, 2, 3, 12, 14};
    switch (cpu->r[15]) {
    case 0:
        start(g, 0x08000000);
        break;
    case IRQ_ENTRY:
        gba_advance(g, 6);
        cpu->r[13] -= 24;
        for (unsigned i = 0; i < 6; ++i) store(g, cpu->r[13] + 4 * i, 4, cpu->r[saved[i]]);
        cpu->r[0] = 0x04000000;
        cpu->r[14] = IRQ_RETURN;
        armv4t_jump(cpu, load(g, 0x03007ffc, 4));
        break;
    case IRQ_RETURN:
        gba_advance(g, 4);
        for (unsigned i = 0; i < 6; ++i) cpu->r[saved[i]] = load(g, cpu->r[13] + 4 * i, 4);
        cpu->r[13] += 24;
        armv4t_restore(cpu, cpu->r[14] - 4);
        break;
    case WAIT: {
        uint32_t flags = load(g, cpu->r[13], 4), raised = load(g, 0x03007ff8, 2);
        gba_advance(g, 8);
        store(g, 0x04000208, 4, 1);
        if (!(raised & flags)) {
            gba_halt(g, 0);
            return A4_NEXT;
        }
        store(g, 0x03007ff8, 2, raised & ~flags);
        cpu->cpsr |= A4_I;
        cpu->spsr[3] = load(g, cpu->r[13] + 4, 4);
        cpu->r[14] = load(g, cpu->r[13] + 8, 4);
        cpu->r[13] += 12;
        armv4t_restore(cpu, cpu->r[14]);
        break;
    }
    default:
        ++g->hle_lost;
        gba_advance(g, 1);
        return A4_NEXT;
    }
    gba_refill(g);
    return A4_REDIRECT;
}
