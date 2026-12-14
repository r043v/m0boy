/*
 * gbl_boot_hle - the console's boot ROM, rewritten as native code (gbl_boot_hle.h).
 *
 * The boot is a program; here it is the same program without the CPU: every
 * instruction of the real one is a step of cost taken from the runtime's own
 * cycle table (gbl_cycles.h), and each of its bus accesses is played when the
 * CPU would have made it, on the machine's bus (gbl_rd / gbl_wr): a store lands
 * in VRAM unless the PPU blocks it, a register write reaches the device at the
 * cycle the device will see.  The HLE follows the machine it runs on, whatever
 * its timing, and a phase keeps its duration when the cartridge changes it (the
 * logo, the checksum).  Devices (PPU, APU, timer) are brought to each access
 * with gbl_sync(): the state is the one the timed accesses produce, not a
 * picture of the real boot's end.
 *
 * When does an instruction access the bus, in this machine (measured against
 * the instruction trace, docs/platform/gbc/HLE.fr.md):
 *   - an instruction with one access (ld (rp),a, ldh a,(n), ld (nn),a, cp (hl)
 *     ...) accesses at start + cost - 4: its last M-cycle;
 *   - push, pop, call, ret access at start + cost, every byte at once, the high
 *     byte of a push first.
 *
 * A wait is the only thing that depends on the machine's clock: the boot polls
 * a register in a loop of `period` cycles.  The first poll that sees the wanted
 * value is found by skipping whole lines of polls (gbl_ppu_stable_until) instead
 * of polling them all.
 */
/* the cycle table as a declaration only (gbl_cycles.h) */
#define GBL_CYCLES_EXTERN
/* GBL_BOOT_HLE_TRACE_HOST: host builds may trace (GBL_BOOT_HLE_TRACE=<file>); never a device build */
#ifndef GBL_BOOT_HLE_TRACE_HOST
#define GBL_BOOT_HLE_TRACE_HOST 0
#endif
#include <string.h>
#include <inttypes.h>
#if GBL_BOOT_HLE_TRACE_HOST || GBL_HOST_REF
#include <stdio.h>
#include <stdlib.h>
#endif

#include "gbl_cycles.h"
#include "gbl_boot_hle.h"
#include "gbl_internal.h"

/* Instruction costs (T-cycles), straight from the runtime's table. */
#define C(op) gbl_cyc_main[op]
#define LD_SP_N   C(0x31)   /* ld sp,n    */
#define LD_RP_N   C(0x01)   /* ld rp,n    */
#define LD_R_N    C(0x06)   /* ld r,n     */
#define LD_H_N    C(0x26)   /* ld h,n     */
#define LD_H_A    C(0x67)   /* ld h,a     */
#define LD_D_A    C(0x57)   /* ld d,a     */
#define LD_R_A    C(0x4f)   /* ld r,a     */
#define LD_A_R    C(0x7f)   /* ld a,r     */
#define LD_A_RP   C(0x0a)   /* ld a,(rp)  */
#define LD_RP_A   C(0x02)   /* ld (rp),a  */
#define LD_C_A    C(0xe2)   /* ld (ff00+c),a */
#define LD_HL_A   C(0x77)   /* ld (hl),a  */
#define LD_HLI_A  C(0x22)   /* ld (hl+),a */
#define LD_HLD_A  C(0x32)   /* ld (hl-),a */
#define LDH_A_N   C(0xf0)   /* ldh a,(n)  */
#define LDH_N_A   C(0xe0)   /* ldh (n),a  */
#define LD_NN_A   C(0xea)   /* ld (nn),a  */
#define INC_RP    C(0x03)   /* inc rp     */
#define DEC_RP    C(0x0b)   /* dec rp     */
#define INC_R     C(0x04)   /* inc r      */
#define DEC_R     C(0x05)   /* dec r      */
#define BIT7_H    8u        /* bit 7,h   */
#define RL_R      8u        /* rl r       */
#define RLA       C(0x17)   /* rla        */
#define PUSH      C(0xc5)   /* push       */
#define POP       C(0xc1)   /* pop        */
#define CALL      C(0xcd)   /* call       */
#define RET       C(0xc9)   /* ret        */
#define JR        C(0x18)   /* jr         */
#define JR_NT     C(0x20)   /* jr cc (not taken) */
#define JR_T      (JR_NT + 4u)
#define CP_N      C(0xfe)   /* cp n       */
#define CP_HL     C(0xbe)   /* cp (hl)    */
#define ADD_A_HL  C(0x86)   /* add a,(hl) */
#define SUB_R     C(0x90)   /* sub r      */

