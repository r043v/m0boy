/* The Mega Drive's 68000: MdFull and its bus under the shared runtime
 * (targets/m68k/runtime, see m68k_cpu.h), for the interpreter
 * (md_full_cpu.c) and for the C the recompiler generates (md_full_code.c).
 *
 * The MD_EXT_BUS branches serve the two machines still built on MdFull: the
 * sound CPU of the Saturn and the Neo Geo. */
#ifndef M0BOY_MD_M68K_H
#define M0BOY_MD_M68K_H
#include "md_full.h"
#include <stdlib.h>
#include <stdio.h>

typedef MdFull M68kMachine;
#define m68k_execute md_full_execute
#define m68k_step_interp md_full_step_interp
#define m68k_step_native md_full_step_native
#define m68k_idle md_full_idle

#ifdef MD_TRACE
#include "md_trace.h"
#define M68K_TRACE md_trace
#endif
#ifdef MD_FIXED_REGISTER_BIT_TIMING
#define M68K_FIXED_BIT_TIME
#endif
#if __has_include("m68k_time.h")   /* a generated project: every file in one directory */
#include "m68k_time.h"
#include "m68k_trace.h"
#else
#include "../../m68k/runtime/m68k_time.h"
#include "../../m68k/runtime/m68k_trace.h"
#endif

/* ---- Bus: work RAM and ROM directly, the rest through md_full_bus.c -- */
/* The m68k_direct_* serve what is plain memory (1) or leave the access alone
 * (0).  Work RAM first; the cartridge's save RAM hides the ROM behind it. */
#define MD_IN_SRAM(m, a) (__builtin_expect((m)->sram_enable, 0) && (a) >= 0x200000u && (a) < 0x210000u)
static inline int m68k_direct_rd8(MdFull *m, uint32_t a, uint8_t *v) {
    if (a >= 0xff0000u) { *v = m->ram[a & 0xffffu]; return 1; }
    if (MD_IN_SRAM(m, a)) { *v = m->sram[a & 0xffffu]; return 1; }
    if (a < md_rom_size) { *v = md_rom[a]; return 1; }
    return 0;
}
static inline int m68k_direct_rd16(MdFull *m, uint32_t a, uint16_t *v) {
    if (a & 1u) return 0;
    if (a >= 0xff0000u) { const uint8_t *p = m->ram + (a & 0xffffu); *v = (uint16_t)(p[0] << 8 | p[1]); return 1; }
    if (MD_IN_SRAM(m, a)) { const uint8_t *p = m->sram + (a & 0xffffu); *v = (uint16_t)(p[0] << 8 | p[1]); return 1; }
    if (a + 1u < md_rom_size) { const uint8_t *p = md_rom + a; *v = (uint16_t)(p[0] << 8 | p[1]); return 1; }
    return 0;
}
static inline int m68k_direct_rd32(MdFull *m, uint32_t a, uint32_t *v) {
    const uint8_t *p;
    if (a & 1u) return 0;
    if (a >= 0xff0000u && a < 0xfffffeu) p = m->ram + (a & 0xffffu);
    else if (a + 3u < md_rom_size && !m->sram_enable) p = md_rom + a;
    else return 0;
    *v = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    return 1;
}
static inline int m68k_direct_wr8(MdFull *m, uint32_t a, uint8_t v) {
    if (a < 0xff0000u) return 0;
    m->ram[a & 0xffffu] = v;
    return 1;
}
static inline int m68k_direct_wr16(MdFull *m, uint32_t a, uint16_t v) {
    if (a < 0xff0000u || (a & 1u)) return 0;
    uint8_t *p = m->ram + (a & 0xffffu);
    p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
    return 1;
}
static inline int m68k_direct_wr32(MdFull *m, uint32_t a, uint32_t v) {
    if (a < 0xff0000u || a >= 0xfffffeu || (a & 1u)) return 0;
    uint8_t *p = m->ram + (a & 0xffffu);
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
    return 1;
}

