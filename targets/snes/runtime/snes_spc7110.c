/* Epson SPC7110, after fullsnes' "SNES Cart SPC7110": the data ROM's three
 * banked windows, its sequential reader, the multiplier/divider and the
 * context-modelled arithmetic decompressor.  The RTC-4513 that one board
 * adds is in snes_rtc.c.  Every operation completes at once: the real
 * durations are unknown. */
#include "snes.h"
#include <string.h>

#define REG(at) (machine.spc7110.reg[(at) - 0x4800])

enum { PROGRAM_BYTES = 0x100000 };

void snes_spc7110_reset(void) {
    memset(&machine.spc7110, 0, sizeof machine.spc7110);
    REG(0x4832) = 1;
    REG(0x4833) = 2;
}

/* an offset of the data ROM, mirrored over its size, to the image's */
static int32_t data_index(uint32_t at) {
    if (machine.cpu.rom_bytes <= PROGRAM_BYTES) return -1;
    const uint32_t size = machine.cpu.rom_bytes - PROGRAM_BYTES;
    at &= 0xffffff;
    while (at >= size) at -= size;
    return (int32_t)(PROGRAM_BYTES + at);
}
static uint8_t data_byte(uint32_t at) {
    const int32_t index = data_index(at);
    return index < 0 ? 0 : machine.cpu.rom[index];
}

int snes_spc7110_window(uint32_t at) {
    const unsigned bank = at >> 16, off = at & 0xffff;
    if (!machine.spc7110_attached) return 0;
    if (bank & 0x40) return bank >= 0xc0 || bank == 0x50;
    return (off >= 0x4800 && off <= 0x4842) || off >= 0x6000;
}

int32_t snes_spc7110_rom_index(uint32_t at) {
    const unsigned bank = at >> 16;
    if (bank >= 0xd0) return data_index((uint32_t)(REG(0x4830 + ((bank >> 4) & 3)) & 7) << 20 | (at & 0xfffff));
    if (bank < 0xc0 && ((bank & 0x40) || !(at & 0x8000))) return -1;
    at &= 0xfffff;
    return at < machine.cpu.rom_bytes ? (int32_t)at : -1;
}
uint8_t snes_spc7110_rom_read(uint32_t at) {
    const int32_t index = snes_spc7110_rom_index(at);
    return index < 0 ? machine.cpu.mdr : machine.cpu.rom[index];
}

uint8_t snes_spc7110_sram_read(uint32_t at) {
    return REG(0x4830) & 0x80 ? machine.sram[at & 0x1fff] : machine.cpu.mdr;
}
void snes_spc7110_sram_write(uint32_t at, uint8_t v) {
    if (!(REG(0x4830) & 0x80)) return;
    machine.sram[at & 0x1fff] = v;
    machine.sram_dirty = 1;
}

/* --- the decompressor -------------------------------------------------- */

static const uint8_t probability[53] = {
    90, 37, 17, 8, 3, 1, 90, 63, 44, 32, 23, 17, 12, 9, 7, 5, 4, 3, 2,
    90, 72, 58, 46, 38, 31, 25, 21, 17, 14, 11, 9, 8, 7, 5, 4, 4, 3, 2,
    2, 88, 77, 67, 59, 52, 46, 41, 37, 86, 79, 71, 65, 60, 55};
static const uint8_t after_less[53] = {
    1, 6, 8, 10, 12, 15, 7, 19, 21, 22, 23, 25, 26, 28, 29, 31, 32, 34, 35,
    20, 39, 40, 42, 44, 45, 46, 25, 26, 26, 27, 28, 29, 30, 31, 33, 33, 34, 35,
    36, 39, 47, 48, 49, 50, 51, 44, 45, 47, 47, 48, 49, 50, 51};
static const uint8_t after_more[53] = {
    1, 2, 3, 4, 5, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 5,
    20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38,
    5, 40, 41, 42, 43, 44, 45, 46, 24, 48, 49, 50, 51, 52, 43};

static uint8_t stream_byte(snes_spc7110_t *s) { return data_byte(s->source++); }

/* one bit under a context, appended to the bits decoded so far */
static unsigned decode(snes_spc7110_t *s, unsigned context, unsigned decoded) {
    const unsigned state = s->state[context], chance = probability[state];
    unsigned bit = s->invert[context];
    s->top = (uint8_t)(s->top - chance);
    if (s->value >> 8 > s->top) { /* the less probable symbol */
        s->value = (uint16_t)(s->value - ((s->top + 1u) << 8));
        s->top = (uint8_t)(chance - 1);
        if (s->top > 79) s->invert[context] ^= 1;
        bit ^= 1;
        s->state[context] = after_less[state];
    } else if (s->top <= 126) s->state[context] = after_more[state];
    while (s->top <= 126) {
        if (!s->bits) { s->value |= stream_byte(s); s->bits = 8; }
        s->top = (uint8_t)(s->top << 1 | 1);
        s->value = (uint16_t)(s->value << 1);
        --s->bits;
    }
    return decoded << 1 | bit;
}