typedef struct {
    uint32_t cyc;   /* start of the next instruction */
    uint32_t polls;
#if GBL_BOOT_HLE_TRACE_HOST || GBL_HOST_REF
    FILE *trace;    /* GBL_BOOT_HLE_TRACE=<file>: "<cycle> <pc>" per instruction */
#endif
} Boot;

/* Bring the devices to `cyc`. */
static void at(Boot *b, uint32_t cyc) {
    gbr.cyc = cyc;
    gbl_sync();
}

/* The instruction at `pc`, of `cost` cycles, register effects only. */
static void ins(Boot *b, uint16_t pc, uint32_t cost) {
#if GBL_BOOT_HLE_TRACE_HOST || GBL_HOST_REF
    if (b->trace) fprintf(b->trace, "%" PRIu32 " %04x\n", b->cyc, pc);
#endif
    (void)pc;
    b->cyc += cost;
}

/* The bus access of the instruction at `pc` (one access, its last M-cycle). */
static void st(Boot *b, uint16_t pc, uint16_t a, uint8_t v, uint32_t cost) {
    at(b, b->cyc + cost - 4u);
    gbl_wr(a, v);
    ins(b, pc, cost);
}
static uint8_t ld(Boot *b, uint16_t pc, uint16_t a, uint32_t cost) {
    at(b, b->cyc + cost - 4u);
    uint8_t v = gbl_rd(a);
    ins(b, pc, cost);
    return v;
}
/* push: both bytes at the end of the instruction, the high byte first */
static void push(Boot *b, uint16_t pc, uint16_t v, uint32_t cost) {
    at(b, b->cyc + cost);
    gbl_wr((uint16_t)(gbr.sp - 1u), (uint8_t)(v >> 8));
    gbl_wr((uint16_t)(gbr.sp - 2u), (uint8_t)v);
    gbr.sp = (uint16_t)(gbr.sp - 2u);
    ins(b, pc, cost);
}
/* A read of the cartridge (its header: the logo, the checksum): on the bus at
 * the same cycle, the byte from the machine's cartridge. */
static uint8_t cart(Boot *b, uint16_t pc, uint16_t a, uint32_t cost) {
    at(b, b->cyc + cost - 4u);
    uint8_t v = gbl_load_u8(gbl_rom + a);
    ins(b, pc, cost);
    return v;
}
static uint16_t pop(Boot *b, uint16_t pc) {
    at(b, b->cyc + POP);
    uint16_t v = (uint16_t)(gbl_rd(gbr.sp) | (uint16_t)(gbl_rd((uint16_t)(gbr.sp + 1u)) << 8));
    gbr.sp = (uint16_t)(gbr.sp + 2u);
    ins(b, pc, POP);
    return v;
}

/* First poll (start cycle) of a loop of `period` cycles whose read of register
 * $FF00+n, `off` cycles into the poll, sees (value & mask) == want.  The trace
 * gets the three instructions of every poll skipped (pc3 at 0, c0 and c0+c1). */