static inline uint8_t m68k_rd8(MdFull *m, uint32_t a) {
    a &= 0xffffffu;
#ifdef MD_EXT_BUS
    if (m->ext_rd) {
        m->cycles += m->ext_rd_wait; m->frame_cycles += m->ext_rd_wait;
        if ((a >> 20) + 1u == m->win_ram_tag) return m->win_ram[a & 0xffffu];
        if (a - m->win_rom_lo < m->win_rom_len) return m->win_rom[a];
        return (uint8_t)m->ext_rd(m->ext_user, a, 1u);
    }
#endif
    M68K_T_RD(m, a, 1u);
    uint8_t v;
    return m68k_direct_rd8(m, a, &v) ? v : md_full_read8(m, a);
}
static inline uint16_t m68k_rd16(MdFull *m, uint32_t a) {
    a &= 0xffffffu;
#ifdef MD_EXT_BUS
    if (m->ext_rd) {
        m->cycles += m->ext_rd_wait; m->frame_cycles += m->ext_rd_wait;
        if ((a >> 20) + 1u == m->win_ram_tag)
            return (uint16_t)(m->win_ram[a & 0xffffu] << 8 | m->win_ram[(a + 1u) & 0xffffu]);
        if (a - m->win_rom_lo < m->win_rom_len) return (uint16_t)(m->win_rom[a] << 8 | m->win_rom[a + 1u]);
        return (uint16_t)m->ext_rd(m->ext_user, a, 2u);
    }
#endif
    M68K_T_RD(m, a, 2u);
    uint16_t v;
    return m68k_direct_rd16(m, a, &v) ? v : md_full_read16(m, a);
}
static inline void m68k_wr8(MdFull *m, uint32_t a, uint8_t v) {
    a &= 0xffffffu;
#ifdef MD_EXT_BUS
    if (m->ext_wr) {
#ifdef MD_SOUND_NATIVE
        if (m->win_rom_w && a - m->win_rom_lo < m->win_rom_len) { m->win_rom_w[a] = v; return; }
#endif
        if ((a >> 20) + 1u == m->win_ram_tag) m->win_ram[a & 0xffffu] = v;
        else m->ext_wr(m->ext_user, a, 1u, v);
        return;
    }
#endif
    M68K_T_WR(m, a, 1u, v);
    if (!m68k_direct_wr8(m, a, v)) md_full_write8(m, a, v);
}
static inline void m68k_wr16(MdFull *m, uint32_t a, uint16_t v) {
    a &= 0xffffffu;
#ifdef MD_EXT_BUS
    if (m->ext_wr) {
#ifdef MD_SOUND_NATIVE
        if (m->win_rom_w && a - m->win_rom_lo < m->win_rom_len) { m->win_rom_w[a] = (uint8_t)(v >> 8); m->win_rom_w[a + 1u] = (uint8_t)v; return; }
#endif
        if ((a >> 20) + 1u == m->win_ram_tag) {
            m->win_ram[a & 0xffffu] = (uint8_t)(v >> 8);
            m->win_ram[(a + 1u) & 0xffffu] = (uint8_t)v;
        } else m->ext_wr(m->ext_user, a, 2u, v);
        return;
    }
#endif
    M68K_T_WR(m, a, 2u, v);
    if (!m68k_direct_wr16(m, a, v)) md_full_write16(m, a, v);
}
/* A hook or another bus sees the two word cycles of a long. */
#if !defined(MD_TRACE) && !defined(MD_EXT_BUS)
#define M68K_BUS_DIRECT
#define M68K_BUS_SLOW   /* recompiled code, once the direct access has said no */
#define m68k_slow_rd8 md_full_read8
#define m68k_slow_rd16 md_full_read16
#define m68k_slow_rd32 md_full_read32
#define m68k_slow_wr8 md_full_write8
#define m68k_slow_wr16 md_full_write16
#define m68k_slow_wr32 md_full_write32
#define M68K_BUS_LONG
static inline uint32_t m68k_rd32(MdFull *m, uint32_t a) {
    uint32_t v;
    if (m68k_direct_rd32(m, a & 0xffffffu, &v)) return v;
    v = m68k_rd16(m, a);
    return v << 16 | m68k_rd16(m, a + 2u);
}
static inline void m68k_wr32(MdFull *m, uint32_t a, uint32_t v) {
    if (m68k_direct_wr32(m, a & 0xffffffu, v)) return;
    m68k_wr16(m, a, (uint16_t)(v >> 16));
    if (!m->fault) m68k_wr16(m, a + 2u, (uint16_t)v);
}
#endif

/* ---- Time: the manual's, and what recorders and other cores count ----- */
/* `mul_fixed` (the MAME ALU profile): MAME's 68000 table charges a flat 54
 * clocks (38 + 16) for MULU/MULS where the MC68000 charges 38 + 2n, 140 for
 * DIVU and 158 for DIVS where it varies with the microcode. */
/* Gens' Starscream core times DIVU/DIVS as constants (133 / 150 plus the effective address), overflow included. */
static inline int md_star_div(void) { static int f = -1; if (f < 0) { const char *e = getenv("DP_MD_STAR_DIV"); f = e == NULL ? 0 : (atoi(e) > 1 ? atoi(e) : 133); } return f; }   /* DP_MD_STAR_DIV=n: DIVU takes n cycles (default 133), DIVS n+17 */
/* Starscream's other fixed times that differ from the manual (opt-in, Gens compatibility):
 * BCHG/BCLR/BSET on Dn always pay the long-bit price (+2, no bit>=16 surcharge), CLR byte/word
 * to memory is 2 faster, CLR.L Dn 2 slower, TAS memory 4 slower, DBT 8, SUBQ.W #n,An 8. */
