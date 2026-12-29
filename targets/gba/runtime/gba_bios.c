/* The services of the GBA BIOS, written from their documented behaviour and
   from what a console BIOS is seen to cost and to leave in the registers. No
   byte of the BIOS is included: reading its addresses gives zero.
   A service does its work at once, with the clock held, then its whole cost
   runs with the interrupts heard, as the program would see it. */
#include "gba_core.h"

enum { IRQ_ENTRY = 0x18, IRQ_RETURN = 0x138, WAIT = 0x200, WOKEN = 0x204, BURN = 0x300 };

/* Cycles of a service apart from its data accesses: the call with its return,
   then what each turn of its loops adds. */
enum {
    CALL = 44, DIVIDE = 61, ROOT = 71, ARCTAN = 80, ARCTAN2 = 63,
    COPY_NONE = 79, COPY_BIOS = 81, COPY_HALF = 93, COPY_WORD = 91,
    FAST_NONE = 81, FAST_BIOS = 83, FAST_COPY = 90, FAST_FILL = 99,
    CHECKSUM = 41007, BIAS = 65, KEY = 135, RESET = 181, CLEAR = 64,
    BG = 70, BG_EACH = 71, OBJ = 62, OBJ_EACH = 45,
    LZ = 76, LZ_FLAGS = 9, LZ_BYTE = 16, LZ_PAIR = 23, LZ_COPY = 7,
    LZW = 86, LZW_FLAGS = 9, LZW_BYTE = 20, LZW_PAIR = 26, LZW_COPY = 21,
    RL = 89, RL_RUN = 17, RL_EACH = 6, RL_RAW = 12, RL_BYTE = 9,
    RLW = 93, RLW_RUN = 27, RLW_EACH = 15, RLW_RAW = 20, RLW_BYTE = 15, RLW_OUT = 1,
    DIFF8 = 76, DIFF8_EACH = 11, DIFF8W = 78, DIFF8W_EACH = 16, DIFF8W_OUT = 4, DIFF16 = 76, DIFF16_EACH = 11,
    HUFF = 104, HUFF_WORD = 9, HUFF_BIT = 26, HUFF_LEAF = 15,
    UNPACK_NONE = 86, UNPACK = 107, UNPACK_BYTE = 12, UNPACK_UNIT = 22, UNPACK_ADD = 2, UNPACK_OUT = 1
};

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

static void spend(GbaBus *g, unsigned cycles) { gba_advance(g, cycles); }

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

static unsigned bits(uint32_t x)
{
    unsigned n = 0;
    for (; x; x >>= 1) ++n;
    return n;
}

/* One bit a turn, after a search of the first one that doubles the divisor. */
static uint32_t quotient(GbaBus *g, uint32_t top, uint32_t bottom)
{
    uint32_t q = bottom ? top / bottom : 1;
    unsigned n = bottom ? bits(q) : 0;
    spend(g, (n > 1 ? 13 * (n - 1) : 0) + (n < 2 || bottom << (n - 2) != top >> 1 ? 5 : 0));
    return q;
}

static void divide(GbaBus *g, uint32_t top, uint32_t bottom)
{
    uint32_t *r = g->cpu.r;
    uint32_t a = top >> 31 ? -top : top, b = bottom >> 31 ? -bottom : bottom;
    uint32_t q = quotient(g, a, b), rest = a - (b ? q * b : 0);
    r[0] = (top ^ bottom) >> 31 ? -q : q;
    r[1] = top >> 31 ? -rest : rest;
    r[3] = q;
}

/* Newton's method from a power of two above the root. */
static void root(GbaBus *g)
{
    uint32_t *r = g->cpu.r, x = r[0], guess = 1, next, q;
    for (uint32_t high = x; guess < high; high >>= 1, guess <<= 1) spend(g, 6);
    for (;;) {
        q = quotient(g, x, guess);
        next = (guess + q) >> 1;
        if (next >= guess) break;
        guess = next;
        spend(g, 14);
    }
    r[0] = guess;
    r[1] = next;
    r[3] = q;
}

