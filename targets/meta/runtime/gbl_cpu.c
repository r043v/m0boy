/*
 * gbl CPU: flag helpers shared with generated code, and the fallback
 * interpreter used for code the recompiler did not cover (RAM code, data
 * driven jumps nobody exercised during profiling, etc.).
 */
#include "gbl.h"
#include "gbl_config.h"
#include "gbl_internal.h"

#include <stddef.h>

/* Offsets used by gbl_core_asm.S and gbl_interp_asm.S. */
_Static_assert(offsetof(gbl_cpu_t, sp) == 6 && offsetof(gbl_cpu_t, a) == 10 &&
               offsetof(gbl_cpu_t, zr) == 11 && offsetof(gbl_cpu_t, cf) == 12 &&
               offsetof(gbl_cpu_t, hf) == 13 && offsetof(gbl_cpu_t, nf) == 14 &&
               offsetof(gbl_cpu_t, bc) == 0 && offsetof(gbl_cpu_t, de) == 2 &&
               offsetof(gbl_cpu_t, hl) == 4 && offsetof(gbl_cpu_t, pc) == 8 &&
               offsetof(gbl_cpu_t, ime) == 15 && offsetof(gbl_cpu_t, cyc) == 20 &&
               offsetof(gbl_cpu_t, next_evt) == 24,
               "gbl_cpu_t layout");

/* ---- flag helpers --------------------------------------------------------- */

#if !(GBL_CORE_ASM && defined(__ARM_ARCH_6M__)) /* else gbl_core_asm.S */
void gbl_add(uint8_t v) {
    uint32_t a = gbr.a, r = a + v;
    gbr.hf = ((a & 0xF) + (v & 0xF)) > 0xF;
    gbr.cf = r > 0xFF;
    gbr.nf = 0;
    gbr.a = gbr.zr = (uint8_t)r;
}

void gbl_adc(uint8_t v) {
    uint32_t a = gbr.a, c = gbr.cf, r = a + v + c;
    gbr.hf = ((a & 0xF) + (v & 0xF) + c) > 0xF;
    gbr.cf = r > 0xFF;
    gbr.nf = 0;
    gbr.a = gbr.zr = (uint8_t)r;
}

void gbl_sub(uint8_t v) {
    uint32_t a = gbr.a;
    gbr.hf = (a & 0xF) < (v & 0xFu);
    gbr.cf = a < v;
    gbr.nf = 1;
    gbr.a = gbr.zr = (uint8_t)(a - v);
}

void gbl_sbc(uint8_t v) {
    uint32_t a = gbr.a, c = gbr.cf;
    gbr.hf = (a & 0xF) < (v & 0xFu) + c;
    gbr.cf = a < v + c;
    gbr.nf = 1;
    gbr.a = gbr.zr = (uint8_t)(a - v - c);
}

void gbl_cp(uint8_t v) {
    uint32_t a = gbr.a;
    gbr.hf = (a & 0xF) < (v & 0xFu);
    gbr.cf = a < v;
    gbr.nf = 1;
    gbr.zr = (uint8_t)(a - v);
}

uint8_t gbl_inc(uint8_t v) {
    uint8_t r = (uint8_t)(v + 1);
    gbr.hf = (v & 0xF) == 0xF;
    gbr.nf = 0;
    gbr.zr = r;
    return r;
}

uint8_t gbl_dec(uint8_t v) {
    uint8_t r = (uint8_t)(v - 1);
    gbr.hf = (v & 0xF) == 0;
    gbr.nf = 1;
    gbr.zr = r;
    return r;
}
#endif

void gbl_addhl(uint16_t v) {
    uint32_t hl = gbr.hl, r = hl + v;
    gbr.hf = ((hl & 0xFFF) + (v & 0xFFFu)) > 0xFFF;
    gbr.cf = r > 0xFFFF;
    gbr.nf = 0;
    gbr.hl = (uint16_t)r;
}

