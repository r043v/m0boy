/* Fast path of the interpreter's common instructions, shared by the
 * SG-1000 and Game Gear cores: profiling (gm0, EMU_PROF) shows the
 * interpreted remainder runs a few short patterns -- LD A,(HL); OR A;
 * JR cc -- so the hot opcodes' families (LD r,r', LD r,n, ALU A,r,
 * INC/DEC, JR, DJNZ) skip the generic decoder and its switch machinery.
 * Everything else returns -1 and keeps the reference path; semantics,
 * cycles and the refresh counter are exactly the interpreter's
 * (z80_ops.h, z80.c).
 *
 * The including core defines Z80_FAST_FETCH(addr): its mapped opcode
 * fetch, never traced as a data read. */
#ifndef M0_Z80_FAST_H
#define M0_Z80_FAST_H
/* z80_ops.h must be included first: the helpers below are its semantics. */

/* Register access of the unprefixed encodings (z80_get/z80_set without a
 * decoded instruction); r 6 is the (HL) memory operand. */
static inline uint8_t zf_get(z80_t *c, unsigned r) {
    switch (r) {
    case 0: return c->b; case 1: return c->c; case 2: return c->d; case 3: return c->e;
    case 4: return c->h; case 5: return c->l; case 6: return z80_rd(c, c->hl); default: return c->a;
    }
}
static inline void zf_set(z80_t *c, unsigned r, uint8_t v) {
    switch (r) {
    case 0: c->b = v; break; case 1: c->c = v; break; case 2: c->d = v; break; case 3: c->e = v; break;
    case 4: c->h = v; break; case 5: c->l = v; break; case 6: z80_wr(c, c->hl, v); break; default: c->a = v; break;
    }
}


/* DD/FD-prefixed instructions that use IX/IY as HL does (with a displacement
 * for the memory operand).  The prefix is a second refresh increment; the
 * T-states are the plain instruction's plus 4, as z80_execute adds them.
 * Anything else (undocumented IXH/IXL forms, DDCB/FDCB, prefix chains)
 * returns -1. */