static uint32_t shifted(uint32_t x, unsigned n) { return (uint32_t)((int32_t)x >> n); }

static uint32_t arctan(GbaBus *g, uint32_t tangent)
{
    static const uint16_t terms[] = {0x390, 0x91c, 0xfb6, 0x16aa, 0x2081, 0x3651, 0xa2f9};
    uint32_t square = -shifted(tangent * tangent, 14), sum = 0xa9;
    spend(g, 2 * gba_multiply_cycles(tangent, 1));
    for (unsigned i = 0; i < 7; ++i) {
        spend(g, gba_multiply_cycles(sum, 1));
        sum = shifted(sum * square, 14) + terms[i];
    }
    g->cpu.r[1] = square;
    g->cpu.r[3] = sum;
    return shifted(tangent * sum, 16);
}

static uint32_t arctan2(GbaBus *g, uint32_t x, uint32_t y)
{
    /* the four quadrants, near the x axis then near the y axis */
    static const uint8_t costs[2][4] = {{99, 102, 102, 104}, {101, 103, 106, 102}};
    unsigned left = x >> 31, down = y >> 31;
    if (!y) {
        spend(g, left ? 10 : 7);
        return left ? 0x8000 : 0;
    }
    if (!x) {
        spend(g, down ? 14 : 12);
        return down ? 0xc000 : 0x4000;
    }
    unsigned steep = (down ? -y : y) > (left ? -x : x);
    spend(g, costs[steep][left + 2 * down] - 3);
    if (steep) divide(g, x << 14, y);
    else divide(g, y << 14, x);
    uint32_t angle = arctan(g, g->cpu.r[0]);
    if (steep) return (down ? 0xc000 : 0x4000) - angle;
    return angle + (left ? 0x8000 : down ? 0x10000 : 0);
}

static int in_bios(uint32_t from, uint32_t bytes)
{
    return !(from & 0x0e000000) || !((from + (bytes & 0x1fffff)) & 0x0e000000);
}

static void copy(GbaBus *g)
{
    uint32_t *r = g->cpu.r, from = r[0], to = r[1];
    uint32_t count = r[2] & 0x1fffff, fill = r[2] & (1u << 24), v = 0;
    unsigned size = r[2] & (1u << 26) ? 4 : 2;
    r[3] = 0x170;
    if (!count) { spend(g, COPY_NONE); return; }
    if (in_bios(from, count * size)) { spend(g, COPY_BIOS); return; }
    spend(g, size == 4 ? COPY_WORD : COPY_HALF);
    from &= ~(size - 1);
    to &= ~(size - 1);
    if (fill) {
        v = load(g, from, size);
        from += size;
    }
    unsigned turn = (size == 4 ? 6 : 7) + (fill ? 0 : 2);
    for (; count; --count, to += size) {
        if (!fill) {
            v = load(g, from, size);
            from += size;
        }
        store(g, to, size, v);
        spend(g, turn);
    }
    if (size == 4) {
        r[0] = from;
        r[1] = to;
    }
}

/* Eight words at a time, read then written in bursts. */
static void burst(GbaBus *g, uint32_t to, const uint32_t *words)
{
    for (unsigned i = 0; i < 8; ++i) {
        uint32_t v = words[i];
        gba_memory(g, to + 4 * i, 4, A4_WRITE | (i ? A4_SEQUENTIAL : 0), &v);
    }
}

static void copy_fast(GbaBus *g)
{
    uint32_t *r = g->cpu.r, from = r[0] & ~3u, to = r[1] & ~3u, words[8];
    uint32_t count = ((r[2] & 0x1fffff) + 7) & ~7u, fill = r[2] & (1u << 24);
    if (!count) { spend(g, FAST_NONE); return; }
    if (in_bios(from, count * 4)) { spend(g, FAST_BIOS); return; }
    spend(g, fill ? FAST_FILL : FAST_COPY);
    if (fill) {
        words[0] = load(g, from, 4);
        for (unsigned i = 1; i < 8; ++i) words[i] = words[0];
    }
    for (; count; count -= 8, to += 32) {
        for (unsigned i = 0; i < 8 && !fill; ++i, from += 4)
            gba_memory(g, from, 4, i ? A4_SEQUENTIAL : 0, &words[i]);
        burst(g, to, words);
        spend(g, fill ? 5 : 7);
    }
    if (!fill) r[0] = from;
    r[1] = to;
    r[3] = words[1];
}

