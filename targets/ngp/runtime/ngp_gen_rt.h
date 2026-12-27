/* What the translated TLCS-900H regions (ngp_gen.c) are written against:
 * the flag materialisers, the memory that needs no device model, and the
 * guest register spill and reload.
 *
 * A region holds the current bank's XWA/XBC/XDE/XHL in r0..r3, XIX/XIY/XIZ/
 * XSP in r4..r7 and the flag byte of SR in f.  Machine time is a countdown:
 * `left` ticks remain before something other than a counter moves (a line, a
 * timer step, the sound Z80, a takeable interrupt); an instruction that
 * reaches it goes through ngp_rt_event (ngp.c), which plays that very
 * instruction's ngp_tick. */
#ifndef M0_NGP_GEN_RT_H
#define M0_NGP_GEN_RT_H
#include "ngp.h"
#if defined(__has_include)
#if __has_include("ngp_config.h")
#include "ngp_config.h"
#endif
#endif
#include <string.h>
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "the translated code assumes a little-endian host"
#endif

/* ---- flags: S 0x80, Z 0x40, H 0x10, V 0x04, N 0x02, C 0x01 ----------------------
 * The same expressions as ngp_cpu.c's add, sub, logic and INC/DEC; `f` keeps
 * the bits an operation leaves alone. */
static inline uint32_t ngp_fl_top(unsigned bits) { return 1u << (bits - 1); }

static inline uint32_t ngp_fl_parity(uint32_t v) { return !__builtin_parity(v); }

static inline uint32_t ngp_fl_add(uint32_t f, uint32_t d, uint32_t s, unsigned bits) {
    const uint64_t rc = (uint64_t)d + s;
    const uint32_t r = (uint32_t)rc & (uint32_t)(0xFFFFFFFFu >> (32 - bits));
    const uint32_t top = ngp_fl_top(bits);
    f &= bits == 32 ? ~0xC7u : ~0xD7u;
    f |= (r & top) ? 0x80u : 0;
    f |= r ? 0 : 0x40u;
    if (bits < 32) f |= (d & 15) + (s & 15) > 15 ? 0x10u : 0;
    f |= (~(d ^ s) & (r ^ d) & top) ? 0x04u : 0;
    f |= (uint32_t)(rc >> bits) & 1;
    return f;
}

static inline uint32_t ngp_fl_sub(uint32_t f, uint32_t d, uint32_t s, unsigned bits) {
    const uint32_t r = (d - s) & (uint32_t)(0xFFFFFFFFu >> (32 - bits));
    const uint32_t top = ngp_fl_top(bits);
    f &= bits == 32 ? ~0xC7u : ~0xD7u;
    f |= (r & top) ? 0x80u : 0;
    f |= r ? 0 : 0x40u;
    if (bits < 32) f |= (d & 15) < (s & 15) ? 0x10u : 0;
    f |= ((d ^ s) & (r ^ d) & top) ? 0x04u : 0;
    f |= 0x02u;
    f |= d < s ? 1u : 0;
    return f;
}

/* AND (h=0x10), XOR and OR (h=0): a long result leaves V alone */
static inline uint32_t ngp_fl_logic(uint32_t f, uint32_t r, unsigned bits, uint32_t h) {
    f &= bits == 32 ? ~0xD3u : ~0xD7u;
    f |= (r & ngp_fl_top(bits)) ? 0x80u : 0;
    f |= r ? 0 : 0x40u;
    if (bits < 32) f |= ngp_fl_parity(r) ? 0x04u : 0;
    return f | h;
}

/* INC/DEC #n on a byte register or a memory byte/word: C is left alone */
static inline uint32_t ngp_fl_inc(uint32_t f, uint32_t d, uint32_t val, unsigned bits, int dec) {
    const uint32_t mask = 0xFFFFFFFFu >> (32 - bits), top = ngp_fl_top(bits);
    const uint32_t r = (dec ? d - val : d + val) & mask;
    const uint8_t half = (uint8_t)(dec ? (d & 15) - val : (d & 15) + val);
    f &= ~0xD6u;
    f |= (r & top) ? 0x80u : 0;
    f |= r ? 0 : 0x40u;
    f |= half > 15 ? 0x10u : 0;
    f |= (dec ? (d & ~r & top) : (~d & r & top)) ? 0x04u : 0;
    return f | (dec ? 0x02u : 0);
}