uint16_t gbl_spofs(uint8_t v) {
    uint32_t sp = gbr.sp;
    gbr.hf = ((sp & 0xF) + (v & 0xFu)) > 0xF;
    gbr.cf = ((sp & 0xFF) + v) > 0xFF;
    gbr.nf = 0;
    gbr.zr = 1;
    return (uint16_t)(sp + (int8_t)v);
}

void gbl_daa(void) {
    uint32_t a = gbr.a;
    if (!gbr.nf) {
        if (gbr.cf || a > 0x99) { a += 0x60; gbr.cf = 1; }
        if (gbr.hf || (a & 0x0F) > 0x09) a += 0x06;
    } else {
        if (gbr.cf) a -= 0x60;
        if (gbr.hf) a -= 0x06;
    }
    gbr.hf = 0;
    gbr.a = gbr.zr = (uint8_t)a;
}

uint8_t gbl_cbop(uint8_t op, uint8_t v) {
    uint32_t r, c;
    switch ((op >> 3) & 7) {
    case 0: c = v >> 7; r = (uint32_t)(v << 1) | c; break;             /* RLC */
    case 1: c = v & 1; r = (uint32_t)(v >> 1) | (c << 7); break;       /* RRC */
    case 2: c = v >> 7; r = (uint32_t)(v << 1) | gbr.cf; break;        /* RL */
    case 3: c = v & 1; r = (uint32_t)(v >> 1) | ((uint32_t)gbr.cf << 7); break; /* RR */
    case 4: c = v >> 7; r = (uint32_t)v << 1; break;                   /* SLA */
    case 5: c = v & 1; r = (uint32_t)(v >> 1) | (v & 0x80u); break;    /* SRA */
    case 6: c = 0; r = (uint32_t)(v >> 4) | ((uint32_t)v << 4); break; /* SWAP */
    default: c = v & 1; r = (uint32_t)v >> 1; break;                   /* SRL */
    }
    gbr.cf = (uint8_t)c;
    gbr.hf = 0;
    gbr.nf = 0;
    gbr.zr = (uint8_t)r;
    return (uint8_t)r;
}

uint8_t gbl_getf(void) {
    return (uint8_t)((gbr.zr ? 0 : 0x80) | (gbr.nf << 6) | (gbr.hf << 5) | (gbr.cf << 4));
}

void gbl_setf(uint8_t f) {
    gbr.zr = (uint8_t)!(f & 0x80);
    gbr.nf = (f >> 6) & 1;
    gbr.hf = (f >> 5) & 1;
    gbr.cf = (f >> 4) & 1;
}

/* ---- interpreter ---------------------------------------------------------- */

/* The SM83 cycle table lives in gbl_cycles.h, shared with the recompiler's
 * emitter; here it also serves the assembly interpreter (gbl_interp_asm.S). */
#include "gbl_cycles.h"
#define cyc_main gbl_cyc_main

static uint8_t *const regp[8] = {&gbr.b, &gbr.c, &gbr.d, &gbr.e, &gbr.h, &gbr.l, 0, &gbr.a};

static inline uint8_t get_r(uint32_t i) { return i == 6 ? gbl_rd(gbr.hl) : *regp[i]; }
static inline void set_r(uint32_t i, uint8_t v) { if (i == 6) gbl_wr(gbr.hl, v); else *regp[i] = v; }

static inline int cond(uint32_t op) {
    switch ((op >> 3) & 3) {
    case 0: return gbr.zr != 0;
    case 1: return gbr.zr == 0;
    case 2: return !gbr.cf;
    default: return gbr.cf;
    }
}

static inline uint16_t rr_get(uint32_t i) {
    switch (i) { case 0: return gbr.bc; case 1: return gbr.de; case 2: return gbr.hl; default: return gbr.sp; }
}
static inline void rr_set(uint32_t i, uint16_t v) {
    switch (i) { case 0: gbr.bc = v; break; case 1: gbr.de = v; break; case 2: gbr.hl = v; break; default: gbr.sp = v; break; }
}