static uint32_t poll(Boot *b, uint8_t n, uint8_t mask, uint8_t want, uint32_t period, uint32_t off,
                     const uint16_t *pc3, uint32_t c0, uint32_t c1) {
    uint32_t t = b->cyc, polls = 0;
    for (;;) {
        at(b, t + off);
        if ((gbl_rd((uint16_t)(0xff00u + n)) & mask) == want) break;
        /* the register cannot change before the PPU's next transition: every
         * poll that reads before it sees the same value */
        uint32_t limit = gbl_ppu_stable_until(), now = t + off;
        uint32_t skip = limit > now ? (limit - 1u - now) / period : 0u;
        {   /* the read itself is made: the register's device latches it, as many
             * times as the real polls */
            uint32_t u = t;
            for (uint32_t k = skip + 1u; k; k--, u += period) {
                at(b, u + off);
                (void)gbl_rd((uint16_t)(0xff00u + n));
#if GBL_BOOT_HLE_TRACE_HOST || GBL_HOST_REF
                if (b->trace)
                    fprintf(b->trace, "%" PRIu32 " %04x\n%" PRIu32 " %04x\n%" PRIu32 " %04x\n", u, pc3[0], u + c0, pc3[1], u + c0 + c1, pc3[2]);
#endif
            }
        }
        t += (skip + 1u) * period;
        polls += skip + 1u;
    }
    b->polls += polls;
    return t;
}

/* The Nintendo logo of the cartridge header ($0104-$0133): hardware-mandated
 * data, what the boot ROM checks its own copy against. */
static const uint8_t logo_bytes[48] = {
    0xce, 0xed, 0x66, 0x66, 0xcc, 0x0d, 0x00, 0x0b, 0x03, 0x73, 0x00, 0x83,
    0x00, 0x0c, 0x00, 0x0d, 0x00, 0x08, 0x11, 0x1f, 0x88, 0x89, 0x00, 0x0e,
    0xdc, 0xcc, 0x6e, 0xe6, 0xdd, 0xdd, 0xd9, 0x99, 0xbb, 0xbb, 0x67, 0x63,
    0x6e, 0x0e, 0xec, 0xcc, 0xdd, 0xdc, 0x99, 0x9f, 0xbb, 0xb9, 0x33, 0x3e,
};
/* The (R) tile of the boot ROM ($00D8-$00DF): its own glyph, 8 bytes. */
static const uint8_t mark[8] = { 0x3c, 0x42, 0xb9, 0xa5, 0xb9, 0xa5, 0x42, 0x3c };

static void flags_sub(uint8_t a, uint8_t v) {
    uint16_t r = (uint16_t)(a - v);
    gbr.zr = (uint8_t)r; gbr.nf = 1; gbr.hf = (uint8_t)(((a ^ v ^ r) & 0x10u) != 0u); gbr.cf = (uint8_t)(a < v);
}
static uint8_t add(uint8_t a, uint8_t v) {
    uint16_t r = (uint16_t)(a + v);
    gbr.zr = (uint8_t)r; gbr.nf = 0; gbr.hf = (uint8_t)(((a ^ v ^ r) & 0x10u) != 0u); gbr.cf = (uint8_t)(r > 0xffu);
    return (uint8_t)r;
}

/* A boot that locks spins on a `jr` to itself: no access, nothing changes any
 * more but the clock and the devices.  It spins up to frame `in->lock_frame`
 * (0: it is left where it locks), instruction by instruction, so a comparison
 * at a frame budget sees the machine the real one leaves there. */
static int lock(Boot *b, const GblBootInput *in, GblBootInfo *out, uint16_t pc) {
    gbr.pc = pc;
    at(b, b->cyc);
    if (in) while (gbl_frame <= in->lock_frame) {
        ins(b, pc, JR_T);
        at(b, b->cyc);
    }
    if (out) { out->cycles = gbr.cyc; out->frames = gbl_frame; out->polls = b->polls; }
    return 1;
}

/* ---- DMG (the 256-byte boot ROM, Rev 1) ------------------------------------- */

/* $0096: two tile rows of the byte in C through A: four times the top bit of C
 * goes into A (twice: a pixel is two bits) and the top bit of A into C, with
 * BC pushed around the first pair (the pop brings C back before the second RL
 * C).  The carry is part of the way through: it comes in from the caller and
 * goes out to the next call. */
