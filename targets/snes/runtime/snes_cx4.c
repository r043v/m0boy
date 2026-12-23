/* Capcom Cx4 (Hitachi HG51B169), after fullsnes' "SNES Cart Capcom CX4": a
 * 24-bit processor that runs 16-bit instructions from the cartridge ROM.
 * Its 1024-word constant ROM is a set of plain function tables, computed
 * into snes_cx4_rom.inc by tools/snes_cx4_rom.py.
 *
 * The real instruction timing is unknown: one instruction per 20 MHz clock
 * here.  Opcodes and operands fullsnes lists as unknown do nothing. */
#include "snes.h"
#include <string.h>

static const uint32_t constant_rom[1024] = {
#include "snes_cx4_rom.inc"
};
static const uint32_t constants[16] = {
    0x000000, 0xffffff, 0x00ff00, 0xff0000, 0x00ffff, 0xffff00, 0x800000, 0x7fffff,
    0x008000, 0x007fff, 0xff7fff, 0xffff7f, 0x010000, 0xfeffff, 0x000100, 0x00feff};
enum { WORD = 0xffffff, SIGN = 0x800000 };

/* offsets in the $7F40 register block */
enum { DMA_SOURCE = 0x00, DMA_LENGTH = 0x03, DMA_TARGET = 0x05, DMA_START = 0x07,
       PROGRAM = 0x09, PAGE = 0x0d, START = 0x0f, STATUS = 0x1e };

void snes_cx4_reset(void) { memset(&machine.cx4, 0, sizeof machine.cx4); }

int snes_cx4_window(uint32_t at) {
    return machine.cx4_attached && !(at & 0x400000) && (at & 0xe000) == 0x6000;
}

static uint32_t rom_linear(uint32_t at) { return (at & 0x7f0000) >> 1 | (at & 0x7fff); }
static uint8_t rom_byte(uint32_t linear) {
    return linear < machine.cpu.rom_bytes ? machine.cpu.rom[linear] : 0;
}
static uint8_t ram_load(uint32_t at) { at &= 0xfff; return at < 0xc00 ? machine.cx4.ram[at] : 0; }
static void ram_store(uint32_t at, uint8_t v) { at &= 0xfff; if (at < 0xc00) machine.cx4.ram[at] = v; }

static uint32_t load(const snes_cx4_t *c, unsigned from) {
    if (from >= 0x60 && from < 0x70) return c->r[from & 15];
    if (from >= 0x50 && from < 0x60) return constants[from & 15];
    switch (from) {
    case 0x00: return c->a;
    case 0x01: return c->mh;
    case 0x02: return c->ml;
    case 0x03: return c->ext_data;
    case 0x08: return c->rom_data;
    case 0x0c: return c->ram_data;
    case 0x13: return c->ext_at;
    case 0x1c: return c->ram_at;
    case 0x2e: return rom_byte(rom_linear(c->ext_at));
    default: return 0;
    }
}
static void store(snes_cx4_t *c, unsigned to, uint32_t v) {
    if (to >= 0x60 && to < 0x70) { c->r[to & 15] = v; return; }
    switch (to) {
    case 0x00: c->a = v; break;
    case 0x01: c->mh = v; break;
    case 0x02: c->ml = v; break;
    case 0x03: c->ext_data = v; break;
    case 0x08: c->rom_data = v; break;
    case 0x0c: c->ram_data = v; break;
    case 0x13: c->ext_at = v; break;
    case 0x1c: c->ram_at = v; break;
    default: break;
    }
}

static uint32_t result(snes_cx4_t *c, uint32_t v) {
    v &= WORD;
    c->zero = !v;
    c->negative = (v & SIGN) != 0;
    return v;
}
static uint32_t subtract(snes_cx4_t *c, uint32_t left, uint32_t right) {
    c->carry = left >= right; /* cleared on borrow */
    return result(c, left - right);
}
static int32_t extended(uint32_t v) { return (int32_t)(v << 8) >> 8; }