static inline int md_star_time(void) { static int f = -1; if (f < 0) f = getenv("DP_MD_STAR_TIME") != NULL; return f; }
/* DP_MD_STAR_TIME=n (n > 1): class mask for ablation (1 BCHG/BCLR/BSET Dn, 2 CLR memory, 4 CLR.L Dn, 8 TAS memory, 16 DBT/SUBQ); 1 or any non-number keeps all. */
static inline unsigned md_star_time_mask(void) { static int f = -1; if (f < 0) { const char *e = getenv("DP_MD_STAR_TIME"); int v = e ? atoi(e) : 0; f = v > 1 ? v : 0x1f; } return (unsigned)f; }
static inline int md_star_addq(void) { static int f = -1; if (f < 0) { const char *e = getenv("DP_MD_STAR_ADDQ"); f = e == NULL ? 0 : (atoi(e) > 1 ? atoi(e) : 0x1fe); } return f; }   /* bit n set: ADDQ.W #n,An costs 4 (default all) */   /* ADDQ.W An: Starscream 4 (breaks Sonic 1843S at frame 168: Gens matches the hardware 8) */
static inline unsigned md_star_adjust0(uint16_t op, unsigned c);
static inline unsigned md_star_adjust(uint16_t op, unsigned c) {   /* diagnostic: DP_MD_OPADJ=mask:val:delta (hex mask, hex val, decimal delta) */
    static int on = -1; static unsigned mk, vl; static int dl;
    if (on < 0) { const char *e = getenv("DP_MD_OPADJ"); on = 0; if (e && sscanf(e, "%x:%x:%d", &mk, &vl, &dl) == 3) on = 1; }
    c = md_star_adjust0(op, c);
    return (on && (op & mk) == vl) ? (unsigned)((int)c + dl) : c;
}
static inline unsigned md_star_adjust0(uint16_t op, unsigned c) {
    const unsigned top = op >> 12, mode = (op >> 3) & 7u, size = (op >> 6) & 3u;
    if (top == 0u && ((op & 0x0100u) || (op & 0x0f00u) == 0x0800u) && (op & 0x0138u) != 0x0108u)
        return (mode == 0u && size && (md_star_time_mask() & 1u)) ? c + 2u : c;
    if ((op & 0xff00u) == 0x4200u && size != 3u) {
        if (mode != 0u) {
            /* CLR.L (An) and CLR.L (xxx).W keep the manual time; every other CLR to memory is 2 faster
             * (measured against Gens on SoR 1845S: V-int overshoot and RAM dumps). */
            if (size == 2u && (mode == 2u || (mode == 7u && (op & 7u) == 0u))) return c;
            return (md_star_time_mask() & 2u) ? c - 2u : c;
        }
        return (size == 2u && (md_star_time_mask() & 4u)) ? c + 2u : c;
    }
    if ((op & 0xffc0u) == 0x4ac0u && mode != 0u) return (md_star_time_mask() & 8u) ? c + 4u : c;
    if (top == 5u && mode == 1u && ((md_star_addq() >> (((op >> 9) & 7u) ? ((op >> 9) & 7u) : 8u)) & 1) && (op & 0x0100u) == 0u && (size == 1u || size == 2u)) return 4u;   /* ADDQ.W/.L #n,An only (SUBQ stays 8): Starscream 4, manual 8 */
    if ((op & 0xf0f8u) == 0x50c8u && ((op >> 8) & 15u) == 0u) return (md_star_time_mask() & 16u) ? 8u : c;
    if ((op & 0xf1f8u) == 0x5148u) return (md_star_time_mask() & 16u) ? 8u : c;
    return c;
}
/* BCHG/BCLR/BSET on Dn take 2 more cycles for bits 16-31. */
#ifndef MD_FIXED_REGISTER_BIT_TIMING
#define M68K_BIT_TIME(bit) (((bit) & 31u) >= 16u && !md_star_time() ? 2u : 0u)
#endif
#define M68K_OP_TIME(op) (md_star_time() ? md_star_adjust(op, m68k_cycles(op)) : m68k_cycles(op))
#define M68K_MULU_TIME(m, src) ((m)->mul_fixed ? 16u : m68k_mulu_cycles(src))
#define M68K_MULS_TIME(m, src) ((m)->mul_fixed ? 16u : m68k_muls_cycles(src))
#define M68K_DIVU_TIME(m, dividend, src) \
    ((m)->mul_fixed ? 140u : md_star_div() ? (unsigned)md_star_div() : m68k_divu_cycles(dividend, src))
#define M68K_DIVS_TIME(m, dividend, src) \
    ((m)->mul_fixed ? 158u : md_star_div() ? (unsigned)md_star_div() + 17u : m68k_divs_cycles(dividend, src))
#ifdef MD_EXT_BUS
#define M68K_READ_WAIT(m) ((m)->ext_rd_wait)
#endif

#if __has_include("m68k_ops.h")
#include "m68k_ops.h"
#else
#include "../../m68k/runtime/m68k_ops.h"
#endif
#endif