/* the shifts by an immediate count (kind: RLC RRC RL RR SLA SRA SLL SRL) */
/* ADC/SBC, the carry at full width (ngp_cpu.c, carry_op) */
static inline uint32_t ngp_fl_carry(uint32_t *flags, uint32_t d, uint32_t s, unsigned bits, int sub) {
    const uint32_t mask = 0xFFFFFFFFu >> (32 - bits), top = 1u << (bits - 1), c = *flags & 1;
    const uint64_t rc = sub ? (uint64_t)d - s - c : (uint64_t)d + s + c;
    const uint32_t r = (uint32_t)rc & mask;
    uint32_t f = *flags & (bits < 32 ? ~0xD7u : ~0xC7u);
    if (r & top) f |= 0x80;
    if (!r) f |= 0x40;
    if (bits < 32 && (sub ? (d & 0xF) < (s & 0xF) + c : (d & 0xF) + (s & 0xF) + c > 0xF)) f |= 0x10;
    if ((((d ^ s) & top) != 0) == (sub != 0) && ((r ^ d) & top)) f |= 0x04;
    if (sub) f |= 0x02;
    f |= (uint32_t)(rc >> bits) & 1;
    *flags = f;
    return r;
}
static inline uint32_t ngp_fl_shift(uint32_t *flags, uint32_t v, unsigned bits, unsigned kind, unsigned count) {
    const uint32_t msb = ngp_fl_top(bits), mask = 0xFFFFFFFFu >> (32 - bits);
    uint32_t c = *flags & 1;
    for (unsigned i = 0; i < count; i++) {
        const uint32_t old = c;
        switch (kind) {
            case 0: c = (v & msb) != 0; v = ((v << 1) & mask) | c; break;
            case 1: c = v & 1; v = ((v >> 1) & mask) | (c ? msb : 0); break;
            case 2: c = (v & msb) != 0; v = ((v << 1) & mask) | old; break;
            case 3: c = v & 1; v = ((v >> 1) & mask) | (old ? msb : 0); break;
            case 4: case 6: c = (v & msb) != 0; v = (v << 1) & mask; break;
            case 5: c = v & 1; v = ((v >> 1) & mask) | (v & msb); break;
            default: c = v & 1; v = (v >> 1) & mask; break;
        }
    }
    uint32_t f = *flags & (bits == 32 ? ~0xD3u : ~0xD7u);
    f |= (v & msb) ? 0x80u : 0;
    f |= v ? 0 : 0x40u;
    if (bits < 32) f |= ngp_fl_parity(v) ? 0x04u : 0;
    *flags = f | c;
    return v;
}

/* ---- memory without a device model --------------------------------------------
 * What a device model would only store or hand back, whenever it is accessed:
 * work RAM, the cartridge window for reads, the K2GE's memories (palette,
 * sprites, the two maps, the character RAM) and, for byte reads, the joypad
 * latch ($6F82) and the raster line ($8009), which only move on an event.
 * Anything else leaves the instruction to the interpreter. */
static inline int ngp_ram_at(uint32_t a, unsigned w) { return a - 0x4000u <= 0x4000u - w; }
static inline int ngp_gfx_at(uint32_t a, unsigned w) {
    return a - 0x9000u <= 0xA000u - 0x9000u - w || a - 0xA000u <= 0x2000u - w ||
           a - 0x8200u <= 0x200u - w || a - 0x8800u <= 0x100u - w;
}
static inline uint8_t *ngp_gfx_ptr(uint32_t a) {
    if (a >= 0xA000u) return &machine.gfx.character_ram[a - 0xA000u];
    if (a >= 0x9000u) return &machine.gfx.scroll_vram[a - 0x9000u];
    if (a >= 0x8800u) return &machine.gfx.sprite_vram[a - 0x8800u];
    return &machine.gfx.palette_ram[a - 0x8200u];
}