static inline void alu(uint32_t op, uint8_t v) {
    switch (op & 7) {
    case 0: gbl_add(v); break;
    case 1: gbl_adc(v); break;
    case 2: gbl_sub(v); break;
    case 3: gbl_sbc(v); break;
    case 4: gbr.a &= v; gbr.zr = gbr.a; gbr.nf = 0; gbr.hf = 1; gbr.cf = 0; break;
    case 5: gbr.a ^= v; gbr.zr = gbr.a; gbr.nf = 0; gbr.hf = 0; gbr.cf = 0; break;
    case 6: gbr.a |= v; gbr.zr = gbr.a; gbr.nf = 0; gbr.hf = 0; gbr.cf = 0; break;
    default: gbl_cp(v); break;
    }
}

#if GBL_STACK_TIMING && !GBL_INTERP_ASM
#define STACK_T 1
/* Reference/host mode (the device's asm push/pop ignore it): the two stack
 * writes of PUSH/CALL/RST land in the last two M-cycles (+8/+12 of 16 for
 * PUSH and RST, +16/+20 of 24 for CALL), as on the DMG.  The caller has
 * charged the instruction up to the first write; 8 cycles remain. */
static void push_timed(uint16_t v) {
    gbr.sp = (uint16_t)(gbr.sp - 1);
    gbl_wr(gbr.sp, (uint8_t)(v >> 8));
    gbr.cyc += 4;
    gbr.sp = (uint16_t)(gbr.sp - 1);
    gbl_wr(gbr.sp, (uint8_t)v);
    gbr.cyc += 4;
}
static const uint8_t push_class[256] = {
    [0xC5]=1,[0xD5]=1,[0xE5]=1,[0xF5]=1,[0xCD]=1,
    [0xC7]=1,[0xCF]=1,[0xD7]=1,[0xDF]=1,[0xE7]=1,[0xEF]=1,[0xF7]=1,[0xFF]=1,
};
/* Stack reads likewise: lo at the first, hi at the second M-cycle of the
 * access; `after` is what is left to charge once both are done. */
static uint16_t pop_timed(uint32_t after) {
    uint16_t lo = gbl_rd(gbr.sp);
    gbr.sp = (uint16_t)(gbr.sp + 1);
    gbr.cyc += 4;
    uint16_t hi = gbl_rd(gbr.sp);
    gbr.sp = (uint16_t)(gbr.sp + 1);
    gbr.cyc += 4 + after;
    return (uint16_t)(lo | (hi << 8));
}
static const uint8_t pop_class[256] = {
    [0xC1]=1,[0xD1]=1,[0xE1]=1,[0xF1]=1,[0xC9]=1,[0xD9]=1,
};
#define PUSHV(v) push_timed(v)
#define POPV(after) pop_timed(after)
#else
#define STACK_T 0
#define PUSHV(v) gbl_push(v)
#define POPV(after) gbl_pop()
#endif

/* One instruction whose opcode and operands were fetched and whose base
 * cycles were counted (gbr.pc is past the opcode).  Returns bit 0 when
 * control was transferred, bit 1 after EI.  The assembly interpreter
 * (gbl_interp_asm.S) runs the common opcodes itself and calls
 * gbl_interp_op for the others. */
