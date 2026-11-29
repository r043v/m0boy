/* The S-SMP: a complete SPC700 interpreter in front of the 64 KiB A-RAM,
 * the three timers and the comm ports.  Cycle counts follow the SPC700
 * opcode matrix; the master clock is the 65816's at 1024000/3579545
 * (1024000/3546895 on PAL),
 * driven from the frame loop through snes_apu_run.  The timers tick at
 * 8 kHz (T0/T1) and 64 kHz (T2), their readable outputs ($FD-$FF)
 * increment at source/target while the run bit of $F1 stands.
 *
 * The boot's IPL ROM is simulated by a state machine over the CPU's
 * $2140-$2143 writes — no ROM bytes: the $AA/$BB handshake starts an
 * upload whose bytes land in A-RAM and echo back on port 0, and a port-0
 * zero after fresh $2142/3 starts the game at that address (a block
 * whose first byte is $00 would jump instead).  A program that jumps back
 * into the IPL region while $F1 maps it re-enters that state machine.
 *
 * Not modelled: the TEST register ($F0) and the SPC700's own cycle-level
 * bus interleaving. */
#include "snes.h"
#include <string.h>
#define PSW_N 0x80
#define PSW_V 0x40
#define PSW_P 0x20
#define PSW_B 0x10
#define PSW_H 0x08
#define PSW_I 0x04
#define PSW_Z 0x02
#define PSW_C 0x01

/* the DSP's face (snes_dsp.c) */
uint8_t snes_dsp_read(uint8_t at);
void snes_dsp_write(uint8_t at, uint8_t v);
void snes_dsp_sample(void);

static inline void smp_push_(uint8_t *sp, uint8_t v) {
    machine.smp.ram[0x100u | *sp] = v;
    (*sp)--;
}
static inline uint8_t smp_pop_(uint8_t *sp) {
    return machine.smp.ram[0x100u | ++*sp];
}

static uint8_t smp_read(uint16_t at) {
    switch (at & 0xFFF0u) {
    case 0x00F0:
        switch (at & 0xF) {
        case 1: return machine.smp.control;
        case 2: return machine.smp.dsp_addr;
        case 3: return snes_dsp_read(machine.smp.dsp_addr);
        case 4: case 5: case 6: case 7: return machine.smp.ports_in[at & 3];
        case 0xD: case 0xE: case 0xF: { /* 4-bit counter, cleared by the read */
            uint8_t *o = &machine.smp.timer_out[(at & 0xF) - 0xD];
            const uint8_t v = (uint8_t)(*o & 0xF);
            *o = 0;
            return v;
        }
        case 0: return 0; /* TEST */
        default: break;   /* $F8-$FC: plain RAM */
        }
        break;
    default:
        /* the IPL ROM's region while $F1 maps it: simulated, no bytes */
        if (at >= 0xFFC0 && (machine.smp.control & 0x80)) return 0;
        break;
    }
    return machine.smp.ram[at];
}

/* $F1: a timer's run bit going up restarts its stage and its output; bits 4
 * and 5 clear the CPU's bytes on ports 0/1 and 2/3 */
static void smp_control(uint8_t v) {
    snes_smp_t *s = &machine.smp;
    for (unsigned t = 0; t < 3; t++)
        if ((v & ~s->control) & (1u << t)) s->timer_phase[t] = s->timer_out[t] = 0;
    if (v & 0x10) s->ports_in[0] = s->ports_in[1] = 0;
    if (v & 0x20) s->ports_in[2] = s->ports_in[3] = 0;
    s->control = v;
}

static void smp_write(uint16_t at, uint8_t v) {
    /* The DSP sees the underlying RAM even where the SPC700 sees I/O. */
    machine.smp.ram[at] = v;
    switch (at & 0xFFF0u) {
    case 0x00F0:
        switch (at & 0xF) {
        case 1: smp_control(v); return;
        case 2: machine.smp.dsp_addr = v; return;
        case 3: snes_dsp_write(machine.smp.dsp_addr, v); return;
        case 4: case 5: case 6: case 7:
            machine.smp.ports_out[at & 3] = v;
            return;
        case 0xD: case 0xE: case 0xF:
            return; /* the counters are read-only */
        default: break; /* $F0, $F8-$FC: plain RAM */
        }
        break;
    default: break; /* writes under the IPL ROM land in the RAM */
    }
}