static void clear(GbaBus *g, uint32_t a, uint32_t bytes)
{
    for (; bytes; bytes -= 4, a += 4) store(g, a, 4, 0);
}

static void clear_memory(GbaBus *g, uint32_t a, uint32_t bytes)
{
    static const uint32_t zero[8];
    spend(g, CLEAR);
    for (; bytes; bytes -= 32, a += 32) {
        burst(g, a, zero);
        spend(g, 5);
    }
}

static void reset_memory(GbaBus *g, unsigned what)
{
    store(g, 0x04000000, 2, 0x80);
    if (what & 1) clear_memory(g, 0x02000000, 0x40000);
    if (what & 2) clear_memory(g, 0x03000000, 0x7e00); /* keeps the BIOS area */
    if (what & 4) clear_memory(g, 0x05000000, 0x400);
    if (what & 8) clear_memory(g, 0x06000000, 0x18000);
    if (what & 16) clear_memory(g, 0x07000000, 0x400);
    if (what & 32) {
        spend(g, 148);
        clear(g, 0x04000120, 0x10);
        store(g, 0x04000134, 2, 0x8000);
        store(g, 0x04000140, 2, 0);
    }
    if (what & 64) {
        spend(g, 200);
        store(g, 0x04000084, 2, 0);
        store(g, 0x04000088, 2, 0x200);
        store(g, 0x04000082, 2, 0x880e);
    }
    if (what & 128) {
        spend(g, 370);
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

/* The BIOS reads some places more than once: only their time matters here. */
static void again(GbaBus *g, uint32_t a, unsigned size)
{
    load(g, a, size);
    --g->now;
}

/* Output of the expanding services: bytes, or halfwords for video memory.
   The last block or run is written whole; half a halfword is lost. */
typedef struct {
    GbaBus *g;
    uint32_t at, held;
    unsigned wide, turn; /* what writing the halfword adds */
} Output;

static void put(Output *o, uint32_t byte)
{
    if (!o->wide) store(o->g, o->at, 1, byte);
    else if (o->at & 1) {
        store(o->g, o->at - 1, 2, o->held | byte << 8);
        spend(o->g, o->turn);
        o->held = 0;
    } else o->held = byte;
    ++o->at;
}

static void finish(Output *o, uint32_t from, uint32_t r3)
{
    uint32_t *r = o->g->cpu.r;
    r[0] = from;
    r[1] = o->wide ? o->at & ~1u : o->at;
    r[3] = r3;
}

static void expand_lz(GbaBus *g, unsigned wide)
{
    Output o = {g, g->cpu.r[1], 0, wide, 0};
    uint32_t from = g->cpu.r[0];
    int32_t left = (int32_t)(load(g, from, 4) >> 8);
    from += 4;
    spend(g, wide ? LZW : LZ);
    while (left > 0) {
        unsigned flags = load(g, from++, 1);
        spend(g, wide ? LZW_FLAGS : LZ_FLAGS);
        for (unsigned i = 0; i < 8 && left > 0; ++i, flags <<= 1) {
            if (!(flags & 128)) {
                spend(g, wide ? LZW_BYTE : LZ_BYTE);
                put(&o, load(g, from++, 1));
                --left;
                continue;
            }
            unsigned pair = load(g, from, 1) << 8 | load(g, from + 1, 1);
            unsigned count = (pair >> 12) + 3;
            again(g, from, 1);
            from += 2;
            left -= (int32_t)count;
            spend(g, wide ? LZW_PAIR : LZ_PAIR);
            for (; count; --count) {
                spend(g, wide ? LZW_COPY : LZ_COPY);
                put(&o, load(g, o.at - (pair & 0xfff) - 1, 1));
            }
        }
    }
    finish(&o, from, o.held);
}

static void expand_runs(GbaBus *g, unsigned wide)
{
    Output o = {g, g->cpu.r[1], 0, wide, RLW_OUT};
    uint32_t from = g->cpu.r[0];
    int32_t left = (int32_t)(load(g, from, 4) >> 8);
    from += 4;
    spend(g, wide ? RLW : RL);
    while (left > 0) {
        unsigned flag = load(g, from++, 1), run = flag & 128, n = (flag & 127) + (run ? 3 : 1);
        uint32_t byte = run ? load(g, from++, 1) : 0;
        left -= (int32_t)n;
        spend(g, run ? wide ? RLW_RUN : RL_RUN : wide ? RLW_RAW : RL_RAW);
        for (; n; --n) {
            spend(g, run ? wide ? RLW_EACH : RL_EACH : wide ? RLW_BYTE : RL_BYTE);
            put(&o, run ? byte : load(g, from++, 1));
        }
    }
    finish(&o, from, 0x170);
}

static void expand_difference(GbaBus *g, unsigned size, unsigned wide)
{
    Output o = {g, g->cpu.r[1], 0, wide, DIFF8W_OUT};
    uint32_t from = g->cpu.r[0], sum = 0, step = 0;
    int32_t left = (int32_t)(load(g, from, 4) >> 8);
    spend(g, size == 2 ? DIFF16 : wide ? DIFF8W : DIFF8);
    for (from += 4; left > 0; from += size, left -= (int32_t)size) {
        step = load(g, from, size);
        sum += step;
        spend(g, size == 2 ? DIFF16_EACH : wide ? DIFF8W_EACH : DIFF8_EACH);
        if (size == 2) {
            store(g, o.at, 2, sum);
            o.at += 2;
        } else put(&o, sum & 255);
    }
    finish(&o, from, size == 2 ? step : 0x170);
}

static void expand_huffman(GbaBus *g)
{
    uint32_t from = g->cpu.r[0], to = g->cpu.r[1];
    uint32_t header = load(g, from, 4);
    int32_t left = (int32_t)(header >> 8);
    unsigned width = header & 15, filled = 0;
    if (!width) return;
    uint32_t root_at = from + 5, node_at = root_at, out = 0;
    unsigned node = load(g, root_at, 1), first = node;
    from += 4 + (load(g, from + 4, 1) + 1) * 2;
    spend(g, HUFF);
    while (left > 0) {
        uint32_t word = load(g, from, 4);
        from += 4;
        spend(g, HUFF_WORD);
        for (unsigned i = 0; i < 32 && left > 0; ++i, word <<= 1) {
            unsigned right = word >> 31, leaf = node & (right ? 0x40 : 0x80);
            node_at = (node_at & ~1u) + (node & 63) * 2 + 2 + right;
            again(g, node_at, 1);
            node = load(g, node_at, 1);
            spend(g, HUFF_BIT);
            if (!leaf) continue;
            spend(g, HUFF_LEAF);
            again(g, root_at, 1);
            out = out >> width | node << (32 - width);
            filled += width;
            node = first;
            node_at = root_at;
            if (filled < 32) continue;
            store(g, to, 4, out);
            to += 4;
            filled = 0;
            left -= 4;
        }
    }
    g->cpu.r[0] = from;
    g->cpu.r[1] = to;
    g->cpu.r[3] = out;
}

static void unpack_bits(GbaBus *g)
{
    uint32_t from = g->cpu.r[0], to = g->cpu.r[1], info = g->cpu.r[2];
    unsigned bytes = load(g, info, 2);
    if (!bytes) { spend(g, UNPACK_NONE); return; }
    unsigned in = load(g, info + 2, 1), wide = load(g, info + 3, 1);
    uint32_t offset = load(g, info + 4, 4), zero = offset >> 31, out = 0;
    unsigned filled = 0;
    again(g, info + 4, 4);
    offset &= 0x7fffffff;
    spend(g, UNPACK);
    if (!in || in > 8 || !wide || wide > 32) return;
    for (; bytes; --bytes) {
        uint32_t data = load(g, from++, 1);
        spend(g, UNPACK_BYTE);
        for (unsigned bit = 0; bit < 8; bit += in) {
            uint32_t v = (data >> bit) & ((1u << in) - 1);
            spend(g, UNPACK_UNIT);
            if (v || zero) {
                spend(g, UNPACK_ADD);
                v += offset;
            }
            out |= v << filled;
            filled += wide;
            if (filled < 32) continue;
            spend(g, UNPACK_OUT);
            store(g, to, 4, out);
            to += 4;
            out = filled = 0;
        }
    }
    g->cpu.r[0] = from;
    g->cpu.r[1] = to;
    g->cpu.r[3] = 0;
}

static void background_matrices(GbaBus *g)
{
    uint32_t from = g->cpu.r[0], to = g->cpu.r[1];
    spend(g, BG);
    for (uint32_t n = g->cpu.r[2]; n; --n, from += 20, to += 16) {
        spend(g, BG_EACH);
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
    g->cpu.r[0] = from;
    g->cpu.r[1] = to;
}

static void sprite_matrices(GbaBus *g)
{
    uint32_t from = g->cpu.r[0], to = g->cpu.r[1], step = g->cpu.r[3];
    spend(g, OBJ);
    for (uint32_t n = g->cpu.r[2]; n; --n, from += 8) {
        spend(g, OBJ_EACH);
        int32_t sx = s16(load(g, from, 2)), sy = s16(load(g, from + 2, 2));
        unsigned angle = load(g, from + 4, 2) >> 8;
        int32_t s = sine(angle), c = sine(angle + 64);
        int32_t m[4] = {(sx * c) >> 14, -((sx * s) >> 14), (sy * s) >> 14, (sy * c) >> 14};
        for (unsigned i = 0; i < 4; ++i, to += step) store(g, to, 2, (uint32_t)m[i]);
    }
    g->cpu.r[0] = from;
    g->cpu.r[1] = to;
}

/* A frequency lowered by 180 - key - fine/256 semitones. */
static void key_frequency(GbaBus *g)
{
    static const uint32_t semitone[13] = { /* 2^(31 + i/12), the last one saturated */
    0x80000000u, 0x879c7c97u, 0x8facd61eu, 0x9837f052u, 0xa14517ccu, 0xaadc0848u,
    0xb504f334u, 0xbfc886bbu, 0xcb2ff52au, 0xd744fccbu, 0xe411f03au, 0xf1a1bf39u,
    0xffffffffu
    };
    uint32_t frequency = load(g, g->cpu.r[0] + 4, 4);
    unsigned key = g->cpu.r[1] & 255, fine = g->cpu.r[2] & 255, octave = 0;
    spend(g, KEY);
    if (key > 178) {
        key = 178;
        fine = 255;
        spend(g, 2);
    }
    if (fine) spend(g, 3);
    for (; key >= 12; key -= 12) ++octave;
    uint32_t ratio = semitone[key];
    ratio += (uint32_t)(((uint64_t)(semitone[key + 1] - ratio) * fine) >> 8);
    ratio >>= 14 - octave;
    spend(g, gba_multiply_cycles(ratio, 0) - 3u);
    g->cpu.r[0] = (uint32_t)(((uint64_t)frequency * ratio) >> 32);
    g->cpu.r[1] = ratio;
    g->cpu.r[3] = 0x170;
}

/* A service that goes on with the interrupts of its caller. The stack of the
   supervisor keeps its state, as a handler may call another service. */
static void enter(GbaBus *g, uint32_t pc, uint32_t where, uint32_t state)
{
    Armv4tState *cpu = &g->cpu;
    uint32_t masked = cpu->cpsr & A4_I;
    armv4t_exception(cpu, A4_SOFTWARE, pc);
    cpu->r[13] -= 12;
    gba_store(g->iwram + (cpu->r[13] & 0x7ffc), 4, state);
    gba_store(g->iwram + ((cpu->r[13] + 4) & 0x7ffc), 4, cpu->spsr[3]);
    gba_store(g->iwram + ((cpu->r[13] + 8) & 0x7ffc), 4, cpu->r[14]);
    cpu->cpsr = (cpu->cpsr & ~(uint32_t)A4_I) | masked;
    cpu->r[15] = where;
}

static void leave(GbaBus *g)
{
    Armv4tState *cpu = &g->cpu;
    cpu->cpsr |= A4_I;
    cpu->spsr[3] = gba_load(g->iwram + ((cpu->r[13] + 4) & 0x7ffc), 4);
    cpu->r[14] = gba_load(g->iwram + ((cpu->r[13] + 8) & 0x7ffc), 4);
    cpu->r[13] += 12;
    armv4t_restore(cpu, cpu->r[14]);
}

/* Lets the cost of a service run, up to each event of the devices. */
static int burn(GbaBus *g)
{
    Armv4tState *cpu = &g->cpu;
    uint8_t *top = g->iwram + (cpu->r[13] & 0x7ffc);
    uint32_t left = gba_load(top, 4), turn = g->next - g->now;
    if (!left) return 0;
    if ((g->attention & GBA_IRQ) && !(cpu->cpsr & A4_I)) turn = 2;
    if (!turn || (int32_t)turn < 0) turn = 1;
    if (turn > left) turn = left;
    gba_store(top, 4, left - turn);
    gba_advance(g, turn);
    return 1;
}

static void begin_wait(GbaBus *g, uint32_t pc, uint32_t flags, int drop)
{
    if (drop) store(g, 0x03007ff8, 2, load(g, 0x03007ff8, 2) & ~flags);
    enter(g, pc, WAIT, flags);
    g->cpu.r[0] = 1;
    g->cpu.r[1] = flags;
    g->cpu.r[3] = 0;
    g->cpu.cpsr &= ~(uint32_t)A4_I;
}

/* The services that only compute and move memory. */
static void work(GbaBus *g, unsigned number)
{
    uint32_t *r = g->cpu.r;
    switch (number) {
    case 0x06: spend(g, DIVIDE); divide(g, r[0], r[1]); break;
    case 0x07: spend(g, DIVIDE + 3); divide(g, r[1], r[0]); break;
    case 0x08: spend(g, ROOT); root(g); break;
    case 0x09: spend(g, ARCTAN); r[0] = arctan(g, r[0]); break;
    case 0x0a: spend(g, ARCTAN2); r[0] = arctan2(g, r[0], r[1]) & 0xffff; r[3] = 0x170; break;
    case 0x0b: copy(g); break;
    case 0x0c: copy_fast(g); break;
    case 0x0d: /* the published checksum of the AGB */
        spend(g, CHECKSUM);
        r[0] = 0xbaae187f;
        r[1] = 1;
        r[3] = 0x4000;
        break;
    case 0x0e: background_matrices(g); break;
    case 0x0f: sprite_matrices(g); break;
    case 0x10: unpack_bits(g); break;
    case 0x11: case 0x12: expand_lz(g, number == 0x12); break;
    case 0x13: expand_huffman(g); break;
    case 0x14: case 0x15: expand_runs(g, number == 0x15); break;
    case 0x16: case 0x17: expand_difference(g, 1, number == 0x17); break;
    case 0x18: expand_difference(g, 2, 0); break;
    case 0x1f: key_frequency(g); break;
    }
}

/* Registers and the backup memory answer at a date: the clock runs for them. */
static int timed(uint32_t address) { return address >> 24 == 4 || address >> 24 >= 13; }

/* The BIOS reads the number of the service in the instruction. */
static void read_number(GbaBus *g, uint32_t pc) { load(g, pc + (g->cpu.cpsr & A4_T ? 0 : 2), 1); }

static void compute(GbaBus *g, unsigned number, uint32_t pc)
{
    g->credit = 0;
    read_number(g, pc);
    if (timed(g->cpu.r[0]) || timed(g->cpu.r[1])) {
        if (number > 0x0a && number != 0x0d) { work(g, number); return; }
    }
    uint32_t begin = g->now, next = g->next;
    g->next = begin + 0x7fffffff;
    work(g, number);
    uint32_t cycles = g->now - begin;
    g->now = begin;
    g->next = next;
    g->prefetch_on = 0;
    if ((int32_t)(begin + cycles - next) < 0 && !(g->attention & GBA_IRQ)) gba_advance(g, cycles);
    else enter(g, pc, BURN, cycles - 2); /* less the fetches that enter it */
}

int gba_bios_swi(void *context, Armv4tState *cpu, uint32_t number, uint32_t pc)
{
    GbaBus *g = context;
    uint32_t *r = cpu->r;
    if (!(cpu->cpsr & A4_T)) number >>= 16;
    number &= 255;
    if ((number >= 0x06 && number <= 0x18) || number == 0x1f) {
        compute(g, number, pc);
        return 1;
    }
    read_number(g, pc);
    if (number == 2 || number == 3 || number == 0x27) {
        /* Halt, Stop and CustomHalt share the BIOS sleep and return path.
           A store from the caller's PC would fail the HALTCNT BIOS guard. */
        unsigned stop = number == 0x27 ? r[2] & 0x80 : number == 3;
        gba_advance(g, number == 2 ? 33 : number == 3 ? 30 : 29);
        enter(g, pc, WOKEN, 0);
        gba_halt(g, stop);
        return 1;
    }
    gba_advance(g, CALL);
    switch (number) {
    case 0x00: case 0x26: {
        uint32_t entry = load(g, 0x03007ffa, 1) ? 0x02000000 : 0x08000000;
        clear(g, 0x03007e00, 0x200);
        start(g, entry);
        break;
    }
    case 0x01:
        spend(g, RESET - CALL);
        reset_memory(g, r[0]);
        r[1] = 0x03000000;
        r[3] = 0x170;
        break;
    case 0x04: begin_wait(g, pc, r[1] & 0x3fff, r[0] != 0); break;
    case 0x05:
        begin_wait(g, pc, 1, 1);
        break;
    case 0x19: {
        uint32_t bias = load(g, 0x04000088, 2);
        uint32_t level = bias & 0x3ff, goal = r[0] ? 0x200 : 0;
        spend(g, BIAS - CALL);
        spend(g, level > goal ? 2 : 0);
        for (; level != goal; level += level < goal ? 2 : -2u) spend(g, 61);
        store(g, 0x04000088, 2, (bias & ~0x3ffu) | goal);
        r[1] = goal;
        r[3] = 0x04000088;
        break;
    }
    case 0x25:
        /* MultiBoot: nothing answers on a link port without a cable, the
         * service returns 1.  Its duration is not modelled. */
        r[0] = 1;
        break;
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
        gba_advance(g, 8);
        cpu->r[13] -= 24;
        for (unsigned i = 0; i < 6; ++i) store(g, cpu->r[13] + 4 * i, 4, cpu->r[saved[i]]);
        cpu->r[0] = 0x04000000;
        cpu->r[14] = IRQ_RETURN;
        armv4t_jump(cpu, load(g, 0x03007ffc, 4));
        break;
    case IRQ_RETURN:
        gba_advance(g, 3);
        for (unsigned i = 0; i < 6; ++i) cpu->r[saved[i]] = load(g, cpu->r[13] + 4 * i, 4);
        cpu->r[13] += 24;
        armv4t_restore(cpu, cpu->r[14] - 4);
        break;
    case BURN:
        if (burn(g)) return A4_NEXT;
        leave(g);
        break;
    case WOKEN:
        gba_advance(g, 19);
        leave(g);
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
        gba_advance(g, 30);
        leave(g);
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