static inline int z80_fast_index(z80_t *c, int *jumped, unsigned prefix) {
    uint16_t *ix = prefix == 0xdd ? &c->ix : &c->iy;
    const uint8_t op = Z80_FAST_FETCH((uint16_t)(c->pc + 1));
    const unsigned x = op >> 6, y = (op >> 3) & 7, z = op & 7, p = y >> 1, q = y & 1;
    const int fop = (x == 2 && z == 6) || (x == 0 && z == 1 && q) || (x == 0 && (z == 4 || z == 5) && y == 6);
    int cycles;
    unsigned length;
    const uint16_t pc1 = (uint16_t)(c->pc + 2);
    if (x == 0) {
        if (z == 1 && !q && p == 2) { /* LD IX,nn */
            *ix = (uint16_t)(Z80_FAST_FETCH(pc1) | (Z80_FAST_FETCH((uint16_t)(pc1 + 1)) << 8));
            length = 4; cycles = 14;
        } else if (z == 1 && q) { /* ADD IX,rr */
            const uint16_t a = *ix, b = p == 2 ? *ix : *z80_pair(c, p, 0);
            const uint32_t v = (uint32_t)a + b;
            c->wz = (uint16_t)(a + 1);
            *ix = (uint16_t)v;
            c->f = (uint8_t)((c->f & (Z80_S | Z80_Z | Z80_PV)) | ((v >> 8) & (Z80_Y | Z80_X)) |
                             (((a ^ b ^ v) & 0x1000) ? Z80_H : 0) | (v >> 16));
            length = 2; cycles = 15;
        } else if (z == 2 && (y == 4 || y == 5)) { /* LD (nn),IX / LD IX,(nn) */
            const uint16_t a = (uint16_t)(Z80_FAST_FETCH(pc1) | (Z80_FAST_FETCH((uint16_t)(pc1 + 1)) << 8));
            c->wz = (uint16_t)(a + 1);
            if (q) *ix = z80_word(c, a); else z80_store_word(c, a, *ix);
            length = 4; cycles = 20;
        } else if (z == 3 && p == 2) { /* INC/DEC IX */
            *ix = (uint16_t)(*ix + (q ? -1 : 1));
            length = 2; cycles = 10;
        } else if ((z == 4 || z == 5) && y == 6) { /* INC/DEC (IX+d) */
            const uint16_t a = (uint16_t)(*ix + (int8_t)Z80_FAST_FETCH(pc1));
            c->wz = a;
            z80_wr(c, a, z80_incdec(c, z80_rd(c, a), z == 5));
            length = 3; cycles = 23;
        } else if (z == 6 && y == 6) { /* LD (IX+d),n */
            const uint16_t a = (uint16_t)(*ix + (int8_t)Z80_FAST_FETCH(pc1));
            c->wz = a;
            z80_wr(c, a, Z80_FAST_FETCH((uint16_t)(pc1 + 1)));
            length = 4; cycles = 19;
        } else return -1;
    } else if (x == 1) {
        if (op == 0x76) return -1;
        if (z == 6 && y != 6) { /* LD r,(IX+d) */
            const uint16_t a = (uint16_t)(*ix + (int8_t)Z80_FAST_FETCH(pc1));
            c->wz = a;
            zf_set(c, y, z80_rd(c, a));
            length = 3; cycles = 19;
        } else if (y == 6 && z != 6) { /* LD (IX+d),r */
            const uint16_t a = (uint16_t)(*ix + (int8_t)Z80_FAST_FETCH(pc1));
            c->wz = a;
            z80_wr(c, a, zf_get(c, z));
            length = 3; cycles = 19;
        } else return -1;
    } else if (x == 2 && z == 6) { /* ALU A,(IX+d) */
        const uint16_t a = (uint16_t)(*ix + (int8_t)Z80_FAST_FETCH(pc1));
        c->wz = a;
        z80_alu(c, y, z80_rd(c, a));
        length = 3; cycles = 19;
    } else if (x == 3) {
        if (op == 0xe5) { z80_push(c, *ix); length = 2; cycles = 15; }          /* PUSH IX */
        else if (op == 0xe1) { *ix = z80_pop(c); length = 2; cycles = 14; }     /* POP IX */
        else if (op == 0xe9) { c->pc = *ix; *jumped = 1; length = 0; cycles = 8; } /* JP (IX) */
        else return -1;
    } else return -1;
    if (length) c->pc = (uint16_t)(c->pc + length);
    c->r = (uint8_t)((c->r & 128) | ((c->r + 1) & 127)); /* the prefix's own refresh; the caller adds the opcode's */
    c->q = fop ? 1 : 0;
    c->li = 0;
    return cycles + (Z80_MSX_WAIT ? 2 : 0);
}

/* A PC also takes the CB and ED prefixes, port I/O and the flag opcodes here:
 * polling loops live on them.  Small targets keep them generic (flash size). */
#ifndef Z80_FAST_WIDE
#if defined(__x86_64__) || defined(__aarch64__)
#define Z80_FAST_WIDE 1
#else
#define Z80_FAST_WIDE 0
#endif
#endif

static inline void zf_refresh(z80_t *c) { c->r = (uint8_t)((c->r & 128) | ((c->r + 1) & 127)); }

/* CB xx: rotates, BIT, RES, SET on a register or (HL). */
static inline int z80_fast_cb(z80_t *c) {
    const uint8_t op = Z80_FAST_FETCH((uint16_t)(c->pc + 1));
    const unsigned x = op >> 6, y = (op >> 3) & 7, z = op & 7;
    c->pc = (uint16_t)(c->pc + 2);
    zf_refresh(c);
    const uint8_t v = zf_get(c, z);
    if (x == 1) {
        const uint8_t xy = z == 6 ? (uint8_t)(c->wz >> 8) : v;
        c->f = (uint8_t)((c->f & Z80_C) | Z80_H | (xy & (Z80_Y | Z80_X)) |
                         ((v & (1u << y)) ? ((y == 7) ? Z80_S : 0) : (Z80_Z | Z80_PV)));
        c->q = 1;
        c->li = 0;
        return (z == 6 ? 12 : 8) + (Z80_MSX_WAIT ? 2 : 0);
    }
    zf_set(c, z, x == 0 ? z80_rotate(c, v, y) : x == 2 ? (uint8_t)(v & ~(1u << y)) : (uint8_t)(v | (1u << y)));
    c->q = x == 0 ? 1 : 0;
    c->li = 0;
    return (z == 6 ? 15 : 8) + (Z80_MSX_WAIT ? 2 : 0);
}