/* the flag and arithmetic helpers run on the interpreter's locals */
static void nz(uint8_t v, uint8_t *psw) {
    *psw &= (uint8_t)~(PSW_N | PSW_Z);
    if (!v) *psw |= PSW_Z;
    if (v & 0x80) *psw |= PSW_N;
}
static void nz16(uint16_t v, uint8_t *psw) {
    *psw &= (uint8_t)~(PSW_N | PSW_Z);
    if (!v) *psw |= PSW_Z;
    if (v & 0x8000) *psw |= PSW_N;
}
static uint8_t adc(uint8_t a, uint8_t m, uint8_t *psw) {
    const unsigned r = a + m + (*psw & PSW_C);
    *psw &= (uint8_t)~(PSW_C | PSW_V | PSW_H);
    if (((a ^ r) & (m ^ r) & 0x80)) *psw |= PSW_V;
    if ((a ^ m ^ r) & 0x10) *psw |= PSW_H;
    if (r > 0xFF) *psw |= PSW_C;
    nz((uint8_t)r, psw);
    return (uint8_t)r;
}
static uint8_t sbc(uint8_t a, uint8_t m, uint8_t *psw) {
    const unsigned r = a - m - !(*psw & PSW_C);
    *psw &= (uint8_t)~(PSW_C | PSW_V | PSW_H);
    if (((a ^ r) & (a ^ m) & 0x80)) *psw |= PSW_V;
    if (!((a ^ m ^ r) & 0x10)) *psw |= PSW_H;
    if (!(r & 0x100)) *psw |= PSW_C;
    nz((uint8_t)r, psw);
    return (uint8_t)r;
}
static uint8_t cmpv(uint8_t reg, uint8_t m, uint8_t *psw) {
    *psw &= (uint8_t)~PSW_C;
    if (reg >= m) *psw |= PSW_C;
    nz((uint8_t)(reg - m), psw);
    return (uint8_t)(reg - m); /* for N/Z only, never stored */
}

/* cycles per opcode; a taken branch adds 2 */
static const uint8_t smp_cycles[256] = {
    2,8,4,5,3,4,3,6, 2,6,5,4,5,4,6,8,    2,8,4,5,4,5,5,6, 5,5,6,5,2,2,4,6,
    2,8,4,5,3,4,3,6, 2,6,5,4,5,4,5,4,    2,8,4,5,4,5,5,6, 5,5,6,5,2,2,3,8,
    2,8,4,5,3,4,3,6, 2,6,4,4,5,4,6,6,    2,8,4,5,4,5,5,6, 5,5,4,5,2,2,4,3,
    2,8,4,5,3,4,3,6, 2,6,4,4,5,4,5,5,    2,8,4,5,4,5,5,6, 5,5,5,5,2,2,3,6,
    2,8,4,5,3,4,3,6, 2,6,5,4,5,2,4,5,    2,8,4,5,4,5,5,6, 5,5,5,5,2,2,12,5,
    3,8,4,5,3,4,3,6, 2,6,4,4,5,2,4,4,    2,8,4,5,4,5,5,6, 5,5,5,5,2,2,3,4,
    3,8,4,5,4,5,4,7, 2,5,6,4,5,2,4,9,    2,8,4,5,5,6,6,7, 4,5,5,5,2,2,6,3,
    2,8,4,5,3,4,3,6, 2,4,5,3,4,3,4,3,    2,8,4,5,4,5,5,6, 3,4,5,4,2,2,4,3,
};

/* one instruction, its cycles returned; the hot state lives in locals
 * and commits at the end, as the 65816 interpreter's does */
static unsigned smp_step(void) {
    uint16_t pc = machine.smp.pc;
    uint8_t a_ = machine.smp.a, x_ = machine.smp.x, y_ = machine.smp.y;
    uint8_t psw_ = machine.smp.psw, sp_ = machine.smp.sp;
#define RD(at) smp_read((uint16_t)(at))
#define WR(at, v) smp_write((uint16_t)(at), (uint8_t)(v))
#define P8() RD(pc++)
#define P16() ({ const uint8_t plo_ = RD(pc++); (uint16_t)(plo_ | RD(pc++) << 8); })
/* direct page: the offset wraps inside the page PSW.P selects */
#define DP(o) ((uint16_t)((psw_ & PSW_P ? 0x100u : 0u) | (uint8_t)(o)))
#define PTR(o) ({ const unsigned po_ = (o); const uint8_t ql_ = RD(DP(po_)); \
                  (uint16_t)(ql_ | RD(DP(po_ + 1)) << 8); })
#define WORD(at) ({ const uint16_t wa_ = (at); const uint8_t wl_ = RD(wa_); \
                    (uint16_t)(wl_ | RD(wa_ + 1) << 8); })
#define PUSH(v) smp_push_(&sp_, (uint8_t)(v))
#define POP() smp_pop_(&sp_)
#define CALL(to) do { const uint16_t to_ = (to); PUSH(pc >> 8); PUSH(pc); pc = to_; } while (0)
#define BRANCH(c) do { const int8_t off_ = (int8_t)P8(); \
                       if (c) { pc = (uint16_t)(pc + off_); cyc += 2; } } while (0)