static void jump(snes_cx4_t *c, unsigned op) {
    c->pc = (uint32_t)(op & 0x200 ? c->page : c->pc >> 8) << 8 | (op & 0xff);
}

static void execute(int32_t budget) {
    snes_cx4_t *c = &machine.cx4;
    const uint8_t *reg = c->reg;
    const uint32_t base = rom_linear((uint32_t)reg[PROGRAM + 2] << 16 | reg[PROGRAM + 1] << 8 | reg[PROGRAM]);
    static const uint8_t scale[4] = {0, 1, 8, 16};
    while (c->running && budget-- > 0) {
        const uint32_t at = base + c->pc * 2;
        const unsigned op = rom_byte(at) | rom_byte(at + 1) << 8;
        c->pc = (c->pc + 1) & 0x7fffff;
        const unsigned group = op >> 10, sel = (op >> 8) & 3, low = op & 0xff;
        /* bit 10 chooses the immediate over the operand, in every group that has one */
        const uint32_t value = group & 1 ? low : load(c, low);
        const uint32_t scaled = (c->a << scale[sel]) & WORD;
        const unsigned count = value & 31;
        switch (group) {
        case 0x02: jump(c, op); break;
        case 0x03: if (c->zero) jump(c, op); break;
        case 0x04: if (c->carry) jump(c, op); break;
        case 0x05: if (c->negative) jump(c, op); break;
        case 0x09: {
            const unsigned flag = sel == 1 ? c->carry : sel == 2 ? c->zero : sel == 3 ? c->negative : 2;
            if (flag == (op & 1)) ++c->pc;
            break;
        }
        case 0x0a: case 0x0b: case 0x0c: case 0x0d:
            if (group == 0x0a || (group == 0x0b && c->zero) || (group == 0x0c && c->carry) ||
                (group == 0x0d && c->negative)) {
                c->stack[c->sp] = c->pc;
                c->sp = (c->sp + 1) & 15;
                jump(c, op);
            }
            break;
        case 0x0f: c->sp = (c->sp - 1) & 15; c->pc = c->stack[c->sp]; break;
        case 0x10: c->ext_at = (c->ext_at + 1) & WORD; break;
        case 0x12: case 0x13: subtract(c, value, scaled); break;
        case 0x14: case 0x15: subtract(c, scaled, value); break;
        case 0x16:
            if (sel == 1) c->a = result(c, (uint32_t)(int32_t)(int8_t)c->a);
            else if (sel == 2) c->a = result(c, (uint32_t)(int32_t)(int16_t)c->a);
            break;
        case 0x18: case 0x19:
            if (sel == 0) c->a = value;
            else if (sel == 1 && group == 0x18) c->ext_data = value;
            else if (sel == 3) c->page = (uint16_t)(value & 0x7fff);
            break;
        case 0x1a: case 0x1b:
            if (sel < 3) {
                const unsigned shift = sel * 8;
                const uint8_t v = ram_load(group == 0x1a ? value : c->ram_at + low);
                c->ram_data = (c->ram_data & ~(0xffu << shift)) | (uint32_t)v << shift;
            }
            break;
        case 0x1c: c->rom_data = constant_rom[value & 0x3ff]; break;
        case 0x1e: case 0x1f:
            c->page = (uint16_t)(op & 0x100 ? (c->page & 0xff) | (value & 0x7f) << 8
                                            : (c->page & 0x7f00) | (value & 0xff));
            break;
        case 0x20: case 0x21: {
            const uint32_t sum = scaled + value;
            c->carry = sum > WORD;
            c->a = result(c, sum);
            break;
        }
        case 0x22: case 0x23: c->a = subtract(c, value, scaled); break;
        case 0x24: case 0x25: c->a = subtract(c, scaled, value); break;
        case 0x26: case 0x27: {
            const int64_t product = (int64_t)extended(c->a) * extended(value);
            c->ml = (uint32_t)product & WORD;
            c->mh = (uint32_t)((uint64_t)product >> 24) & WORD;
            break;
        }
        case 0x2a: case 0x2b: c->a = result(c, scaled ^ value); break;
        case 0x2c: case 0x2d: c->a = result(c, scaled & value); break;
        case 0x2e: case 0x2f: c->a = result(c, scaled | value); break;
        case 0x30: case 0x31: c->a = result(c, c->a >> count); break;
        case 0x32: case 0x33: c->a = result(c, (uint32_t)(extended(c->a) >> count)); break;
        case 0x34: case 0x35: {
            const unsigned turn = count >= 24 ? count - 24 : count;
            c->a = result(c, c->a >> turn | c->a << (24 - turn));
            break;
        }
        case 0x36: case 0x37: c->a = result(c, count < 24 ? c->a << count : 0); break;
        case 0x38: store(c, low, c->a); break;
        case 0x3a: case 0x3b:
            if (sel < 3) ram_store(group == 0x3a ? value : c->ram_at + low, (uint8_t)(c->ram_data >> sel * 8));
            break;
        case 0x3c: { const uint32_t old = c->a; c->a = value; store(c, low, old); break; }
        case 0x3f: c->running = 0; break;
        default: break; /* nop, "finish", and what fullsnes leaves blank */
        }
    }
}