static void to_front(uint8_t *order, uint8_t colour) {
    unsigned at = 0;
    while (at < 15 && order[at] != colour) ++at;
    for (; at; --at) order[at] = order[at - 1];
    order[0] = colour;
}
/* a pixel is a rank among the colours, its three neighbours' first */
static void pixel(snes_spc7110_t *s, uint8_t a, uint8_t b, unsigned width, unsigned rank) {
    uint8_t order[16];
    to_front(s->order, a);
    memcpy(order, s->order, sizeof order);
    to_front(order, s->corner);
    to_front(order, b);
    to_front(order, a);
    s->pixels = s->pixels << width | order[rank];
    s->corner = b;
}
static unsigned likeness(unsigned a, unsigned b, unsigned c) {
    return a == b ? b != c : b == c ? 2 : a == c ? 3 : 4;
}
static uint8_t plane(uint32_t pixels, unsigned bit, unsigned width) {
    unsigned out = 0;
    for (unsigned i = 0; i < 8; ++i) out |= ((pixels >> (i * width + bit)) & 1u) << i;
    return (uint8_t)out;
}

static uint8_t decompress(snes_spc7110_t *s) {
    const unsigned at = s->count;
    s->count = (at + 1) & 31;
    if (s->mode == 0) {
        for (unsigned base = 0; base < 30; base += 15) {
            unsigned v = 0;
            for (unsigned i = 0; i < 4; ++i) v = decode(s, base + (1u << i) - 1 + v, v);
            s->pixels = s->pixels << 4 ^ ((s->pixels >> 12 ^ v) & 15);
        }
        return (uint8_t)s->pixels;
    }
    if (s->mode == 1) {
        if (at & 1) return s->planes[0];
        for (unsigned i = 0; i < 8; ++i) {
            const uint8_t a = (s->pixels >> 2) & 3, b = (s->pixels >> 14) & 3;
            const unsigned like = likeness(a, b, s->corner);
            unsigned v = decode(s, like, 0);
            v = decode(s, like * 2 + 5 + v, v);
            pixel(s, a, b, 2, v);
        }
        s->planes[0] = plane(s->pixels, 0, 2);
        return plane(s->pixels, 1, 2);
    }
    if (at & 16) return s->planes[at & 15];
    if (at & 1) return s->plane1;
    for (unsigned i = 0; i < 8; ++i) {
        static const uint8_t last[15] = {0, 0, 0, 15, 17, 19, 21, 23, 25, 25, 25, 25, 25, 27, 29};
        const uint8_t a = s->pixels & 15, b = (s->pixels >> 28) & 15;
        const unsigned first = decode(s, 0, 0);
        unsigned v = decode(s, first + 1, first);
        const unsigned context = first ? v + 11 : likeness(a, b, s->corner) + 3 + v * 5;
        v = decode(s, context, v);
        v = decode(s, last[context] + (v & 1), v);
        pixel(s, a, b, 4, v);
    }
    s->plane1 = plane(s->pixels, 2, 4);
    s->planes[at & 14] = plane(s->pixels, 1, 4);
    s->planes[(at & 14) + 1] = plane(s->pixels, 0, 4);
    return plane(s->pixels, 3, 4);
}

static void decompress_start(snes_spc7110_t *s) {
    const uint32_t entry = ((uint32_t)REG(0x4803) << 16 | REG(0x4802) << 8 | REG(0x4801)) +
                           REG(0x4804) * 4u;
    s->mode = data_byte(entry) & 3;
    s->source = (uint32_t)data_byte(entry + 1) << 16 | data_byte(entry + 2) << 8 | data_byte(entry + 3);
    memset(s->state, 0, sizeof s->state);
    memset(s->invert, 0, sizeof s->invert);
    for (unsigned i = 0; i < 16; ++i) s->order[i] = (uint8_t)i;
    s->pixels = 0;
    s->count = s->corner = s->bits = 0;
    s->top = 255;
    s->value = (uint16_t)(stream_byte(s) << 8);
    /* the start offset counts rows of eight pixels, and only when asked for */
    if (REG(0x480b) & 2)
        for (unsigned skip = (unsigned)(REG(0x4806) << 8 | REG(0x4805)); skip; --skip) {
            decompress(s); /* the first byte of a row decodes the whole row */
            s->count = 0;  /* a tile starts at the row the offset names */
        }
    REG(0x480c) = 0x80;
}

/* --- the sequential reader --------------------------------------------- */