#define SETF(f, c) (psw_ = (uint8_t)((c) ? psw_ | (f) : psw_ & ~(f)))
/* the loads set N and Z, as every move into a register but SP does */
#define LOAD(r, v) do { r = (v); nz(r, &psw_); } while (0)
/* read-modify-write: the new byte sets N and Z */
#define MODIFY(at, expr) do { const uint16_t ma_ = (at); uint8_t m = RD(ma_); \
                              m = (uint8_t)(expr); WR(ma_, m); nz(m, &psw_); } while (0)
    const uint8_t op = RD(pc++);
    unsigned cyc = smp_cycles[op];
    const unsigned lo = op & 0x1F;

    /* ---- the ALU matrix: OR 0x, AND 2x, EOR 4x, CMP 6x, ADC 8x, SBC Ax,
     * the same twelve operand forms each.  The three memory-destination
     * forms encode the source operand first; (X),(Y) sit in the direct
     * page.  CMP writes nothing back. ---- */
    if (op < 0xC0 && ((lo >= 0x04 && lo <= 0x09) || (lo >= 0x14 && lo <= 0x19))) {
        uint8_t src = 0;
        int dst = -1; /* -1: the accumulator */
        switch (lo) {
        case 0x04: src = RD(DP(P8())); break;
        case 0x05: src = RD(P16()); break;
        case 0x06: src = RD(DP(x_)); break;
        case 0x07: { const uint8_t d = P8(); src = RD(PTR(d + x_)); } break;
        case 0x08: src = P8(); break;
        case 0x09: src = RD(DP(P8())); dst = DP(P8()); break;
        case 0x14: { const uint8_t d = P8(); src = RD(DP(d + x_)); } break;
        case 0x15: { const uint16_t w = P16(); src = RD(w + x_); } break;
        case 0x16: { const uint16_t w = P16(); src = RD(w + y_); } break;
        case 0x17: { const uint8_t d = P8(); src = RD(PTR(d) + y_); } break;
        case 0x18: src = P8(); dst = DP(P8()); break;
        case 0x19: src = RD(DP(y_)); dst = DP(x_); break;
        }
        uint8_t v = dst < 0 ? a_ : RD(dst);
        switch (op >> 5) {
        case 0: v |= src; nz(v, &psw_); break;
        case 1: v &= src; nz(v, &psw_); break;
        case 2: v ^= src; nz(v, &psw_); break;
        case 3: (void)cmpv(v, src, &psw_); goto commit;
        case 4: v = adc(v, src, &psw_); break;
        default: v = sbc(v, src, &psw_); break;
        }
        if (dst < 0) a_ = v;
        else WR(dst, v);
        goto commit;
    }

    switch (op) {
    /* ---- the loads ---- */
    case 0xE8: LOAD(a_, P8()); break;
    case 0xE4: LOAD(a_, RD(DP(P8()))); break;
    case 0xF4: { const uint8_t d = P8(); LOAD(a_, RD(DP(d + x_))); } break;
    case 0xE5: LOAD(a_, RD(P16())); break;
    case 0xF5: { const uint16_t w = P16(); LOAD(a_, RD(w + x_)); } break;
    case 0xF6: { const uint16_t w = P16(); LOAD(a_, RD(w + y_)); } break;
    case 0xE7: { const uint8_t d = P8(); LOAD(a_, RD(PTR(d + x_))); } break;
    case 0xF7: { const uint8_t d = P8(); LOAD(a_, RD(PTR(d) + y_)); } break;
    case 0xE6: LOAD(a_, RD(DP(x_))); break;
    case 0xBF: LOAD(a_, RD(DP(x_))); x_++; break;
    case 0xCD: LOAD(x_, P8()); break;
    case 0xF8: LOAD(x_, RD(DP(P8()))); break;
    case 0xF9: { const uint8_t d = P8(); LOAD(x_, RD(DP(d + y_))); } break;
    case 0xE9: LOAD(x_, RD(P16())); break;
    case 0x8D: LOAD(y_, P8()); break;
    case 0xEB: LOAD(y_, RD(DP(P8()))); break;
    case 0xFB: { const uint8_t d = P8(); LOAD(y_, RD(DP(d + x_))); } break;
    case 0xEC: LOAD(y_, RD(P16())); break;
    case 0xBA: { const uint16_t w = PTR(P8()); a_ = (uint8_t)w; y_ = (uint8_t)(w >> 8);
                 nz16(w, &psw_); } break;
    case 0x5D: LOAD(x_, a_); break;
    case 0x7D: LOAD(a_, x_); break;
    case 0xDD: LOAD(a_, y_); break;
    case 0xFD: LOAD(y_, a_); break;
    case 0x9D: LOAD(x_, sp_); break;
    case 0xBD: sp_ = x_; break;

    /* ---- the stores ---- */
    case 0xC4: WR(DP(P8()), a_); break;
    case 0xD4: { const uint8_t d = P8(); WR(DP(d + x_), a_); } break;
    case 0xC5: WR(P16(), a_); break;
    case 0xD5: { const uint16_t w = P16(); WR(w + x_, a_); } break;
    case 0xD6: { const uint16_t w = P16(); WR(w + y_, a_); } break;
    case 0xC6: WR(DP(x_), a_); break;
    case 0xAF: WR(DP(x_), a_); x_++; break;
    case 0xC7: { const uint8_t d = P8(); WR(PTR(d + x_), a_); } break;
    case 0xD7: { const uint8_t d = P8(); WR(PTR(d) + y_, a_); } break;
    case 0x8F: { const uint8_t v = P8(); WR(DP(P8()), v); } break;   /* #i, d */
    case 0xFA: { const uint8_t v = RD(DP(P8())); WR(DP(P8()), v); } break; /* src, dst */
    case 0xCB: WR(DP(P8()), y_); break;
    case 0xCC: WR(P16(), y_); break;
    case 0xD8: WR(DP(P8()), x_); break;
    case 0xC9: WR(P16(), x_); break;
    case 0xD9: { const uint8_t d = P8(); WR(DP(d + y_), x_); } break;
    case 0xDB: { const uint8_t d = P8(); WR(DP(d + x_), y_); } break;
    case 0xDA: { const uint8_t d = P8(); WR(DP(d), a_); WR(DP(d + 1), y_); } break;

    /* ---- the shifts and the inc/dec ---- */
#define ASL_(v) (SETF(PSW_C, (v) & 0x80), (v) << 1)
#define LSR_(v) (SETF(PSW_C, (v) & 1), (v) >> 1)
#define ROL_(v) ({ const unsigned c_ = psw_ & PSW_C; SETF(PSW_C, (v) & 0x80); (v) << 1 | c_; })
#define ROR_(v) ({ const unsigned c_ = psw_ & PSW_C; SETF(PSW_C, (v) & 1); (v) >> 1 | c_ << 7; })
#define SHIFT(base, f) \
    case base + 0x0B: MODIFY(DP(P8()), f(m)); break; \
    case base + 0x1B: { const uint8_t d = P8(); MODIFY(DP(d + x_), f(m)); } break; \
    case base + 0x0C: MODIFY(P16(), f(m)); break; \
    case base + 0x1C: LOAD(a_, (uint8_t)f(a_)); break;
    SHIFT(0x00, ASL_)
    SHIFT(0x20, ROL_)
    SHIFT(0x40, LSR_)
    SHIFT(0x60, ROR_)
    case 0xAB: MODIFY(DP(P8()), m + 1); break;
    case 0xBB: { const uint8_t d = P8(); MODIFY(DP(d + x_), m + 1); } break;
    case 0xAC: MODIFY(P16(), m + 1); break;
    case 0x8B: MODIFY(DP(P8()), m - 1); break;
    case 0x9B: { const uint8_t d = P8(); MODIFY(DP(d + x_), m - 1); } break;
    case 0x8C: MODIFY(P16(), m - 1); break;
    case 0xBC: LOAD(a_, a_ + 1); break;
    case 0x9C: LOAD(a_, a_ - 1); break;
    case 0x3D: LOAD(x_, x_ + 1); break;
    case 0x1D: LOAD(x_, x_ - 1); break;
    case 0xFC: LOAD(y_, y_ + 1); break;
    case 0xDC: LOAD(y_, y_ - 1); break;
    case 0x3A: case 0x1A: { /* INCW/DECW dp */
        const uint8_t d = P8();
        const uint16_t w = (uint16_t)(PTR(d) + (op == 0x3A ? 1 : -1));
        WR(DP(d), w); WR(DP(d + 1), w >> 8);
        nz16(w, &psw_);
        break;
    }

    /* ---- the 16-bit ALU and the X/Y compares ---- */
    case 0x7A: { const unsigned m = PTR(P8());
                 const unsigned ya = (unsigned)y_ << 8 | a_;
                 const unsigned r = ya + m;
                 SETF(PSW_V, (ya ^ r) & (m ^ r) & 0x8000);
                 SETF(PSW_H, (ya ^ m ^ r) & 0x1000);
                 SETF(PSW_C, r > 0xFFFF);
                 y_ = (uint8_t)(r >> 8); a_ = (uint8_t)r;
                 nz16((uint16_t)r, &psw_); } break;
    case 0x9A: { const unsigned m = PTR(P8());
                 const unsigned ya = (unsigned)y_ << 8 | a_;
                 const unsigned r = ya - m;
                 SETF(PSW_V, (ya ^ r) & (ya ^ m) & 0x8000);
                 SETF(PSW_H, !((ya ^ m ^ r) & 0x1000));
                 SETF(PSW_C, ya >= m);
                 y_ = (uint8_t)(r >> 8); a_ = (uint8_t)r;
                 nz16((uint16_t)r, &psw_); } break;
    case 0x5A: { const unsigned m = PTR(P8());
                 const unsigned ya = (unsigned)y_ << 8 | a_;
                 SETF(PSW_C, ya >= m);
                 nz16((uint16_t)(ya - m), &psw_); } break;
    case 0xC8: (void)cmpv(x_, P8(), &psw_); break;
    case 0x3E: (void)cmpv(x_, RD(DP(P8())), &psw_); break;
    case 0x1E: (void)cmpv(x_, RD(P16()), &psw_); break;
    case 0xAD: (void)cmpv(y_, P8(), &psw_); break;
    case 0x7E: (void)cmpv(y_, RD(DP(P8())), &psw_); break;
    case 0x5E: (void)cmpv(y_, RD(P16()), &psw_); break;

    /* ---- the special arithmetic ---- */
    case 0xCF: { const unsigned r = y_ * a_;                          /* MUL */
                 y_ = (uint8_t)(r >> 8); a_ = (uint8_t)r;
                 nz(y_, &psw_); } break;
    case 0x9E: { /* DIV, with the hardware's out-of-range quotient */
        const unsigned ya = (unsigned)y_ << 8 | a_;
        SETF(PSW_H, (y_ & 15) >= (x_ & 15));
        SETF(PSW_V, y_ >= x_);
        if (y_ < (unsigned)x_ << 1) {
            a_ = (uint8_t)(ya / x_);
            y_ = (uint8_t)(ya % x_);
        } else {
            const unsigned over = ya - ((unsigned)x_ << 9);
            a_ = (uint8_t)(255u - over / (256u - x_));
            y_ = (uint8_t)(x_ + over % (256u - x_));
        }
        nz(a_, &psw_);
        break;
    }
    case 0x9F: LOAD(a_, a_ >> 4 | a_ << 4); break;                    /* XCN */
    case 0xDF: /* DAA */
        if ((psw_ & PSW_C) || a_ > 0x99) { a_ += 0x60; psw_ |= PSW_C; }
        if ((psw_ & PSW_H) || (a_ & 0x0F) > 9) a_ += 0x06;
        nz(a_, &psw_);
        break;
    case 0xBE: /* DAS */
        if (!(psw_ & PSW_C) || a_ > 0x99) { a_ -= 0x60; psw_ &= (uint8_t)~PSW_C; }
        if (!(psw_ & PSW_H) || (a_ & 0x0F) > 9) a_ -= 0x06;
        nz(a_, &psw_);
        break;

    /* ---- the flags ---- */
    case 0x60: psw_ &= (uint8_t)~PSW_C; break; /* CLRC */
    case 0x80: psw_ |= PSW_C; break;           /* SETC */
    case 0xED: psw_ ^= PSW_C; break;           /* NOTC */
    case 0xE0: psw_ &= (uint8_t)~(PSW_V | PSW_H); break; /* CLRV */
    case 0x20: psw_ &= (uint8_t)~PSW_P; break; /* CLRP */
    case 0x40: psw_ |= PSW_P; break;           /* SETP */
    case 0xA0: psw_ |= PSW_I; break;           /* EI */
    case 0xC0: psw_ &= (uint8_t)~PSW_I; break; /* DI */

    /* ---- the stack ---- */
    case 0x2D: PUSH(a_); break;
    case 0x4D: PUSH(x_); break;
    case 0x6D: PUSH(y_); break;
    case 0x0D: PUSH(psw_); break;
    case 0xAE: a_ = POP(); break;
    case 0xCE: x_ = POP(); break;
    case 0xEE: y_ = POP(); break;
    case 0x8E: psw_ = POP(); break;

    /* ---- the jumps and the calls ---- */
    case 0x5F: pc = P16(); break;
    case 0x1F: { const uint16_t w = P16(); pc = WORD((uint16_t)(w + x_)); } break;
    case 0x3F: CALL(P16()); break;
    case 0x4F: CALL((uint16_t)(0xFF00u | P8())); break;               /* PCALL */
    case 0x01: case 0x11: case 0x21: case 0x31: case 0x41: case 0x51:
    case 0x61: case 0x71: case 0x81: case 0x91: case 0xA1: case 0xB1:
    case 0xC1: case 0xD1: case 0xE1: case 0xF1:                       /* TCALL */
        CALL(WORD((uint16_t)(0xFFDEu - 2u * (op >> 4))));
        break;
    case 0x6F: { const uint8_t l = POP(); pc = (uint16_t)(l | POP() << 8); } break; /* RET */
    case 0x7F: { psw_ = POP();                                        /* RETI */
                 const uint8_t l = POP(); pc = (uint16_t)(l | POP() << 8); } break;
    case 0x0F: /* BRK */
        PUSH(pc >> 8); PUSH(pc); PUSH(psw_);
        psw_ = (uint8_t)((psw_ | PSW_B) & ~PSW_I);
        pc = WORD(0xFFDEu);
        break;

    /* ---- the branches ---- */
    case 0x10: BRANCH(!(psw_ & PSW_N)); break;
    case 0x30: BRANCH(psw_ & PSW_N); break;
    case 0x50: BRANCH(!(psw_ & PSW_V)); break;
    case 0x70: BRANCH(psw_ & PSW_V); break;
    case 0x90: BRANCH(!(psw_ & PSW_C)); break;
    case 0xB0: BRANCH(psw_ & PSW_C); break;
    case 0xD0: BRANCH(!(psw_ & PSW_Z)); break;
    case 0xF0: BRANCH(psw_ & PSW_Z); break;
    case 0x2F: { const int8_t off = (int8_t)P8(); pc = (uint16_t)(pc + off); } break; /* BRA, 4 */
    case 0xFE: y_--; BRANCH(y_); break;                               /* DBNZ Y */
    case 0x6E: { const uint16_t at = DP(P8());                        /* DBNZ dp */
                 const uint8_t v = (uint8_t)(RD(at) - 1);
                 WR(at, v);
                 BRANCH(v); } break;
    case 0x2E: { const uint8_t m = RD(DP(P8())); BRANCH(a_ != m); } break;      /* CBNE dp */
    case 0xDE: { const uint8_t d = P8(); const uint8_t m = RD(DP(d + x_));
                 BRANCH(a_ != m); } break;                            /* CBNE dp+X */
    case 0x03: case 0x23: case 0x43: case 0x63:
    case 0x83: case 0xA3: case 0xC3: case 0xE3:
    case 0x13: case 0x33: case 0x53: case 0x73:
    case 0x93: case 0xB3: case 0xD3: case 0xF3: { /* BBS/BBC dp.b */
        const unsigned set = (RD(DP(P8())) >> (op >> 5)) & 1;
        BRANCH(op & 0x10 ? !set : set);
        break;
    }

    /* ---- the bit operations ---- */
    case 0x02: case 0x22: case 0x42: case 0x62:
    case 0x82: case 0xA2: case 0xC2: case 0xE2: {                     /* SET1 */
        const uint16_t at = DP(P8());
        WR(at, RD(at) | (1u << (op >> 5)));
        break;
    }
    case 0x12: case 0x32: case 0x52: case 0x72:
    case 0x92: case 0xB2: case 0xD2: case 0xF2: {                     /* CLR1 */
        const uint16_t at = DP(P8());
        WR(at, RD(at) & ~(1u << (op >> 5)));
        break;
    }
    case 0x0E: case 0x4E: { /* TSET1/TCLR1 abs: N/Z from A - m */
        const uint16_t at = P16();
        const uint8_t m = RD(at);
        nz((uint8_t)(a_ - m), &psw_);
        WR(at, op == 0x0E ? m | a_ : m & ~a_);
        break;
    }
    case 0x0A: case 0x2A: case 0x4A: case 0x6A:
    case 0x8A: case 0xAA: case 0xCA: case 0xEA: { /* 13-bit address, bit */
        const uint16_t w = P16();
        const uint16_t at = w & 0x1FFF;
        const unsigned bit = w >> 13;
        const uint8_t m = RD(at);
        const unsigned b = (m >> bit) & 1, c = psw_ & PSW_C;
        switch (op) {
        case 0x0A: SETF(PSW_C, c | b); break;                          /* OR1 */
        case 0x2A: SETF(PSW_C, c | !b); break;                         /* OR1 / */
        case 0x4A: SETF(PSW_C, c & b); break;                          /* AND1 */
        case 0x6A: SETF(PSW_C, c & !b); break;                         /* AND1 / */
        case 0x8A: SETF(PSW_C, c ^ b); break;                          /* EOR1 */
        case 0xAA: SETF(PSW_C, b); break;                              /* MOV1 C */
        case 0xCA: WR(at, (m & ~(1u << bit)) | c << bit); break;       /* MOV1 m.b */
        default: WR(at, m ^ (1u << bit)); break;                       /* NOT1 */
        }
        break;
    }

    /* ---- the stops and the nop ---- */
    case 0xEF: machine.smp.halted = 1; break;                          /* SLEEP */
    case 0xFF: machine.smp.halted = 2; break;                          /* STOP */
    default: break;                                                    /* NOP */
    }