static uint8_t logo_rows(Boot *b, uint8_t a, uint8_t *cp, uint8_t *fp) {
    gbr.a = a; gbr.c = *cp; gbr.b = 4; gbr.cf = *fp;
    ins(b, 0x0096, LD_R_N);                       /* ld b,4 */
    for (uint8_t n = 4; n; n--) {
        push(b, 0x0098, gbr.bc, PUSH);
        uint8_t k;
        k = gbr.c; gbr.c = (uint8_t)((k << 1) | gbr.cf); gbr.cf = k >> 7; ins(b, 0x0099, RL_R);    /* rl c */
        k = a; a = (uint8_t)((k << 1) | gbr.cf); gbr.cf = k >> 7; gbr.a = a; ins(b, 0x009b, RLA);  /* rla */
        gbr.bc = pop(b, 0x009c);
        k = gbr.c; gbr.c = (uint8_t)((k << 1) | gbr.cf); gbr.cf = k >> 7; ins(b, 0x009d, RL_R);
        k = a; a = (uint8_t)((k << 1) | gbr.cf); gbr.cf = k >> 7; gbr.a = a; ins(b, 0x009f, RLA);
        gbr.b--; ins(b, 0x00a0, DEC_R);
        ins(b, 0x00a1, n > 1u ? JR_T : JR_NT);
    }
    *cp = gbr.c; *fp = gbr.cf;
    return a;
}
/* `call $0095` (ld c,a first) or `call $0096` at `pc_call`: the rows of the
 * byte, then $00A3-$00A7: two stores at HL and HL+2 (`ld (hl+),a ; inc hl`
 * twice), HL moves on by 4, ret. */
static void logo_call(Boot *b, uint16_t pc_call, uint8_t *a, uint8_t *c, uint8_t *f) {
    push(b, pc_call, (uint16_t)(pc_call + 3u), CALL);
    if (pc_call == 0x0028) { gbr.c = *a; ins(b, 0x0095, LD_R_A); }
    *a = logo_rows(b, *a, c, f);
    gbr.a = *a;
    st(b, 0x00a3, gbr.hl, *a, LD_HLI_A); gbr.hl++; ins(b, 0x00a4, INC_RP); gbr.hl++;
    st(b, 0x00a5, gbr.hl, *a, LD_HLI_A); gbr.hl++; ins(b, 0x00a6, INC_RP); gbr.hl++;
    gbr.pc = (uint16_t)(pc_call + 3u); gbr.sp = (uint16_t)(gbr.sp + 2u);
    at(b, b->cyc + RET); ins(b, 0x00a7, RET);
    *c = gbr.c; *f = gbr.cf;
}

/* One step of the scroll ($0060-$008D): two waits of twelve polls for line $90,
 * the note at steps $62 and $64, then SCY -= B.  `h` is the step counter before
 * the step; H goes on counting over both passes. */