static uint32_t pointer(void) { return (uint32_t)REG(0x4813) << 16 | REG(0x4812) << 8 | REG(0x4811); }
static void pointer_set(uint32_t v) {
    REG(0x4811) = (uint8_t)v; REG(0x4812) = (uint8_t)(v >> 8); REG(0x4813) = (uint8_t)(v >> 16);
}
static uint32_t offset_wide(void) {
    const uint16_t v = (uint16_t)(REG(0x4815) << 8 | REG(0x4814));
    return REG(0x4818) & 8 ? (uint32_t)(int32_t)(int16_t)v : v;
}

static uint8_t reader_next(void) {
    const unsigned mode = REG(0x4818);
    const uint8_t v = data_byte(pointer() + (mode & 2 ? offset_wide() : 0));
    uint32_t step = 1;
    if (mode & 1) {
        const uint16_t raw = (uint16_t)(REG(0x4817) << 8 | REG(0x4816));
        step = mode & 4 ? (uint32_t)(int32_t)(int16_t)raw : raw;
    }
    if (mode & 16) {
        const uint32_t moved = (uint32_t)(REG(0x4815) << 8 | REG(0x4814)) + step;
        REG(0x4814) = (uint8_t)moved; REG(0x4815) = (uint8_t)(moved >> 8);
    } else pointer_set(pointer() + step);
    return v;
}

/* --- the multiplier and the divider ------------------------------------ */

static uint32_t alu32(unsigned at) {
    return (uint32_t)REG(at + 3) << 24 | (uint32_t)REG(at + 2) << 16 | REG(at + 1) << 8 | REG(at);
}
static void result_set(uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) REG(0x4828 + i) = (uint8_t)(v >> i * 8);
}
static void multiply(void) {
    const uint16_t a = (uint16_t)alu32(0x4820), b = (uint16_t)(REG(0x4825) << 8 | REG(0x4824));
    result_set(REG(0x482e) & 1 ? (uint32_t)((int32_t)(int16_t)a * (int16_t)b) : (uint32_t)a * b);
}
static void divide(void) {
    uint32_t left = alu32(0x4820), right = (uint32_t)(REG(0x4827) << 8 | REG(0x4826)), rest = 0;
    const uint32_t given = left;
    const int is_signed = REG(0x482e) & 1;
    const int minus_left = is_signed && (left >> 31), minus_right = is_signed && (right & 0x8000);
    if (!right) left = 0, rest = given;
    else {
        if (minus_left) left = 0u - left;
        if (minus_right) right = 0x10000u - right;
        for (unsigned i = 0; i < 32; ++i) {
            rest = rest << 1 | left >> 31;
            left <<= 1;
            if (rest >= right) { rest -= right; left |= 1; }
        }
        if (minus_left != minus_right) left = 0u - left;
        if (minus_left) rest = 0u - rest;
    }
    result_set(left);
    REG(0x482c) = (uint8_t)rest;
    REG(0x482d) = (uint8_t)(rest >> 8);
}

/* --- the registers ----------------------------------------------------- */

uint8_t snes_spc7110_io_read(uint16_t at) {
    snes_spc7110_t *s = &machine.spc7110;
    if (at == 0x4800) {
        const unsigned left = (unsigned)(REG(0x480a) << 8 | REG(0x4809)) - 1u;
        REG(0x4809) = (uint8_t)left;
        REG(0x480a) = (uint8_t)(left >> 8);
        return REG(0x480c) ? decompress(s) : 0;
    }
    if (at == 0x4810) return s->reading ? reader_next() : 0;
    if (at == 0x481a) {
        if (!s->reading) return 0;
        const uint32_t from = pointer() + offset_wide();
        if ((REG(0x4818) & 0x60) == 0x60) pointer_set(from);
        return data_byte(from);
    }
    return REG(at);
}

void snes_spc7110_io_write(uint16_t at, uint8_t v) {
    snes_spc7110_t *s = &machine.spc7110;
    if (at == 0x480c || (at >= 0x4828 && at <= 0x482d) || at == 0x482f) return; /* results */
    REG(at) = v;
    switch (at) {
    case 0x4806: decompress_start(s); break;
    case 0x4813: if (v) s->reading = 1; break;
    case 0x4814: case 0x4815:
        s->offset_seen |= (uint8_t)(1u << (at & 1));
        if (s->offset_seen != 3) break;
        s->offset_seen = 0;
        if ((REG(0x4818) & 0x60) == 0x40) pointer_set(pointer() + offset_wide());
        else if ((REG(0x4818) & 0x60) == 0x20)
            pointer_set(pointer() + (REG(0x4818) & 8 ? (uint32_t)(int32_t)(int8_t)REG(0x4814) : REG(0x4814)));
        break;
    case 0x4818: s->offset_seen = 0; break;
    case 0x4825: multiply(); break;
    case 0x4827: divide(); break;
    case 0x482e: for (unsigned i = 0x4820; i < 0x482e; ++i) REG(i) = 0; break;
    default: break;
    }
}