/* ED xx: IN r,(C), OUT (C),r, ADC/SBC HL,rr and LD (nn),rr both ways. */
static inline int z80_fast_ed(z80_t *c) {
    const uint8_t op = Z80_FAST_FETCH((uint16_t)(c->pc + 1));
    const unsigned y = (op >> 3) & 7, z = op & 7, p = y >> 1, q = y & 1;
    if ((op >> 6) != 1 || z > 3) return -1;
    if (z == 3) {
        const uint16_t nn = (uint16_t)(Z80_FAST_FETCH((uint16_t)(c->pc + 2)) | (Z80_FAST_FETCH((uint16_t)(c->pc + 3)) << 8));
        c->pc = (uint16_t)(c->pc + 4);
        zf_refresh(c);
        c->wz = (uint16_t)(nn + 1);
        if (q) *z80_pair(c, p, 0) = z80_word(c, nn); else z80_store_word(c, nn, *z80_pair(c, p, 0));
        c->q = 0;
        c->li = 0;
        return 20 + (Z80_MSX_WAIT ? 2 : 0);
    }
    c->pc = (uint16_t)(c->pc + 2);
    zf_refresh(c);
    if (z == 0) {
        const uint8_t v = c->in(c->user, c->bc);
        c->wz = (uint16_t)(c->bc + 1);
        if (y != 6) zf_set(c, y, v);
        c->f = (uint8_t)((c->f & 1) | z80_szp(v));
        c->q = 1;
        c->li = 0;
        return 12 + (Z80_MSX_WAIT ? 2 : 0);
    }
    if (z == 1) {
        c->wz = (uint16_t)(c->bc + 1);
        c->out(c->user, c->bc, y == 6 ? 0 : zf_get(c, y));
        c->q = 0;
        c->li = 0;
        return 12 + (Z80_MSX_WAIT ? 2 : 0);
    }
    const uint16_t a = c->hl, b = *z80_pair(c, p, 0);
    c->wz = (uint16_t)(a + 1);
    const unsigned carry = c->f & 1;
    const uint32_t value = q ? (uint32_t)a + b + carry : (uint32_t)a - b - carry;
    const uint16_t r = (uint16_t)value;
    c->f = (uint8_t)(((r >> 8) & (Z80_S | Z80_Y | Z80_X)) | (r ? 0 : Z80_Z) |
                     (((a ^ b ^ r) & 0x1000) ? Z80_H : 0) | ((value >> 16) & 1) | (q ? 0 : Z80_N) |
                     ((((q ? ~(a ^ b) : (a ^ b)) & (a ^ r)) & 0x8000) ? Z80_PV : 0));
    c->hl = r;
    c->q = 1;
    c->li = 0;
    return 15 + (Z80_MSX_WAIT ? 2 : 0);
}

/* T-states of the instruction, or -1 when it needs the generic decoder.
 * *jumped: the instruction transferred control (the interpreter ends its
 * block there, exactly as when the generic path changes pc).  On success
 * the caller owns the refresh increment, once, as z80_execute does. */