static void dmg_scroll_step(Boot *b, uint8_t h, uint8_t bb) {
    uint8_t e = 2, c, a;
    static const uint16_t pc3[3] = { 0x0064, 0x0066, 0x0068 };
    ins(b, 0x0060, LD_R_N);
    do {   /* $0062: ld c,$0c at each pass of E */
        ins(b, 0x0062, LD_R_N); c = 0x0c;
        do {
            b->cyc = poll(b, 0x44, 0xff, 0x90, LDH_A_N + CP_N + JR_T, LDH_A_N - 4u, pc3, LDH_A_N, CP_N);
            a = ld(b, 0x0064, 0xff44, LDH_A_N);
            gbr.zr = (uint8_t)(a == 0x90u); gbr.nf = 0; gbr.hf = 0; gbr.cf = 0;
            ins(b, 0x0066, CP_N);
            ins(b, 0x0068, JR_NT);
            c--; ins(b, 0x006a, DEC_R); ins(b, 0x006b, c ? JR_T : JR_NT);
        } while (c);
        e--; ins(b, 0x006d, DEC_R); ins(b, 0x006e, e ? JR_T : JR_NT);
    } while (e);
    /* $0070: ld c,$13 ; inc h ; ld a,h ; ld e,$83 ; cp $62 ; jr z */
    ins(b, 0x0070, LD_R_N); gbr.c = 0x13;
    h++;                                  /* inc h: H counts the steps from 1 */
    ins(b, 0x0072, INC_RP); gbr.h = h;
    ins(b, 0x0073, LD_A_R); gbr.a = h;
    ins(b, 0x0074, LD_R_N); uint8_t note = 0x83;
    flags_sub(h, 0x62); ins(b, 0x0076, CP_N);
    if (h == 0x62u) ins(b, 0x0078, JR_T);
    else {
        ins(b, 0x0078, JR_NT);
        /* ld e,$c1 ; cp $64 ; jr nz */
        note = 0xc1; ins(b, 0x007a, LD_R_N);
        flags_sub(h, 0x64); ins(b, 0x007c, CP_N);
        ins(b, 0x007e, h == 0x64u ? JR_NT : JR_T);
        if (h != 0x64u) note = 0;
    }
    if (note) {
        /* ld a,e ; ld (ff00+c),a ; inc c ; ld a,$87 ; ld (ff00+c),a */
        gbr.a = note; ins(b, 0x0080, LD_A_R);
        st(b, 0x0081, (uint16_t)(0xff00u | gbr.c), note, LD_C_A);
        ins(b, 0x0082, INC_R); gbr.c++;
        ins(b, 0x0083, LD_R_N); gbr.a = 0x87;
        st(b, 0x0085, (uint16_t)(0xff00u | gbr.c), 0x87, LD_C_A);
    }
    /* $0086: ldh a,(ff42) ; sub b ; ldh (ff42),a ; dec d ; jr nz */
    a = ld(b, 0x0086, 0xff42, LDH_A_N);
    flags_sub(a, bb); a = (uint8_t)(a - bb);
    ins(b, 0x0088, SUB_R);
    st(b, 0x0089, 0xff42, a, LDH_N_A);
}