void snes_cx4_run(uint64_t master) {
    snes_cx4_t *c = &machine.cx4;
    if (master < c->at) c->at = master; /* the S-CPU's 32-bit clock wrapped */
    if (master == c->at) return;
    uint64_t span = master - c->at;
    c->at = master;
    if (!c->running) return;
    if (span > 1u << 20) span = 1u << 20;
    const uint64_t credit = span * 61028u + c->credit; /* 20 MHz over 21.477, 16.16 */
    c->credit = (uint16_t)credit;
    execute((int32_t)(credit >> 16));
}

uint8_t snes_cx4_read(uint32_t at) {
    const snes_cx4_t *c = &machine.cx4;
    const unsigned off = at & 0x1fff;
    if (off < 0xc00) return c->ram[off];
    if (off >= 0x1f80 && off < 0x1fb0) {
        unsigned index = 0, byte = off - 0x1f80;
        while (byte >= 3) { byte -= 3; ++index; }
        return (uint8_t)(c->r[index] >> byte * 8);
    }
    if (off < 0x1f40 || off >= 0x1f80) return 0;
    return off - 0x1f40 == STATUS ? (uint8_t)(c->running << 6) : c->reg[off - 0x1f40];
}

void snes_cx4_write(uint32_t at, uint8_t v) {
    snes_cx4_t *c = &machine.cx4;
    const unsigned off = at & 0x1fff;
    if (off < 0xc00) { c->ram[off] = v; return; }
    if (off >= 0x1f80 && off < 0x1fb0) {
        unsigned index = 0, byte = off - 0x1f80;
        while (byte >= 3) { byte -= 3; ++index; }
        c->r[index] = (c->r[index] & ~(0xffu << byte * 8)) | (uint32_t)v << byte * 8;
        return;
    }
    if (off < 0x1f40 || off >= 0x1f80) return;
    uint8_t *reg = c->reg;
    reg[off - 0x1f40] = v;
    if (off - 0x1f40 == DMA_START && !v) {
        const uint32_t from = rom_linear((uint32_t)reg[DMA_SOURCE + 2] << 16 |
                                         reg[DMA_SOURCE + 1] << 8 | reg[DMA_SOURCE]);
        const unsigned to = reg[DMA_TARGET] | (reg[DMA_TARGET + 1] & 0x1f) << 8;
        const unsigned length = reg[DMA_LENGTH] | reg[DMA_LENGTH + 1] << 8;
        for (unsigned i = 0; i < length && to + i < 0xc00; ++i) c->ram[to + i] = rom_byte(from + i);
    } else if (off - 0x1f40 == START && !c->running) {
        c->pc = (uint32_t)(reg[PAGE] | (reg[PAGE + 1] & 0x7f) << 8) << 8 | v;
        c->running = 1;
    }
}