commit:
    machine.smp.pc = pc;
    machine.smp.a = a_;
    machine.smp.x = x_;
    machine.smp.y = y_;
    machine.smp.sp = sp_;
    machine.smp.psw = psw_;
    return cyc;
#undef RD
#undef WR
#undef P8
#undef P16
#undef DP
#undef PTR
#undef WORD
#undef PUSH
#undef POP
#undef CALL
#undef BRANCH
#undef SETF
#undef LOAD
#undef MODIFY
#undef ASL_
#undef LSR_
#undef ROL_
#undef ROR_
#undef SHIFT
}

#undef PSW_N
#undef PSW_V
#undef PSW_P
#undef PSW_B
#undef PSW_H
#undef PSW_I
#undef PSW_Z
#undef PSW_C

/* the CPU-side comm port: the simulated IPL state machine (the real 64
 * bytes are Nintendo ROM, never shipped here) lives on these writes,
 * following the boot ROM's own protocol: at reset the S-SMP answers $AA
 * on port 0 and $BB on port 1; a $CC on port 0 (sent last) takes the
 * $2142/3 word as either the next block's address (high byte nonzero) or
 * the entry point (high byte zero, execution starts); during a block the
 * SNES sends each byte on port 1 with its counter on port 0, the counter
 * equal to the IPL's means store and echo, a counter signed-ahead means
 * the block ended and the ROM waits for the next $CC. */