static inline __attribute__((always_inline)) uint32_t exec_op(uint32_t op, uint8_t n8, uint16_t n16,
                                                              uint16_t pc) {
    int jump = 0, ei = 0;

#if !GBL_INTERP_ASM
    if (op >= 0x40 && op < 0x80 && op != 0x76) {
        set_r((op >> 3) & 7, get_r(op & 7));
        return 0;
    }
    if (op >= 0x80 && op < 0xC0) {
        alu(op >> 3, get_r(op & 7));
        return 0;
    }
#endif
    switch (op) {
#if !GBL_INTERP_ASM
    /* The opcodes the assembly interpreter runs itself (gbl_interp_asm.S). */
    case 0x00: break;
    case 0x01: case 0x11: case 0x21: case 0x31: rr_set(op >> 4, n16); gbr.pc += 2; break;
    case 0x02: gbl_wr(gbr.bc, gbr.a); break;
    case 0x12: gbl_wr(gbr.de, gbr.a); break;
    case 0x22: gbl_wr(gbr.hl, gbr.a); gbr.hl++; break;
    case 0x32: gbl_wr(gbr.hl, gbr.a); gbr.hl--; break;
    case 0x0A: gbr.a = gbl_rd(gbr.bc); break;
    case 0x1A: gbr.a = gbl_rd(gbr.de); break;
    case 0x2A: gbr.a = gbl_rd(gbr.hl); gbr.hl++; break;
    case 0x3A: gbr.a = gbl_rd(gbr.hl); gbr.hl--; break;
#if defined(GBL_PPU_REF) && GBL_PPU_REF
#define OAMBUG_IDU() do { if ((rr_get(op >> 4) >> 8) == 0xFE) gbl_oam_bug(0); } while (0)
#else
#define OAMBUG_IDU() ((void)0)
#endif
    case 0x03: case 0x13: case 0x23: case 0x33: OAMBUG_IDU(); rr_set(op >> 4, (uint16_t)(rr_get(op >> 4) + 1)); break;
    case 0x0B: case 0x1B: case 0x2B: case 0x3B: OAMBUG_IDU(); rr_set(op >> 4, (uint16_t)(rr_get(op >> 4) - 1)); break;
    case 0x09: case 0x19: case 0x29: case 0x39: gbl_addhl(rr_get(op >> 4)); break;
#if defined(GBL_PPU_REF) && GBL_PPU_REF
    case 0x34: case 0x35: {
        /* INC/DEC (HL): the read is in the second M-cycle, the write in the
         * third (the dispatcher left us at the start of the last one) */
        gbr.cyc -= 4;
        uint8_t hv = gbl_rd(gbr.hl);
        gbr.cyc += 4;
        gbl_wr(gbr.hl, op == 0x34 ? gbl_inc(hv) : gbl_dec(hv));
        break;
    }
#endif
    case 0x04: case 0x0C: case 0x14: case 0x1C: case 0x24: case 0x2C:
#if !(defined(GBL_PPU_REF) && GBL_PPU_REF)
    case 0x34:
#endif
    case 0x3C:
        set_r(op >> 3, gbl_inc(get_r(op >> 3))); break;
    case 0x05: case 0x0D: case 0x15: case 0x1D: case 0x25: case 0x2D:
#if !(defined(GBL_PPU_REF) && GBL_PPU_REF)
    case 0x35:
#endif
    case 0x3D:
        set_r(op >> 3, gbl_dec(get_r(op >> 3))); break;
    case 0x06: case 0x0E: case 0x16: case 0x1E: case 0x26: case 0x2E: case 0x36: case 0x3E:
        set_r(op >> 3, n8); gbr.pc++; break;
    case 0x07: gbr.a = gbl_cbop(0x00, gbr.a); gbr.zr = 1; break;
    case 0x0F: gbr.a = gbl_cbop(0x08, gbr.a); gbr.zr = 1; break;
    case 0x17: gbr.a = gbl_cbop(0x10, gbr.a); gbr.zr = 1; break;
    case 0x1F: gbr.a = gbl_cbop(0x18, gbr.a); gbr.zr = 1; break;
    case 0x18: gbr.pc = (uint16_t)(gbr.pc + 1 + (int8_t)n8); jump = 1; break;
    case 0x2F: gbr.a = (uint8_t)~gbr.a; gbr.nf = 1; gbr.hf = 1; break;
    case 0x37: gbr.cf = 1; gbr.nf = 0; gbr.hf = 0; break;
    case 0x3F: gbr.cf ^= 1; gbr.nf = 0; gbr.hf = 0; break;
    case 0xC0: case 0xC8: case 0xD0: case 0xD8:
        if (cond(op)) { gbr.pc = POPV(4); if (!STACK_T) gbr.cyc += 12; jump = 1; }
        break;
    case 0xC9: gbr.pc = POPV(4); jump = 1; break;
    case 0xC1: gbr.bc = POPV(0); break;
    case 0xD1: gbr.de = POPV(0); break;
    case 0xE1: gbr.hl = POPV(0); break;
    case 0xC5: PUSHV(gbr.bc); break;
    case 0xD5: PUSHV(gbr.de); break;
    case 0xE5: PUSHV(gbr.hl); break;
    case 0xC2: case 0xCA: case 0xD2: case 0xDA:
        gbr.pc += 2;
        if (cond(op)) { gbr.pc = n16; gbr.cyc += 4; jump = 1; }
        break;
    case 0xC3: gbr.pc = n16; jump = 1; break;
    case 0xE9: gbr.pc = gbr.hl; jump = 1; break;
    case 0xC4: case 0xCC: case 0xD4: case 0xDC:
        gbr.pc += 2;
        if (cond(op)) { gbr.cyc += STACK_T ? 4 : 12; PUSHV(gbr.pc); gbr.pc = n16; jump = 1; }
        break;
    case 0xCD: gbr.pc += 2; PUSHV(gbr.pc); gbr.pc = n16; jump = 1; break;
    case 0xC7: case 0xCF: case 0xD7: case 0xDF: case 0xE7: case 0xEF: case 0xF7: case 0xFF:
        PUSHV(gbr.pc); gbr.pc = (uint16_t)(op & 0x38); jump = 1; break;
    case 0xC6: case 0xCE: case 0xD6: case 0xDE: case 0xE6: case 0xEE: case 0xF6: case 0xFE:
        alu(op >> 3, n8); gbr.pc++; break;
    case 0xE0: gbl_wr((uint16_t)(0xFF00 | n8), gbr.a); gbr.pc++; break;
    case 0xF0: gbr.a = gbl_rd((uint16_t)(0xFF00 | n8)); gbr.pc++; break;
    case 0xE2: gbl_wr((uint16_t)(0xFF00 | gbr.c), gbr.a); break;
    case 0xF2: gbr.a = gbl_rd((uint16_t)(0xFF00 | gbr.c)); break;
    case 0xEA: gbl_wr(n16, gbr.a); gbr.pc += 2; break;
    case 0xFA: gbr.a = gbl_rd(n16); gbr.pc += 2; break;
    case 0xF9: gbr.sp = gbr.hl; break;
    case 0xF3: gbr.ime = 0; break;
    case 0xCB: {
        uint32_t r = n8 & 7, grp = n8 >> 6, bit = (n8 >> 3) & 7;
        gbr.pc++;
#if GBL_PPU_REF || GBL_CGB
        if (r == 6) {
            /* (HL) operand: the read is in the third M-cycle, a write in the
             * fourth (mem_timing 01 and 03) */
            gbr.cyc += 4;
            uint8_t hv = get_r(6);
            if (grp == 1) { gbr.cyc += 4; gbr.zr = hv & (1u << bit); gbr.nf = 0; gbr.hf = 1; break; }
            gbr.cyc += 4;
            if (grp == 0) set_r(6, gbl_cbop((uint8_t)n8, hv));
            else if (grp == 2) set_r(6, (uint8_t)(hv & ~(1u << bit)));
            else set_r(6, (uint8_t)(hv | (1u << bit)));
            gbr.cyc += 4;
            break;
        }
#endif
        gbr.cyc += (r == 6) ? (grp == 1 ? 8 : 12) : 4;
        uint8_t v = get_r(r);
        if (grp == 0) set_r(r, gbl_cbop((uint8_t)n8, v));
        else if (grp == 1) { gbr.zr = v & (1u << bit); gbr.nf = 0; gbr.hf = 1; }
        else if (grp == 2) set_r(r, (uint8_t)(v & ~(1u << bit)));
        else set_r(r, (uint8_t)(v | (1u << bit)));
        break;
    }
#endif
    /* Always here (the assembly sends these to gbl_interp_op). */
    case 0x76: gbl_halt_wait(); jump = 1; break;
    case 0x08: gbl_wr(n16, (uint8_t)gbr.sp); gbl_wr((uint16_t)(n16 + 1), (uint8_t)(gbr.sp >> 8)); gbr.pc += 2; break;
    case 0x10:
#if GBL_CGB
        if (gbl_cgb && (gbl_key1 & 1)) gbl_speed_switch(); /* KEY1 armed: change speed */
#endif
        gbr.pc++; break; /* STOP: otherwise a two-byte NOP */
    case 0x20: case 0x28: case 0x30: case 0x38: /* the assembly: JR NZ,-3 only */
        gbr.pc++;
        if (cond(op)) {
            gbr.pc = (uint16_t)(gbr.pc + (int8_t)n8);
            gbr.cyc += 4;
            jump = 1;
#if GBL_INTERP_DELAY_LOOP && !defined(GBL_COVERAGE) && !defined(GBL_TRACE)
            /* DEC A / JR NZ,-3: skip whole 16-cycle iterations while no
             * instruction of them would start at or after next_evt (the
             * last one to check is the JR, 4 cycles in: measure from
             * there). */
            if (op == 0x20 && n8 == 0xFD && gbl_rd(gbr.pc) == 0x3D) {
                gbr.cyc += 4;
                uint32_t k = gbl_spin_n(16, gbr.a - 1u);
                gbr.cyc -= 4;
                if (k) {
                    /* Flags as the last skipped DEC A left them. */
                    gbr.a = (uint8_t)(gbr.a - k);
                    gbr.zr = gbr.a;
                    gbr.hf = (gbr.a & 0x0F) == 0x0F;
                }
            }
#endif
        }
        break;
    case 0x27: gbl_daa(); break;
    case 0xD9:
        gbr.pc = POPV(4);
#if GBL_DEBUG_RESTART
        gbl_dbg_reti();
#endif
        gbr.ime = 1;
        gbl_update_evt();
        jump = 1;
        break;
    case 0xF1: { uint16_t v = POPV(0); gbr.a = (uint8_t)(v >> 8); gbl_setf((uint8_t)v); break; }
    case 0xF5: PUSHV((uint16_t)((gbr.a << 8) | gbl_getf())); break;
    case 0xE8: gbr.sp = gbl_spofs(n8); gbr.pc++; break;
    case 0xF8: gbr.hl = gbl_spofs(n8); gbr.pc++; break;
    case 0xFB: ei = !gbr.ime; /* an EI with IME already set delays nothing */
        gbr.ime = 1; gbl_update_evt(); break;
    default:
        /* Undefined opcode: the DMG locks up.  Spin in place so the
         * frontend keeps running. */
        gbr.pc = pc;
#if GBL_DEBUG_RESTART
        if (!gbl_dbg_restart.lock_frame) {
            gbl_dbg_restart.lock_frame = gbl_frame | 1u;
            gbl_dbg_restart.lock_pc = pc;
            gbl_dbg_restart.lock_bank = gbr.rom_bank;
        }
#endif
        gbl_halt_wait();
        jump = 1;
        break;
    }
    return (uint32_t)jump | (uint32_t)ei << 1;
}