static inline __attribute__((always_inline)) int z80_fast_op(z80_t *c, int *jumped, const unsigned op) {
    *jumped = 0;
    if (op == 0xdd || op == 0xfd) return z80_fast_index(c, jumped, op);
    const unsigned x = op >> 6, y = (op >> 3) & 7, z = op & 7;
    const int fop = x == 2 || (x == 3 && z == 6) ||
        (x == 0 && ((z == 1 && (y & 1)) || z == 4 || z == 5 || (z == 7 && Z80_FAST_WIDE)));
#define ZFO_RET(v) do { c->q = fop ? 1 : 0; c->li = 0; return (v) + (Z80_MSX_WAIT ? 1 : 0); } while (0)
    if (x == 1 && op != 0x76) { /* LD r,r': both sides in registers, or HL */
        if (z == 6) zf_set(c, y, z80_rd(c, c->hl));
        else if (y == 6) z80_wr(c, c->hl, zf_get(c, z));
        else zf_set(c, y, zf_get(c, z));
        c->pc = (uint16_t)(c->pc + 1);
        ZFO_RET(z == 6 || y == 6 ? 7 : 4);
    }
    if (x == 0) {
        if (z == 6) { /* LD r,n / LD (HL),n */
            zf_set(c, y, Z80_FAST_FETCH((uint16_t)(c->pc + 1)));
            c->pc = (uint16_t)(c->pc + 2);
            ZFO_RET(y == 6 ? 10 : 7);
        }
        if (z == 4 || z == 5) { /* INC/DEC r / (HL) */
            if (y == 6) z80_wr(c, c->hl, z80_incdec(c, z80_rd(c, c->hl), z == 5));
            else zf_set(c, y, z80_incdec(c, zf_get(c, y), z == 5));
            c->pc = (uint16_t)(c->pc + 1);
            ZFO_RET(y == 6 ? 11 : 4);
        }
        if (z == 3) { /* INC/DEC rr */
            uint16_t *p = z80_pair(c, y >> 1, 0);
            *p = (uint16_t)(*p + (y & 1 ? -1 : 1));
            c->pc = (uint16_t)(c->pc + 1);
            ZFO_RET(6);
        }
        if (z == 1) { /* LD rr,nn / ADD HL,rr */
            uint16_t *p = z80_pair(c, y >> 1, 0);
            if (y & 1) {
                const uint16_t a = c->hl, b = *p;
                const uint32_t v = (uint32_t)a + b;
                c->wz = (uint16_t)(a + 1);
                c->hl = (uint16_t)v;
                c->f = (uint8_t)((c->f & (Z80_S | Z80_Z | Z80_PV)) | ((v >> 8) & (Z80_Y | Z80_X)) |
                                 (((a ^ b ^ v) & 0x1000) ? Z80_H : 0) | (v >> 16));
                c->pc = (uint16_t)(c->pc + 1);
                ZFO_RET(11);
            }
            *p = (uint16_t)(Z80_FAST_FETCH((uint16_t)(c->pc + 1)) |
                            (Z80_FAST_FETCH((uint16_t)(c->pc + 2)) << 8));
            c->pc = (uint16_t)(c->pc + 3);
            ZFO_RET(10);
        }
        if (z == 2 && y < 4) { /* LD A,(BC/DE) / LD (BC/DE),A */
            const uint16_t a = (y & 2) ? c->de : c->bc;
            if (y & 1) { c->a = z80_rd(c, a); c->wz = (uint16_t)(a + 1); }
            else { c->wz = (uint16_t)((c->a << 8) | ((a + 1) & 0xff)); z80_wr(c, a, c->a); }
            c->pc = (uint16_t)(c->pc + 1);
            ZFO_RET(7);
        }
        if (z == 2 && (y == 4 || y == 5)) { /* LD (nn),HL / LD HL,(nn) */
            const uint16_t a = (uint16_t)(Z80_FAST_FETCH((uint16_t)(c->pc + 1)) |
                                          (Z80_FAST_FETCH((uint16_t)(c->pc + 2)) << 8));
            c->wz = (uint16_t)(a + 1);
            if (y & 1) c->hl = z80_word(c, a); else z80_store_word(c, a, c->hl);
            c->pc = (uint16_t)(c->pc + 3);
            ZFO_RET(16);
        }
        if (z == 7 && y < 4) { /* RLCA, RRCA, RLA, RRA */
            const uint8_t saved = c->f;
            c->a = z80_rotate(c, c->a, y);
            c->f = (uint8_t)((saved & (Z80_S | Z80_Z | Z80_PV)) | (c->a & (Z80_Y | Z80_X)) | (c->f & 1));
            c->pc = (uint16_t)(c->pc + 1);
            ZFO_RET(4);
        }
        if (z == 0 && y == 1) { /* EX AF,AF' */
            const uint16_t af = (uint16_t)((c->a << 8) | c->f);
            c->a = (uint8_t)(c->af2 >> 8); c->f = (uint8_t)c->af2; c->af2 = af;
            c->pc = (uint16_t)(c->pc + 1);
            ZFO_RET(4);
        }
        if (z == 2 && y >= 6) { /* LD A,(nn) / LD (nn),A */
            const uint16_t a = (uint16_t)(Z80_FAST_FETCH((uint16_t)(c->pc + 1)) |
                                          (Z80_FAST_FETCH((uint16_t)(c->pc + 2)) << 8));
            if (y & 1) { c->a = z80_rd(c, a); c->wz = (uint16_t)(a + 1); }
            else { c->wz = (uint16_t)((c->a << 8) | ((a + 1) & 0xff)); z80_wr(c, a, c->a); }
            c->pc = (uint16_t)(c->pc + 3);
            ZFO_RET(13);
        }
        if (z == 0 && y == 1) { /* EX AF,AF' */
            const uint16_t af = (uint16_t)((c->a << 8) | c->f);
            c->a = (uint8_t)(c->af2 >> 8); c->f = (uint8_t)c->af2; c->af2 = af;
            c->pc = (uint16_t)(c->pc + 1);
            ZFO_RET(4);
        }
        if (z == 0 && (y == 0 || y >= 3)) { /* NOP / JR / JR cc */
            if (y == 0) { c->pc = (uint16_t)(c->pc + 1); ZFO_RET(4); }
            if (y == 3 || z80_condition(c, y - 4)) {
                c->pc = (uint16_t)(c->pc + 2 + (int8_t)Z80_FAST_FETCH((uint16_t)(c->pc + 1)));
                c->wz = c->pc;
                *jumped = 1;
                ZFO_RET(12);
            }
            c->pc = (uint16_t)(c->pc + 2);
            ZFO_RET(7);
        }
        if (z == 0 && y == 2) { /* DJNZ */
            const int8_t disp = (int8_t)Z80_FAST_FETCH((uint16_t)(c->pc + 1));
            c->pc = (uint16_t)(c->pc + 2);
            if (--c->b) {
                c->pc = (uint16_t)(c->pc + disp);
                c->wz = c->pc;
                *jumped = 1;
                ZFO_RET(13);
            }
            ZFO_RET(8);
        }
        if (Z80_FAST_WIDE && z == 7) { /* DAA, CPL, SCF, CCF */
            if (y == 4) z80_daa(c);
            else if (y == 5) { c->a = (uint8_t)~c->a; c->f = (uint8_t)((c->f & (Z80_S | Z80_Z | Z80_PV | Z80_C)) | Z80_H | Z80_N | (c->a & (Z80_Y | Z80_X))); }
            else if (y == 6) {
                const uint8_t xy = c->q ? (uint8_t)(c->a & 0x28) : (uint8_t)((c->f | c->a) & 0x28);
                c->f = (uint8_t)((c->f & (Z80_S | Z80_Z | Z80_PV)) | Z80_C | xy);
            } else {
                const unsigned carry = c->f & 1;
                const uint8_t xy = c->q ? (uint8_t)(c->a & 0x28) : (uint8_t)((c->f | c->a) & 0x28);
                c->f = (uint8_t)((c->f & (Z80_S | Z80_Z | Z80_PV)) | (carry ? Z80_H : Z80_C) | xy);
            }
            c->pc = (uint16_t)(c->pc + 1);
            ZFO_RET(4);
        }
        return -1;
    }
    if (x == 2) { /* ALU A,r / A,(HL) */
        z80_alu(c, y, zf_get(c, z));
        c->pc = (uint16_t)(c->pc + 1);
        ZFO_RET(z == 6 ? 7 : 4);
    }
    if (x == 3) {
        const unsigned p = y >> 1, q = y & 1;
        switch (z) {
        case 0: /* RET cc */
            if (z80_condition(c, y)) { c->pc = z80_pop(c); c->wz = c->pc; *jumped = 1; ZFO_RET(11); }
            c->pc = (uint16_t)(c->pc + 1);
            ZFO_RET(5);
        case 1:
            if (!q) { /* POP rr */
                const uint16_t v = z80_pop(c);
                if (p == 3) { c->a = (uint8_t)(v >> 8); c->f = (uint8_t)v; }
                else *z80_pair(c, p, 0) = v;
                c->pc = (uint16_t)(c->pc + 1);
                ZFO_RET(10);
            }
            if (p == 0) { c->pc = z80_pop(c); c->wz = c->pc; *jumped = 1; ZFO_RET(10); } /* RET */
            if (p == 1) { /* EXX */
                uint16_t v = c->bc; c->bc = c->bc2; c->bc2 = v;
                v = c->de; c->de = c->de2; c->de2 = v;
                v = c->hl; c->hl = c->hl2; c->hl2 = v;
                c->pc = (uint16_t)(c->pc + 1);
                ZFO_RET(4);
            }
            if (p == 2) { c->pc = c->hl; *jumped = 1; ZFO_RET(4); } /* JP (HL) */
            c->sp = c->hl; /* LD SP,HL */
            c->pc = (uint16_t)(c->pc + 1);
            ZFO_RET(6);
        case 2: { /* JP cc,nn */
            const uint16_t nn = (uint16_t)(Z80_FAST_FETCH((uint16_t)(c->pc + 1)) | (Z80_FAST_FETCH((uint16_t)(c->pc + 2)) << 8));
            c->wz = nn;
            if (z80_condition(c, y)) { c->pc = nn; *jumped = 1; } else c->pc = (uint16_t)(c->pc + 3);
            ZFO_RET(10);
        }
        case 3:
            if (y == 0) { /* JP nn */
                c->pc = (uint16_t)(Z80_FAST_FETCH((uint16_t)(c->pc + 1)) | (Z80_FAST_FETCH((uint16_t)(c->pc + 2)) << 8));
                c->wz = c->pc;
                *jumped = 1;
                ZFO_RET(10);
            }
            if (y == 5) { const uint16_t v = c->de; c->de = c->hl; c->hl = v; c->pc = (uint16_t)(c->pc + 1); ZFO_RET(4); } /* EX DE,HL */
            if (y == 4) { /* EX (SP),HL */
                const uint16_t v = z80_word(c, c->sp);
                z80_store_word(c, c->sp, c->hl);
                c->hl = v;
                c->wz = v;
                c->pc = (uint16_t)(c->pc + 1);
                ZFO_RET(19);
            }
            if (!Z80_FAST_WIDE) return -1;
            if (y == 1) return z80_fast_cb(c);
            if (y == 2 || y == 3) { /* OUT (n),A / IN A,(n) */
                const uint16_t n = Z80_FAST_FETCH((uint16_t)(c->pc + 1));
                const uint16_t port = (uint16_t)((c->a << 8) | n);
                c->pc = (uint16_t)(c->pc + 2);
                if (y == 2) { c->wz = (uint16_t)((c->a << 8) | ((n + 1) & 0xff)); c->out(c->user, port, c->a); }
                else { c->wz = (uint16_t)(port + 1); c->a = c->in(c->user, port); }
                ZFO_RET(11);
            }
            c->iff1 = c->iff2 = (y == 7); /* DI, EI */
            c->ei_delay = y == 7 ? 2 : 0;
            c->pc = (uint16_t)(c->pc + 1);
            ZFO_RET(4);
        case 4: { /* CALL cc,nn */
            const uint16_t nn = (uint16_t)(Z80_FAST_FETCH((uint16_t)(c->pc + 1)) | (Z80_FAST_FETCH((uint16_t)(c->pc + 2)) << 8));
            c->pc = (uint16_t)(c->pc + 3);
            c->wz = nn;
            if (z80_condition(c, y)) { z80_push(c, c->pc); c->pc = nn; *jumped = 1; ZFO_RET(17); }
            ZFO_RET(10);
        }
        case 5:
            if (!q) { /* PUSH rr */
                z80_push(c, p == 3 ? (uint16_t)((c->a << 8) | c->f) : *z80_pair(c, p, 0));
                c->pc = (uint16_t)(c->pc + 1);
                ZFO_RET(11);
            }
            if (p == 0) { /* CALL nn */
                const uint16_t nn = (uint16_t)(Z80_FAST_FETCH((uint16_t)(c->pc + 1)) | (Z80_FAST_FETCH((uint16_t)(c->pc + 2)) << 8));
                c->wz = nn;
                z80_push(c, (uint16_t)(c->pc + 3));
                c->pc = nn;
                *jumped = 1;
                ZFO_RET(17);
            }
            return Z80_FAST_WIDE && p == 2 ? z80_fast_ed(c) : -1; /* ED; DD and FD came first */
        case 6: /* ALU A,n */
            z80_alu(c, y, Z80_FAST_FETCH((uint16_t)(c->pc + 1)));
            c->pc = (uint16_t)(c->pc + 2);
            ZFO_RET(7);
        default: /* RST */
            z80_push(c, (uint16_t)(c->pc + 1));
            c->pc = (uint16_t)(y * 8);
            c->wz = c->pc;
            *jumped = 1;
            ZFO_RET(11);
        }
    }
    return -1;
}
#undef ZFO_RET