void snes_smp_port_write(unsigned n, uint8_t v) {
    snes_smp_t *s = &machine.smp;
    s->ports_in[n] = v;
    if (s->ipl_boot_ticks) return;
    if (n == 2) {
        s->ipl_addr = (uint16_t)((s->ipl_addr & 0xFF00u) | v);
        return;
    }
    if (n == 3) {
        s->ipl_addr = (uint16_t)((s->ipl_addr & 0x00FFu) | (uint16_t)v << 8);
        return;
    }
    if (n == 0) {
        if (s->ipl_state == 2) { /* inside a block: counter semantics */
            if (v == s->ipl_y) {
                if (s->ipl_fresh1) { /* the byte arrived first: commit it */
                    s->ipl_fresh1 = 0;
                    s->ram[(uint16_t)(s->ipl_addr + s->ipl_y)] = s->ports_in[1];
                    smp_write(0xF4, s->ipl_y);
                    if (++s->ipl_y == 0) /* the counter wrapped: next page */
                        s->ipl_addr = (uint16_t)(s->ipl_addr + 0x100u);
                } else {
                    s->ipl_pending = 1; /* the byte follows on port 1 */
                }
            } else if ((int8_t)(v - s->ipl_y) > 0) { /* the block's terminate */
                smp_write(0xF4, v);
                smp_write(0xF5, 0xBB);
                s->ipl_pending = 0;
                s->ipl_fresh1 = 0; /* the command's port-1 byte is not data */
                if (s->ports_in[1] == 0) { /* port 1 clear: jump to $2142/3 */
                    s->pc = s->ipl_addr;
                    s->halted = 0;
                    s->ipl_state = 3;
                } else { /* the next block starts at the $2142/3 word,
                          * its counter back at zero */
                    s->ipl_y = 0;
                }
            }
            return;
        }
        if (v == 0xCC && s->ipl_state != 3) { /* the transfer or go command */
            smp_write(0xF4, 0xCC);
            smp_write(0xF5, 0xBB);
            s->ipl_pending = 0;
            s->ipl_fresh1 = 0; /* the command's own port-1 byte is not data */
            if (s->ports_in[1] != 0) { /* port 1 nonzero: block upload at $2142/3 */
                s->ipl_state = 2;
                s->ipl_y = 0;
            } else { /* entry point: the uploaded program takes over */
                s->pc = s->ipl_addr;
                s->halted = 0;
                s->ipl_state = 3;
            }
        }
        return;
    }
    if (n == 1 && s->ipl_state == 2 && (s->ipl_pending || s->ports_in[0] == s->ipl_y)) {
        /* the byte arrives with its counter already on port 0 */
        s->ipl_pending = 0;
        s->ipl_fresh1 = 0;
        s->ram[(uint16_t)(s->ipl_addr + s->ipl_y)] = v;
        smp_write(0xF4, s->ipl_y);
        if (++s->ipl_y == 0)
            s->ipl_addr = (uint16_t)(s->ipl_addr + 0x100u);
    } else if (n == 1) {
        s->ipl_fresh1 = 1; /* the byte precedes its counter */
    }
}