static inline int ngp_can_read(uint32_t a, unsigned w) {
    a &= 0xFFFFFFu;
    if (__builtin_expect(ngp_ram_at(a, w), 1)) return (uint32_t)(0x6F82u - a) >= w || w == 1;
    if (a - 0x200000u < 0x200000u) return a - 0x200000u + w <= machine.rom_size;
    return ngp_gfx_at(a, w) || (a == 0x8009u && w == 1);
}
static inline int ngp_can_write(uint32_t a, unsigned w) {
    a &= 0xFFFFFFu;
    if (__builtin_expect(ngp_ram_at(a, w), 1)) return 1;
    return ngp_gfx_at(a, w);
}
/* after ngp_can_read / ngp_can_write said yes */
static inline const uint8_t *ngp_read_ptr(uint32_t a) {
    a &= 0xFFFFFFu;
    if (__builtin_expect(a - 0x4000u < 0x4000u, 1))
        return a == 0x6F82u ? &machine.buttons : &machine.ram[a - 0x4000u];
    if (a >= 0x200000u) return &machine.rom[a - 0x200000u];
    if (a == 0x8009u) return (const uint8_t *)&machine.gfx.raster_line; /* its low byte */
    return ngp_gfx_ptr(a);
}
static inline uint8_t *ngp_write_ptr(uint32_t a) {
    a &= 0xFFFFFFu;
    if (__builtin_expect(a - 0x4000u < 0x4000u, 1)) return &machine.ram[a - 0x4000u];
    return ngp_gfx_ptr(a);
}
static inline uint32_t ngp_ld8(uint32_t a) { return *ngp_read_ptr(a); }
static inline uint32_t ngp_ld16(uint32_t a) { uint16_t v; memcpy(&v, ngp_read_ptr(a), 2); return v; }
static inline uint32_t ngp_ld32(uint32_t a) { uint32_t v; memcpy(&v, ngp_read_ptr(a), 4); return v; }
#ifdef NGP_Z80_NATIVE
static inline void ngp_shared_touch(uint32_t a, unsigned w) {
    if (a - 0x7000u < 0x1000u || a + w - 1u - 0x7000u < 0x1000u) z80_ram_invalidate();
}
#else
#define ngp_shared_touch(a, w) ((void)(a), (void)(w))
#endif
static inline void ngp_st8(uint32_t a, uint32_t v) { *ngp_write_ptr(a) = (uint8_t)v; ngp_shared_touch(a, 1); }
static inline void ngp_st16(uint32_t a, uint32_t v) { const uint16_t h = (uint16_t)v; memcpy(ngp_write_ptr(a), &h, 2); ngp_shared_touch(a, 2); }
static inline void ngp_st32(uint32_t a, uint32_t v) { memcpy(ngp_write_ptr(a), &v, 4); ngp_shared_touch(a, 4); }
#ifdef NGP_PORT
/* True-port constant device accesses: ordinary RAM/gfx memory stays direct,
 * registers and K2GE/system IO go through the native read/write entries. */
static inline uint32_t ngp_gen_ld8(uint32_t a) { return ngp_can_read(a, 1) ? ngp_ld8(a) : ngp_read(a); }
static inline uint32_t ngp_gen_ld16(uint32_t a) { return ngp_can_read(a, 2) ? ngp_ld16(a) : (uint32_t)(ngp_read(a) | (ngp_read(a + 1u) << 8)); }
static inline uint32_t ngp_gen_ld32(uint32_t a) {
    if (ngp_can_read(a, 4)) return ngp_ld32(a);
    return (uint32_t)ngp_read(a) | ((uint32_t)ngp_read(a + 1u) << 8) |
           ((uint32_t)ngp_read(a + 2u) << 16) | ((uint32_t)ngp_read(a + 3u) << 24);
}
static inline void ngp_gen_st8(uint32_t a, uint32_t v) { if (ngp_can_write(a, 1)) ngp_st8(a, v); else ngp_write(a, (uint8_t)v); }
static inline void ngp_gen_st16(uint32_t a, uint32_t v) { if (ngp_can_write(a, 2)) ngp_st16(a, v); else ngp_write16(a, (uint16_t)v); }
static inline void ngp_gen_st32(uint32_t a, uint32_t v) { if (ngp_can_write(a, 4)) ngp_st32(a, v); else ngp_write32(a, v); }
#endif

/* ---- guest registers ----------------------------------------------------------- */
#define NGP_REGS uint32_t r0, r1, r2, r3, r4, r5, r6, r7, f, *bank
#define NGP_LOAD() do { \
    bank = machine.cpu.bank[(machine.cpu.sr >> 8) & 3]; \
    r0 = bank[0]; r1 = bank[1]; r2 = bank[2]; r3 = bank[3]; \
    r4 = machine.cpu.gpr[0]; r5 = machine.cpu.gpr[1]; r6 = machine.cpu.gpr[2]; r7 = machine.cpu.gpr[3]; \
    f = machine.cpu.sr & 0xFF; \
} while (0)
#define NGP_SPILL(next) do { \
    bank[0] = r0; bank[1] = r1; bank[2] = r2; bank[3] = r3; \
    machine.cpu.gpr[0] = r4; machine.cpu.gpr[1] = r5; machine.cpu.gpr[2] = r6; machine.cpu.gpr[3] = r7; \
    machine.cpu.sr = (uint16_t)((machine.cpu.sr & 0xFF00) | (f & 0xFF)); \
    machine.cpu.pc = (next); \
} while (0)

#endif