static int boot_dmg(Boot *b, const GblBootInput *in, GblBootInfo *out) {
    uint8_t a = 0, f = 0;
    gbr.sp = 0xfffe;

    /* $0000: SP=$FFFE, A=0, VRAM cleared from $9FFF down (the LCD is on since
     * power-on: LCDC=$91): every store goes through the bus, at its cycle. */
    ins(b, 0x0000, LD_SP_N);
    ins(b, 0x0003, 4u);                                   /* xor a */
    ins(b, 0x0004, LD_RP_N); gbr.hl = 0x9fff;
    for (unsigned i = 0; i < 0x2000u; i++) {
        st(b, 0x0007, gbr.hl, 0, LD_HLD_A); gbr.hl--;
        ins(b, 0x0008, BIT7_H);
        ins(b, 0x000a, i < 0x1fffu ? JR_T : JR_NT);
    }

    /* $000C: the audio channels set up, BGP=$FC. */
    ins(b, 0x000c, LD_RP_N); gbr.hl = 0xff26;
    ins(b, 0x000f, LD_R_N); gbr.c = 0x11;
    ins(b, 0x0011, LD_R_N); a = 0x80; gbr.a = a;
    st(b, 0x0013, gbr.hl, a, LD_HLD_A); gbr.hl--;
    st(b, 0x0014, (uint16_t)(0xff00u | gbr.c), a, LD_C_A);
    ins(b, 0x0015, INC_R); gbr.c++;
    ins(b, 0x0016, LD_R_N); a = 0xf3; gbr.a = a;
    st(b, 0x0018, (uint16_t)(0xff00u | gbr.c), a, LD_C_A);
    st(b, 0x0019, gbr.hl, a, LD_HLD_A); gbr.hl--;
    ins(b, 0x001a, LD_R_N); a = 0x77; gbr.a = a;
    st(b, 0x001c, gbr.hl, a, LD_HL_A);
    ins(b, 0x001d, LD_R_N); a = 0xfc; gbr.a = a;
    st(b, 0x001f, 0xff47, a, LDH_N_A);

    /* $0021: the logo ($0104-$0133), one tile per byte: four low-plane rows at
     * $8010+8n, two per call (the high plane stays clear).  The carry goes from
     * one byte to the next: the `cp $34` that ends the byte loop. */
    ins(b, 0x0021, LD_RP_N); gbr.de = 0x0104;
    ins(b, 0x0024, LD_RP_N); gbr.hl = 0x8010;
    for (unsigned i = 0; i < 48; i++) {
        a = cart(b, 0x0027, gbr.de, LD_A_RP);
        uint8_t c = a;
        logo_call(b, 0x0028, &a, &c, &f);             /* call $0095: ld c,a, the rows */
        logo_call(b, 0x002b, &a, &c, &f);             /* call $0096: the rows */
        ins(b, 0x002e, INC_RP); gbr.de++;
        ins(b, 0x002f, LD_R_A); a = gbr.e; gbr.a = a;
        flags_sub(a, 0x34); ins(b, 0x0030, CP_N);
        ins(b, 0x0032, i < 47u ? JR_T : JR_NT);
        f = gbr.cf;
    }
    gbr.b = 0;

    /* $0034: the (R) tile in the high plane at $8190-$819E. */
    ins(b, 0x0034, LD_RP_N); gbr.de = 0x00d8;
    ins(b, 0x0037, LD_R_N); gbr.b = 8;
    for (unsigned i = 0; i < 8; i++) {
        a = mark[i]; gbr.a = a; ins(b, 0x0039, LD_A_RP);
        ins(b, 0x003a, INC_RP); gbr.de++;
        st(b, 0x003b, gbr.hl, a, LD_HLI_A); gbr.hl++;
        ins(b, 0x003c, INC_RP); gbr.hl++;
        gbr.b--; ins(b, 0x003d, DEC_R);
        ins(b, 0x003e, i < 7u ? JR_T : JR_NT);
    }
    gbr.de = 0x0104;

    /* $0040: the tile map: $19 at $9910, $18..$01 down to $9904. */
    ins(b, 0x0040, LD_R_N); a = 0x19; gbr.a = a;
    st(b, 0x0042, 0x9910, a, LD_NN_A);
    ins(b, 0x0045, LD_RP_N); gbr.hl = 0x992f;
    ins(b, 0x0048, LD_R_N); gbr.c = 0x0c;
    for (;;) {
        a--; gbr.a = a; ins(b, 0x004a, DEC_R);
        if (!a) { ins(b, 0x004b, JR_T); break; }
        ins(b, 0x004b, JR_NT);
        st(b, 0x004d, gbr.hl, a, LD_HLD_A); gbr.hl--;
        gbr.c--; ins(b, 0x004e, DEC_R);
        if (!gbr.c) {
            ins(b, 0x004f, JR_NT);
            ins(b, 0x0051, LD_H_N); gbr.l = 0x0f;
            ins(b, 0x0053, JR);
            ins(b, 0x0048, LD_R_N); gbr.c = 0x0c;
        } else ins(b, 0x004f, JR_T);
    }
    /* $0055: SCY=$64, LCDC=$91 (the LCD is already on: power-on LCDC=$91). */
    ins(b, 0x0055, LD_H_A); gbr.h = 0;
    ins(b, 0x0056, LD_R_N); a = 0x64; gbr.a = a;
    ins(b, 0x0058, LD_D_A); gbr.d = a;
    st(b, 0x0059, 0xff42, a, LDH_N_A);
    ins(b, 0x005b, LD_R_N); a = 0x91; gbr.a = a;
    st(b, 0x005d, 0xff40, a, LDH_N_A);

    /* $005F: the scroll.  B=1: 100 steps of SCY-1 ; then B=0: 32 steps. */
    ins(b, 0x005f, INC_R); gbr.b = 1;
    uint8_t h = 0;   /* steps done before the current one */
    for (unsigned pass = 0; pass < 2; pass++) {
        uint8_t d = pass ? 0x20u : 0x64u;
        for (;;) {
            dmg_scroll_step(b, h, gbr.b);
            h++;
            ins(b, 0x008b, DEC_R); d--;
            if (!d) { ins(b, 0x008c, JR_NT); break; }
            ins(b, 0x008c, JR_T);
        }
        /* $008E: dec b ; jr nz,$00e0.  Not taken after the first pass: ld d,$20,
         * jr $0060 (32 steps, B=0).  Taken after the second. */
        gbr.b--; ins(b, 0x008e, DEC_R);
        if (!pass) {
            ins(b, 0x008f, JR_NT);
            ins(b, 0x0091, LD_R_N);
            ins(b, 0x0093, JR);
        } else ins(b, 0x008f, JR_T);
    }
    gbr.c = 0x13;

    /* $00E0: the logo of the header against the boot ROM's copy, byte by byte
     * up to $0133 (ld hl,$0104 ; ld de,$00a8), then the header checksum
     * ($0134-$014C), which ends in A=0. */
    ins(b, 0x00e0, LD_RP_N); gbr.hl = 0x0104;
    ins(b, 0x00e3, LD_RP_N); gbr.de = 0x00a8;
    for (unsigned i = 0; i < 48; i++) {
        a = logo_bytes[i]; gbr.a = a; ins(b, 0x00e6, LD_A_RP);   /* the boot ROM's own copy */
        ins(b, 0x00e7, INC_RP); gbr.de++;
        uint8_t v = cart(b, 0x00e8, gbr.hl, CP_HL);
        flags_sub(a, v);
        if (a != v) return lock(b, in, out, 0x00e9);
        ins(b, 0x00e9, JR_NT);
        ins(b, 0x00eb, INC_RP); gbr.hl++;
        ins(b, 0x00ec, LD_A_R); a = gbr.l; gbr.a = a;
        flags_sub(a, 0x34); ins(b, 0x00ed, CP_N);
        ins(b, 0x00ef, i < 47u ? JR_T : JR_NT);
    }
    ins(b, 0x00f1, LD_R_N); gbr.b = 0x19;
    for (unsigned i = 0; i < 25; i++) {
        /* ld a,b (the first pass only) ; add a,(hl) ; inc hl ; dec b ; jr nz,$00f4 */
        if (!i) { a = gbr.b; gbr.a = a; ins(b, 0x00f3, LD_A_R); }
        uint8_t v = cart(b, 0x00f4, gbr.hl, ADD_A_HL);
        a = add(a, v); gbr.a = a;
        ins(b, 0x00f5, INC_RP); gbr.hl++;
        gbr.b--; ins(b, 0x00f6, DEC_R);
        ins(b, 0x00f7, i < 24u ? JR_T : JR_NT);
    }
    {   /* add a,(hl) at $014D ; jr nz,$00fa: spins on itself */
        uint8_t v = cart(b, 0x00f9, gbr.hl, ADD_A_HL);
        a = add(a, v); gbr.a = a;
        if (a) return lock(b, in, out, 0x00fa);
        ins(b, 0x00fa, JR_NT);
    }
    /* $00FC: ld a,1 ; ldh ($ff50),a: the boot ROM leaves, the PC runs on into
     * $0100 with A=1 and the flags of the last ADD. */
    ins(b, 0x00fc, LD_R_N); gbr.a = 1;
    st(b, 0x00fe, 0xff50, 1, LDH_N_A);
    gbr.bc = 0x0013; gbr.de = 0x00d8; gbr.hl = 0x014d; gbr.sp = 0xfffe; gbr.pc = 0x0100; gbr.ime = 0;
    at(b, b->cyc);
    if (out) { out->cycles = gbr.cyc; out->frames = gbl_frame; out->polls = b->polls; }
    return 0;
}

int gbl_boot_hle(int variant, const GblBootInput *in, GblBootInfo *out) {
    Boot b;
    memset(&b, 0, sizeof b);
    b.cyc = gbr.cyc;
#if GBL_BOOT_HLE_TRACE_HOST || GBL_HOST_REF
    { const char *t = getenv("GBL_BOOT_HLE_TRACE"); if (t) b.trace = fopen(t, "w"); }
#endif
    int rc = -1;
    switch (variant) {
    case GBL_BOOT_DMG1: rc = boot_dmg(&b, in, out); break;
    default: (void)in; (void)out; break;   /* not run by this build yet */
    }
#if GBL_BOOT_HLE_TRACE_HOST || GBL_HOST_REF
    if (b.trace) fclose(b.trace);
#endif
    return rc;
}