/* the timers tick at 8 kHz (T0/T1) and 64 kHz (T2); the outputs count at
 * source/target (0 = 256) while the run bits of $F1 stand */
static void smp_tick8k(void) {
    for (unsigned t = 0; t < 2; t++) {
        if (!(machine.smp.control & (1u << t))) continue;
        /* an 8-bit stage against the target (0 = 256): a target lowered
         * under it is met after the wrap */
        if ((uint8_t)++machine.smp.timer_phase[t] == machine.smp.ram[0xFA + t]) {
            machine.smp.timer_phase[t] = 0;
            machine.smp.timer_out[t]++;
        }
    }
}
static void smp_tick64k(void) {
    if (!(machine.smp.control & 4)) return;
    if ((uint8_t)++machine.smp.timer_phase[2] == machine.smp.ram[0xFC]) {
        machine.smp.timer_phase[2] = 0;
        machine.smp.timer_out[2]++;
    }
}

/* Three setup instructions, 239 clear-loop iterations (last branch
 * untaken), then two five-cycle stores to the communication ports. */
enum {
    IPL_AA_BEFORE_READY = 5,
    IPL_BOOT_TICKS = 6 + 239 * 10 - 2 + 2 * IPL_AA_BEFORE_READY,
};

void snes_smp_ipl_start(void) {
    snes_smp_t *s = &machine.smp;
    s->pc = 0xFFC0;
    s->ipl_boot_ticks = IPL_BOOT_TICKS;
    s->ipl_state = s->ipl_pending = s->ipl_fresh1 = 0;
}