#if GBL_INTERP_ASM
uint32_t gbl_interp_op(uint32_t op, uint32_t n16) {
    return exec_op(op, (uint8_t)n16, (uint16_t)n16, (uint16_t)(gbr.pc - 1u));
}
#else
#ifdef GBL_COVERAGE
static uint16_t cov_next = 0xFFFF;
#endif
#include "m0_partial_cov.h"
#define GB_COV_HEADER "# deepeel gb coverage v1: bank offset flags hits @address ~context\n"

/* Execute until a control transfer or an interrupt entry, then return to
 * the dispatcher so compiled code can take over as soon as possible. */
void gbl_interp_block(void) {
    int ei_delay = gbl_ei_defer;
    gbl_ei_defer = 0;
#ifdef M0_COV_AVAILABLE
    const int report = !gbl_interp_only && m0_cov_on(GB_COV_HEADER);
    int entry = 1;
#endif
    for (;;) {
        /* EI takes effect after the following instruction. */
        if (!ei_delay && (int32_t)(gbr.cyc - gbr.next_evt) >= 0) {
            gbl_sync();
            if (gbl_irq_enter()) return;
        }
        ei_delay = 0;
        uint16_t pc = gbr.pc;
#ifdef M0_COV_AVAILABLE
        if (report && pc < 0x8000) {
            const unsigned bank = pc < 0x4000 ? 0 : gbr.rom_bank;
            const unsigned long rom = bank * 0x4000ul + (pc & 0x3FFF);
            if (m0_cov_fresh((uint64_t)rom << 1 | (unsigned)entry))
                m0_cov_add_v1_fields(rom, bank, pc, 1u | 32u | (entry ? 2u : 0u), 1,
                                     pc, 4, bank, 2);
            entry = 0;
        }
#endif
#ifdef GBL_COVERAGE
        if (pc < 0x8000) gbl_coverage_hit(pc < 0x4000 ? 0 : gbr.rom_bank, pc, pc != cov_next);
#endif
#ifdef GBL_TRACE
        gbl_trace_hook(pc);
#endif
#ifdef GBL_ROM_TRACE
        extern uint8_t gbl_rom_fetch; /* opcode fetches are not data reads */
        gbl_rom_fetch = 1;
#endif
        uint32_t op;
        uint8_t n8;
        uint16_t n16;
        const uint8_t *page = gbl_rmap[pc >> 12];
#if GBL_CGB
        /* CGB OAM DMA: fetches leave the fast page so bus conflicts apply */
        if (gbl_cgb_oam_dma_active()) page = 0;
#endif
#if GBL_OAM_DMA_BUS
        /* Reference mode: every fetch goes through gbl_rd, each byte at its
         * own M-cycle (opcode +0, first operand +4, second +8), so that OAM
         * DMA bus conflicts hit the byte they hit on the DMG. */
        page = 0;
#endif
        if (page && (pc & 0xFFFu) < 0xFFEu) {
            /* Opcode and operands in one mapped page: read them directly. */
            op = gbl_load_u8(page + pc);
            n8 = gbl_load_u8(page + pc + 1u);
            n16 = (uint16_t)(n8 | (gbl_load_u8(page + pc + 2u) << 8));
        } else {
            op = gbl_rd(pc);
#if GBL_OAM_DMA_BUS
            gbr.cyc += 4;
            n8 = gbl_rd((uint16_t)(pc + 1));
            gbr.cyc += 4;
            n16 = (uint16_t)(n8 | (gbl_rd((uint16_t)(pc + 2)) << 8));
            gbr.cyc -= 8;
#else
            n8 = gbl_rd((uint16_t)(pc + 1));
            n16 = (uint16_t)(n8 | (gbl_rd((uint16_t)(pc + 2)) << 8));
#endif
        }
#ifdef GBL_ROM_TRACE
        gbl_rom_fetch = 0;
#endif
        gbr.pc = (uint16_t)(pc + 1);
#if defined(GBL_PPU_REF) && GBL_PPU_REF
        if (gbl_halt_bug) {
            /* halt bug: PC did not advance past the opcode, so the operand
             * bytes are the opcode itself and the byte after it */
            gbl_halt_bug = 0;
            gbr.pc = pc;
            n16 = (uint16_t)(op | (n8 << 8));
            n8 = (uint8_t)op;
        }
#endif
        gbl_interp_instrs++;
        uint32_t flags;
        if (gbl_acc_last[op]) {
            /* single data access in the last M-cycle (gbl_cycles.h) */
            gbr.cyc += cyc_main[op] - 4u;
            flags = exec_op(op, n8, n16, pc);
            gbr.cyc += 4u;
        }
#if GBL_STACK_TIMING && !GBL_INTERP_ASM
        else if (pop_class[op]) {
            gbr.cyc += 4u;
            flags = exec_op(op, n8, n16, pc);
        }
        else if (push_class[op]) {
            gbr.cyc += cyc_main[op] - 8u;
            flags = exec_op(op, n8, n16, pc);
        }
#endif
        else {
            gbr.cyc += cyc_main[op];
            flags = exec_op(op, n8, n16, pc);
        }
        int jump = (int)(flags & 1u);
        if (flags & 2u) ei_delay = 1;
#ifdef GBL_COVERAGE
        cov_next = gbr.pc;
        if (jump) cov_next = 0xFFFF;
#endif
        if (jump) return;
    }
}
#endif /* GBL_INTERP_ASM */