/* On a PC every opcode gets its own copy of the decoder above, where the
 * opcode is a constant and the field tests fold away: one indirect jump
 * instead of a walk down the cascade.  Small targets keep the single copy. */
static inline __attribute__((always_inline)) int z80_fast(z80_t *c, int *jumped) {
    const uint8_t op = Z80_FAST_FETCH(c->pc);
#if Z80_FAST_WIDE
#define ZF_1(n) case (n): return z80_fast_op(c, jumped, (n));
#define ZF_4(n) ZF_1(n) ZF_1((n) + 1) ZF_1((n) + 2) ZF_1((n) + 3)
#define ZF_16(n) ZF_4(n) ZF_4((n) + 4) ZF_4((n) + 8) ZF_4((n) + 12)
#define ZF_64(n) ZF_16(n) ZF_16((n) + 16) ZF_16((n) + 32) ZF_16((n) + 48)
    switch (op) {
        ZF_64(0) ZF_64(64) ZF_64(128) ZF_64(192)
    }
    __builtin_unreachable();
#undef ZF_1
#undef ZF_4
#undef ZF_16
#undef ZF_64
#else
    return z80_fast_op(c, jumped, op);
#endif
}

/* z80_step through the fast path: interrupts, HALT and the opcodes it declines
 * go to the reference z80_step.  Same states, cycles included. */