static void smp_ipl_tick(unsigned ticks) {
    snes_smp_t *s = &machine.smp;
    unsigned remaining = s->ipl_boot_ticks;
    if (remaining > IPL_AA_BEFORE_READY && remaining <= ticks + IPL_AA_BEFORE_READY) {
        memset(s->ram + 1, 0, 0xEF); /* the ROM clears $EF through $01 */
        s->sp = 0xEF;
        s->psw = 0x02 /* Z */;
        s->a = s->x = 0;
        smp_write(0xF4, 0xAA);
    }
    s->ipl_boot_ticks = remaining > ticks ? remaining - ticks : 0;
    if (!s->ipl_boot_ticks) {
        smp_write(0xF5, 0xBB);
        s->pc = 0xFFCF;
        snes_smp_port_write(2, s->ports_in[2]);
        snes_smp_port_write(3, s->ports_in[3]);
        snes_smp_port_write(0, s->ports_in[0]);
    }
}

/* advance by `cpu_cycles` of the 65816's clock: the SPC700 runs an uploaded
 * program unless SLEEP/STOP holds it, the timers tick either way, and the DSP renders
 * one stereo sample per 32 SPC cycles (1024000/32000) */
void snes_apu_run(uint32_t cpu_cycles) {
    snes_smp_t *s = &machine.smp;
    s->acc += (uint64_t)cpu_cycles * 1024000ULL;
    /* master/6: 21477272 Hz NTSC, 21281370 Hz PAL */
    const uint32_t cpu_hz = machine.pal ? 3546895u : 3579545u;
    uint64_t ticks = s->acc / cpu_hz;
    s->acc %= cpu_hz;
    while (ticks) {
        const uint64_t chunk = ticks < 16 ? ticks : 16;
        ticks -= chunk;
        s->tick64k = (uint8_t)(s->tick64k + chunk);
        while (s->tick64k >= 16) { s->tick64k -= 16; smp_tick64k(); }
        s->tick8k = (uint8_t)(s->tick8k + chunk);
        while (s->tick8k >= 128) { s->tick8k -= 128; smp_tick8k(); }
        s->dsp_acc += chunk;
        while (s->dsp_acc >= 32) { s->dsp_acc -= 32; snes_dsp_sample(); }
        if (s->ipl_boot_ticks) {
            smp_ipl_tick((unsigned)chunk);
            continue;
        }
        /* an instruction runs once the slices cover all of it: its port
         * accesses are its last cycles, so the S-CPU must not see them
         * early.  Started early, the echo of a byte reached the S-CPU an
         * instruction ahead of the read that follows it, and a driver
         * echoing then reading read the next byte. */
        int credit = s->credit + (int)chunk;
        while (s->ipl_state == 3 && !s->halted && credit >= smp_cycles[s->ram[s->pc]]) {
            credit -= (int)smp_step();
            if (s->pc >= 0xFFC0 && (s->control & 0x80)) snes_smp_ipl_start();
        }
        /* a taken branch's two extra cycles are paid by the next slice; an
         * idle SMP banks nothing */
        s->credit = s->ipl_state == 3 && !s->halted ? (int8_t)credit : 0;
    }
}

/* drain n stereo samples for the host */
unsigned snes_apu_read(int16_t *dst, unsigned n) {
    snes_dsp_t *d = &machine.dsp;
    unsigned got = 0;
    while (got < n && d->ring_r != d->ring_w) {
        *dst++ = d->ring[d->ring_r];
        d->ring_r = (d->ring_r + 1) & 8191;
        got++;
    }
    while (got < n) { *dst++ = 0; got++; } /* underrun: silence */
    return got;
}