static inline unsigned z80_step_fast(z80_t *c) {
    if (__builtin_expect(c->nmi | c->halted | c->fault | (c->irq && c->iff1 && !c->ei_delay), 0)) return z80_step(c);
    int jumped;
    const int cycles = z80_fast(c, &jumped);
    if (cycles < 0) return z80_step(c);
    c->r = (uint8_t)((c->r & 128) | ((c->r + 1) & 127));
    z80_finish(c, (unsigned)cycles);
    return (unsigned)cycles;
}

/* A waiting loop of an interpreted Z80, spent at once.  Call it after a step
 * that did not move pc forward.  `room`: T-states that may pass with nothing
 * from outside changing (no interrupt line, no other bus master); addresses
 * below `ram_end` are plain memory, code and polled flags must be there.
 * Returns the T-states consumed, already added to c->cycles; the state is the
 * one stepping would have reached.
 *  - HALT: refresh cycles until something happens.
 *  - DJNZ $: the taken laps.
 *  - polling loop made of NOP, EI, LD A,(nn), OR A, AND A, AND n, CP n and
 *    jumps: nothing but A and F can change, so one lap is run for real and, if
 *    it comes back with the same A and F, every later one is identical. */
static inline unsigned z80_idle(z80_t *c, unsigned room, uint16_t ram_end) {
    if (c->nmi | c->fault | c->ei_delay | (c->irq && c->iff1)) return 0;
    if (c->halted) {
        const unsigned n = room / 4u;
        c->cycles += n * 4u;
        c->r = (uint8_t)((c->r & 128) | ((c->r + n) & 127));
        return n * 4u;
    }
    const uint16_t start = c->pc;
    if (start >= ram_end - 4u) return 0;
    uint8_t op = Z80_FAST_FETCH(start);
    if (op == 0x10) {
        if (Z80_FAST_FETCH((uint16_t)(start + 1)) != 0xfe) return 0;
        unsigned n = (uint8_t)(c->b - 1);
        if (n > room / 13u) n = room / 13u;
        c->b = (uint8_t)(c->b - n);
        c->cycles += n * 13u;
        c->r = (uint8_t)((c->r & 128) | ((c->r + n) & 127));
        return n * 13u;
    }
    if (op != 0x3a && op != 0xfb) return 0;
    const uint8_t a = c->a, f = c->f, r = c->r;
    unsigned spent = 0;
    for (unsigned i = 0; i < 12u; ++i) {
        const uint16_t pc = c->pc;
        if (pc >= ram_end - 4u || spent + 13u > room) break;
        op = Z80_FAST_FETCH(pc);
        if (op == 0x3a) {
            if ((uint16_t)(Z80_FAST_FETCH((uint16_t)(pc + 1)) | Z80_FAST_FETCH((uint16_t)(pc + 2)) << 8) >= ram_end) break;
        } else if (!(op == 0x00 || op == 0xfb || op == 0xb7 || op == 0xa7 || op == 0xe6 || op == 0xfe ||
                     op == 0x18 || (op & 0xe7) == 0x20 || op == 0xc3 || (op & 0xc7) == 0xc2))
            break;
        spent += z80_step_fast(c);
        if (c->pc == start && !c->ei_delay) {
            if (c->a != a || c->f != f) break;
            const unsigned n = (room - spent) / spent, refresh = (unsigned)(c->r - r) & 127u;
            c->cycles += n * spent;
            c->r = (uint8_t)((c->r & 128) | ((c->r + n * refresh) & 127));
            return spent + n * spent;
        }
    }
    return spent;
}
#endif
