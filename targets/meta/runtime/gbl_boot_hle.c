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
#include "gbl_timing_layout.h"

/* A host that records the start of the running instruction (a runtime variant
 * that times devices from it) defines this; the hardware runtime does not. */
#ifndef GBL_BOOT_INSN_AT
#define GBL_BOOT_INSN_AT(cycle) ((void)0)
#endif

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
    uint8_t frozen;
    uint8_t mgb;            /* DMG program of the Game Boy Pocket: A = $FF at the hand-off */
    uint8_t dmg0;           /* early DMG program: its hand-off registers, DMG timing */
    uint8_t dmg;            /* AGB boot only: the cartridge is DMG-only */ /* 1: the bus effects no longer bring the devices along
                     * (gbl_sync): the real boot's remaining instructions (logo
                     * check, checksum, the $FF50 write) touch nothing the
                     * devices materialize on, and the next scheduled device
                     * event is past the hand-off, so the real machine's view
                     * of the PPU and the timer stays where the last read left
                     * it.  The HLE must freeze the same way. */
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
    GBL_BOOT_INSN_AT(b->cyc);
    if (!b->frozen) at(b, b->cyc + cost - 4u);
    gbl_wr(a, v);
    ins(b, pc, cost);
}
static uint8_t ld(Boot *b, uint16_t pc, uint16_t a, uint32_t cost) {
    GBL_BOOT_INSN_AT(b->cyc);
    if (!b->frozen) at(b, b->cyc + cost - 4u);
    uint8_t v = gbl_rd(a);
    ins(b, pc, cost);
    return v;
}
/* push: both bytes at the end of the instruction, the high byte first */
static void push(Boot *b, uint16_t pc, uint16_t v, uint32_t cost) {
    GBL_BOOT_INSN_AT(b->cyc);
    at(b, b->cyc + cost);
    gbl_wr((uint16_t)(gbr.sp - 1u), (uint8_t)(v >> 8));
    gbl_wr((uint16_t)(gbr.sp - 2u), (uint8_t)v);
    gbr.sp = (uint16_t)(gbr.sp - 2u);
    ins(b, pc, cost);
}
/* A read of the cartridge (its header: the logo, the checksum): on the bus at
 * the same cycle, the byte from the machine's cartridge. */
static uint8_t cart(Boot *b, uint16_t pc, uint16_t a, uint32_t cost) {
    GBL_BOOT_INSN_AT(b->cyc);
    if (!b->frozen) at(b, b->cyc + cost - 4u);
    uint8_t v = gbl_rd(a);
    ins(b, pc, cost);
    return v;
}
static uint16_t pop(Boot *b, uint16_t pc) {
    GBL_BOOT_INSN_AT(b->cyc);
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
        GBL_BOOT_INSN_AT(t);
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
                GBL_BOOT_INSN_AT(u);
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

/* The boot's last full sync of the real machine is a LY=144 flip: the line
 * start brings the frame housekeeping along, the timer with it, and whatever
 * runs after it (the polls that fall through, the frozen tail) advances
 * nothing.  The timer's view therefore lands on that flip's cycle: the
 * line_start the last sync crossed, plus `at_flip`, the distance to the cycle
 * the real machine syncs on (DMG: the first instruction boundary of the last
 * wait after the flip; no-animation boots: the native line starts two dots
 * before the enable the housekeeping runs on).  The two state structs are not exported (gbl_ppu.c,
 * gbl_core.c); the layout header gives the offsets the assembly uses. */
static void handoff_timer_view(unsigned at_flip) {
    extern uint8_t gbl_ppu_state[], gbl_timer_state[];
    uint32_t flip;
    memcpy(&flip, gbl_ppu_state + GBL_P_LINE_START, 4);
    flip += at_flip;
    memcpy(gbl_timer_state + GBL_T_TIMA_SYNC, &flip, 4);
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
static void dmg_scroll_step(Boot *b, uint8_t h, uint8_t bb, int last) {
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
    /* The last step is the boot's last device access: after its final wait
     * the real machine syncs nothing (the SCY read and write bring no timer
     * along; only the LY=144 flip did).  Freeze here, not after the step. */
    if (last) b->frozen = 1;
    /* $0070: ld c,$13 ; inc h ; ld a,h ; ld e,$83 ; cp $62 ; jr z */
    ins(b, 0x0070, LD_R_N); gbr.c = 0x13;
    h++;                                  /* inc h: H counts the steps from 1 */
    ins(b, 0x0072, INC_R); gbr.h = h;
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
            dmg_scroll_step(b, h, gbr.b, pass && d == 1);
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
    /* MGB: the one byte that differs from DMG (public documentation; not measured here) */
    const uint8_t unit = b->mgb ? 0xff : 1;
    ins(b, 0x00fc, LD_R_N); gbr.a = unit;
    st(b, 0x00fe, 0xff50, unit, LDH_N_A);
    gbr.bc = 0x0013; gbr.de = 0x00d8; gbr.hl = 0x014d; gbr.sp = 0xfffe; gbr.pc = 0x0100; gbr.ime = 0;
    if (b->dmg0) { /* public documentation; not measured here */
        gbr.bc = 0xff13; gbr.de = 0x00c1; gbr.hl = 0x8403;
        gbr.zr = 1; gbr.cf = gbr.hf = gbr.nf = 0;
    }
    /* The hand-off itself is not a device access: the devices keep the frozen
     * view, only the clock lands on the hand-off cycle. */
    gbr.cyc = b->cyc;
    GBL_BOOT_INSN_AT(gbr.cyc); /* the cartridge's first instruction */
    handoff_timer_view(4);
    if (out) { out->cycles = gbr.cyc; out->frames = gbl_frame; out->polls = b->polls; }
    return 0;
}

/* ---- AGB (the GB mode of the GBA: 2304 bytes, one frame) --------------------
 *
 * No VRAM clear, no animation: the boot waits for line 144 of frame 0, reads
 * the cartridge's CGB flag ($0143) to pick its mode, and waits for the wrap
 * into frame 1 (LY=0).  Everything is on the frame clock: the same deltas
 * from the poll hits reproduce the hand-off on every cartridge (measured
 * against the --log traces, Crystal in CGB mode and Super Mario Land in DMG
 * mode: hand-off at 71 188 / 71 200 cycles, frame 1).
 *
 * The mode writes: CGB keeps the console in CGB mode (KEY0=$C0); a DMG
 * cartridge gets the AGB's DMG-compatibility palettes and KEY0=$04. */
static const uint8_t agb_dmg_obj_pal[8] = {0xff, 0x7f, 0x1f, 0x42, 0xf2, 0x1c, 0x00, 0x00};
static const uint8_t agb_dmg_bg_pal[8]  = {0xff, 0x7f, 0xef, 0x1b, 0x80, 0x61, 0x00, 0x00};

static void agb_pal8(Boot *b, uint16_t idx, uint16_t data, const uint8_t *pal) {
    /* idx write, then eight data writes 20 cycles apart (access at start+8). */
    ins(b, 0x025f, 8);
    st(b, 0x0263, idx, 0x80, LDH_N_A);
    for (unsigned i = 0; i < 8; i++) {
        ins(b, 0x0267, 8);
        st(b, 0x026b, data, pal[i], LDH_N_A);
    }
}

static int boot_agb(Boot *b, const GblBootInput *in, GblBootInfo *out) {
    static const uint16_t poll_pcs[3] = {0x0075, 0x0077, 0x0079};
    static const uint16_t poll2_pcs[3] = {0x007e, 0x0080, 0x0082};
    uint32_t t;
    (void)in;
    gbr.sp = 0xfffe;

    /* $0000-$0052: four HRAM bytes ($FFFA-$FFFD = 39 01 2E 00, ld (nn),a),
     * SCY=SCX=0, the audio channels (silent: NR25=0, NR12=$13), LCDC=$91.
     * Every access cycle below is the measured one (access at start+cost-4). */
    ins(b, 0x0000, LD_SP_N);
    ins(b, 0x0003, 40);
    st(b, 0x000f, 0xfffa, 0x39, LD_NN_A);
    ins(b, 0x0013, 4);
    st(b, 0x0014, 0xfffb, 0x01, LD_NN_A);
    ins(b, 0x0018, 4);
    st(b, 0x0019, 0xfffc, 0x2e, LD_NN_A);
    ins(b, 0x001d, 4);
    st(b, 0x001e, 0xfffd, 0x00, LD_NN_A);
    ins(b, 0x0022, 8);
    st(b, 0x0023, 0xff42, 0x00, LDH_N_A);
    st(b, 0x0027, 0xff43, 0x00, LDH_N_A);
    ins(b, 0x0028, 108);
    st(b, 0x003e, 0xff26, 0x80, LDH_N_A);
    ins(b, 0x0042, 8);
    st(b, 0x0043, 0xff25, 0x00, LDH_N_A);
    ins(b, 0x0047, 8);
    st(b, 0x0048, 0xff24, 0x77, LDH_N_A);
    ins(b, 0x004c, 8);
    st(b, 0x004d, 0xff11, 0x80, LDH_N_A);
    ins(b, 0x0051, 8);
    st(b, 0x0052, 0xff12, 0x13, LDH_N_A);
    ins(b, 0x0056, 8);
    st(b, 0x0057, 0xff14, 0x80, LDH_N_A);
    ins(b, 0x005b, 124);
    st(b, 0x0073, 0xff40, 0x91, LDH_N_A);

    /* $0075: wait for line $90 of frame 0. */
    b->cyc = poll(b, 0x44, 0xff, 0x90, LDH_A_N + CP_N + JR_T, LDH_A_N - 4u, poll_pcs, LDH_A_N, CP_N);
    /* the winning iteration's ldh (its read is the one poll() just made), cp and jr */
    ins(b, 0x0075, LDH_A_N);
    ins(b, 0x0077, CP_N);
    ins(b, 0x0079, JR_NT);   /* the match falls through */
    ins(b, 0x007b, 8);

    /* The CGB flag of the cartridge ($0143, bit 7) picks the mode; $007D is
     * pushed around the branch. */
    push(b, 0x007d, 0x007d, PUSH);
    ins(b, 0x01ff, 8);
    {   uint8_t flag = cart(b, 0x0201, 0x0143, LD_A_RP);
        if (!(flag & 0x80u)) b->dmg = 1;
        if (flag & 0x80u) {
            /* CGB cartridge: KEY0 = the two top bits of $0143 ($C0 on
             * Crystal, $80 on a CGB-compatible cart whose bit 6 is 0). */
            ins(b, 0x0205, 40);
            st(b, 0x020e, 0xff4c, (uint8_t)(flag & 0xc0u), LDH_N_A);
        } else {
            /* DMG cartridge: the AGB's compatibility palettes, KEY0=$04. */
            ins(b, 0x0213, 36);
            agb_pal8(b, 0xff6a, 0xff6b, agb_dmg_obj_pal);
            ins(b, 0x025b, 192);
            agb_pal8(b, 0xff68, 0xff69, agb_dmg_bg_pal);
            ins(b, 0x0287, 8);
            st(b, 0x0283, 0xff4c, 0x04, LDH_N_A);
        }
    }
    ins(b, 0x0289, 4);
    pop(b, 0x0210);

    /* $007E: wait for the wrap into frame 1 (LY=0). */
    b->cyc = poll(b, 0x44, 0xff, 0x00, LDH_A_N + CP_N + JR_T, LDH_A_N - 4u, poll2_pcs, LDH_A_N, CP_N);
    ins(b, 0x007e, LDH_A_N);
    ins(b, 0x0080, CP_N);
    ins(b, 0x0082, JR_NT);

    /* The wrap wait leaves pending device events (the frame-1 flip among
     * them).  The real interpreter dispatches each at its own cycle — the
     * first instruction boundary two dots past the event — and these are
     * the boot's last full syncs; its later writes (the sound off, $FF70,
     * $FF50) bring no sync along.  Dispatch every event that falls before
     * the hand-off, then freeze the tail the same way. */
    for (;;) {
        uint32_t e = gbr.next_evt + 2u;
        if ((int32_t)(e - (b->cyc + 880u)) >= 0) break; /* past the hand-off */
        at(b, e);
    }
    b->frozen = 1;

    /* Then the sound is left off (NR25=$F3, NR12=$F3), WRAM bank 0 back
     * ($FF70=0) and the boot ROM leaves ($FF50=$11). */
    ins(b, 0x0085, 480);
    st(b, 0x00a3, 0xff25, 0xf3, LD_C_A);
    ins(b, 0x00a4, 12);
    st(b, 0x00a5, 0xff12, 0xf3, LD_C_A);
    ins(b, 0x00a6, 232);
    st(b, 0x00e3, 0xff70, 0x00, LDH_N_A);
    ins(b, 0x00e7, 104);
    st(b, 0x00ff, 0xff50, 0x11, LDH_N_A);
    gbr.a = 0x11; gbr.zr = 0; gbr.cf = gbr.hf = gbr.nf = 0;
    gbr.bc = 0x0100; gbr.de = 0x0008; gbr.hl = 0x007c; gbr.sp = 0xfffe; gbr.pc = 0x0100; gbr.ime = 0;
    gbr.cyc = b->cyc;
    GBL_BOOT_INSN_AT(gbr.cyc); /* the cartridge's first instruction */
    /* The boot's last full sync is the LY=144 flip of frame 0 (the first
     * poll's wait crossed it; the wrap poll and the tail advance nothing).
     * The boot turned the LCD on itself: the flip's housekeeping runs on the
     * enable cycle, two dots after the line_start (handoff_timer_view). */
    handoff_timer_view(2);
    if (out) { out->cycles = gbr.cyc; out->frames = gbl_frame; out->polls = b->polls; }
    return 0;
}

/* ---- DMG, BizHawk's no-animation image (256 bytes, one frame) ---------------
 * The same entry as the AGB boot (init, two device waits, the sound left off,
 * the boot ROM left) with the logo drawing, the scroll and the logo/checksum
 * verification taken out: the machine runs straight from LCDC=$91 to the
 * waits, and the hand-off registers are what the shortened program leaves
 * (A=1, ZHC set, BC=$0013, DE=$00D8, HL=$014D).  Measured on Super Mario
 * Land: waits at $0075 for line $98 of frame 0 (winner 69324), at $007B for
 * the wrap into frame 1 (winner 69800), then NR25/NR12=$F3 (accesses 70324,
 * 70344) and $FF50=$01 (access 70700); hand-off 70704. */
static int boot_dmg_noanim(Boot *b, const GblBootInput *in, GblBootInfo *out) {
    static const uint16_t poll_pcs[3] = {0x0075, 0x0077, 0x0079};
    static const uint16_t poll2_pcs[3] = {0x007b, 0x007d, 0x007f};
    (void)in;
    gbr.sp = 0xfffe;

    /* $0000-$0073: the four HRAM bytes ($FFFA-$FFFD = 39 01 2E 00), SCY=SCX=0,
     * the audio channels, LCDC=$91.  Same cycles as the AGB boot's entry. */
    ins(b, 0x0000, LD_SP_N);
    ins(b, 0x0003, 40);
    st(b, 0x000f, 0xfffa, 0x39, LD_NN_A);
    ins(b, 0x0013, 4);
    st(b, 0x0014, 0xfffb, 0x01, LD_NN_A);
    ins(b, 0x0018, 4);
    st(b, 0x0019, 0xfffc, 0x2e, LD_NN_A);
    ins(b, 0x001d, 4);
    st(b, 0x001e, 0xfffd, 0x00, LD_NN_A);
    ins(b, 0x0022, 8);
    st(b, 0x0023, 0xff42, 0x00, LDH_N_A);
    st(b, 0x0027, 0xff43, 0x00, LDH_N_A);
    ins(b, 0x0028, 108);
    st(b, 0x003e, 0xff26, 0x80, LDH_N_A);
    ins(b, 0x0042, 8);
    st(b, 0x0043, 0xff25, 0x00, LDH_N_A);
    ins(b, 0x0047, 8);
    st(b, 0x0048, 0xff24, 0x77, LDH_N_A);
    ins(b, 0x004c, 8);
    st(b, 0x004d, 0xff11, 0x80, LDH_N_A);
    ins(b, 0x0051, 8);
    st(b, 0x0052, 0xff12, 0x13, LDH_N_A);
    ins(b, 0x0056, 8);
    st(b, 0x0057, 0xff14, 0x80, LDH_N_A);
    ins(b, 0x005b, 124);
    st(b, 0x0073, 0xff40, 0x91, LDH_N_A);

    /* $0075: wait for line $98 of frame 0 (the animation would start there). */
    b->cyc = poll(b, 0x44, 0xff, 0x98, LDH_A_N + CP_N + JR_T, LDH_A_N - 4u, poll_pcs, LDH_A_N, CP_N);
    ins(b, 0x0075, LDH_A_N);
    ins(b, 0x0077, CP_N);
    ins(b, 0x0079, JR_NT);

    /* $007B: wait for the wrap into frame 1 (LY=0). */
    b->cyc = poll(b, 0x44, 0xff, 0x00, LDH_A_N + CP_N + JR_T, LDH_A_N - 4u, poll2_pcs, LDH_A_N, CP_N);
    ins(b, 0x007b, LDH_A_N);
    ins(b, 0x007d, CP_N);
    ins(b, 0x007f, JR_NT);

    /* The pending line events are dispatched at their own cycle (the real
     * interpreter dispatches with sub-instruction precision here), then the
     * tail writes bring no sync along. */
    for (;;) {
        uint32_t e = gbr.next_evt;
        if ((int32_t)(e - (b->cyc + 884u)) >= 0) break; /* past the hand-off */
        at(b, e);
    }
    b->frozen = 1;

    /* Then the sound is left off (NR25=$F3, NR12=$F3) and the boot ROM leaves
     * ($FF50=$01). */
    ins(b, 0x0085, 496);
    st(b, 0x00a3, 0xff25, 0xf3, LD_C_A);
    ins(b, 0x00a4, 8);
    st(b, 0x00a7, 0xff12, 0xf3, LD_C_A);
    ins(b, 0x00ab, 344);
    st(b, 0x00ff, 0xff50, 1, LDH_N_A);
    gbr.a = 1; gbr.zr = 0; gbr.nf = 0; gbr.hf = 1; gbr.cf = 1;
    gbr.bc = 0x0013; gbr.de = 0x00d8; gbr.hl = 0x014d; gbr.sp = 0xfffe; gbr.pc = 0x0100; gbr.ime = 0;
    gbr.cyc = b->cyc;
    GBL_BOOT_INSN_AT(gbr.cyc); /* the cartridge's first instruction */
    handoff_timer_view(0);
    if (out) { out->cycles = gbr.cyc; out->frames = gbl_frame; out->polls = b->polls; }
    return 0;
}

/* ---- CGB, BizHawk's no-animation image (2304 bytes, one frame) --------------
 * The same program as the AGB boot's CGB mode (same init, same cart-flag
 * branch, same tail) with the two device waits replaced by pure delay loops:
 * no bus access, so the waits collapse into single instructions spanning the
 * same windows.  Measured on Crystal: the cart flag is read at 66244 (the
 * same cycle as the AGB boot), KEY0 at 66296, the pop at 66316, then the
 * tail: NR25/NR12=$F3 (70804, 70824), $FF70=0 (71068), $FF50=$11 (71184);
 * hand-off 71188, A=$11, BC=$0000 (the AGB boot leaves $0100). */
static int boot_cgb_noanim(Boot *b, const GblBootInput *in, GblBootInfo *out) {
    (void)in;
    gbr.sp = 0xfffe;

    /* $0000-$0073: the same entry as the AGB boot, same cycles. */
    ins(b, 0x0000, LD_SP_N);
    ins(b, 0x0003, 40);
    st(b, 0x000f, 0xfffa, 0x39, LD_NN_A);
    ins(b, 0x0013, 4);
    st(b, 0x0014, 0xfffb, 0x01, LD_NN_A);
    ins(b, 0x0018, 4);
    st(b, 0x0019, 0xfffc, 0x2e, LD_NN_A);
    ins(b, 0x001d, 4);
    st(b, 0x001e, 0xfffd, 0x00, LD_NN_A);
    ins(b, 0x0022, 8);
    st(b, 0x0023, 0xff42, 0x00, LDH_N_A);
    st(b, 0x0027, 0xff43, 0x00, LDH_N_A);
    ins(b, 0x0028, 108);
    st(b, 0x003e, 0xff26, 0x80, LDH_N_A);
    ins(b, 0x0042, 8);
    st(b, 0x0043, 0xff25, 0x00, LDH_N_A);
    ins(b, 0x0047, 8);
    st(b, 0x0048, 0xff24, 0x77, LDH_N_A);
    ins(b, 0x004c, 8);
    st(b, 0x004d, 0xff11, 0x80, LDH_N_A);
    ins(b, 0x0051, 8);
    st(b, 0x0052, 0xff12, 0x13, LDH_N_A);
    ins(b, 0x0056, 8);
    st(b, 0x0057, 0xff14, 0x80, LDH_N_A);
    ins(b, 0x005b, 124);
    st(b, 0x0073, 0xff40, 0x91, LDH_N_A);

    /* The delay loop to the cart flag: no device access on the way; it ends
     * where the AGB boot's line-$90 wait ends (the push at 66216). */
    ins(b, 0x0075, 65700u);
    push(b, 0x007d, 0x007d, PUSH);
    ins(b, 0x01ff, 8);
    {   static const uint8_t attr[8] = {0xff, 0x7f, 0x1f, 0x42, 0xf2, 0x1c, 0x00, 0x00};
        static const uint8_t bgpal[8] = {0xff, 0x7f, 0xef, 0x1b, 0x80, 0x61, 0x00, 0x00};
        uint8_t flag = cart(b, 0x0201, 0x0143, LD_A_RP);
        /* the routine's own arithmetic ($0203-$020B): xor $3f, and $c4, then
         * `sub $04` on the CGB path — the branch is on that value's bit 7,
         * and the KEY0 latch is it minus four (a degenerate $FF header is
         * not `flag & $c0`). */
        flag = (uint8_t)((flag ^ 0x3fu) & 0xc4u);
        if (flag & 0x80u) {   /* $020B: CGB cart — the KEY0 latch */
            ins(b, 0x0205, 40);
            st(b, 0x020e, 0xff4c, (uint8_t)(flag - 4u), LDH_N_A);
            ins(b, 0x0289, 4);
            pop(b, 0x0210);
        } else {              /* $0210: DMG cart — palettes then the $04 latch */
            /* xor $3f ; and $c4 ; bit 7,a ; jr — the block measures 40
             * cycles from the flag read to the first `ld a,$80` (four past
             * the opcode table, measured on the oracle) — then $FF6A and
             * both attr banks ($FF6B, sixteen bytes, twenty cycles each). */
            ins(b, 0x0203, 40);
            ins(b, 0x0210, 8); /* ld a,$80 */
            st(b, 0x0213, 0xff6a, 0x80, 12);
            for (unsigned k = 0; k < 16u; k++) {
                ins(b, (uint16_t)(0x0214u + 4u * k), 8);
                st(b, (uint16_t)(0x0216u + 4u * k), 0xff6b, attr[k & 7u], 12);
            }
            ins(b, 0x0254, 40); /* the eight nops and `ld a,$80` */
            st(b, 0x025e, 0xff68, 0x80, 12);
            for (unsigned k = 0; k < 8u; k++) {   /* the bg palette ($FF69) */
                ins(b, (uint16_t)(0x0260u + 4u * k), 8);
                st(b, (uint16_t)(0x0262u + 4u * k), 0xff69, bgpal[k], 12);
            }
            ins(b, 0x0280, 8);  /* add a,$04 */
            st(b, 0x0283, 0xff4c, 0x04, LDH_N_A);
            pop(b, 0x0284);
        }
    }

    /* The wrap wait is a poll, not a delay: $007d reads LY ($FF44) every 32
     * cycles until it reads $00.  The winning read is a device access: it
     * brings the PPU to line 152's crossing at its own cycle, where the
     * LY=153 stamp (q153) is taken — a plain delay left it at the next
     * dispatched event, 444 cycles late. */
    {   static const uint16_t pcs[3] = { 0x007d, 0x007f, 0x0081 };
        b->cyc = poll(b, 0x44, 0xff, 0x00, LDH_A_N + CP_N + JR_T, LDH_A_N - 4u, pcs, LDH_A_N, CP_N);
        /* the winning poll's tail and the $0083 loop (a counts $00 up to
         * $10: sixteen turns, no access) */
        gbr.a = 0x00; flags_sub(0x00, 0x00); ins(b, 0x007d, LDH_A_N);
        ins(b, 0x007f, CP_N); ins(b, 0x0081, JR_NT);
        for (uint8_t n = 0x10; n > (uint8_t)(gbr.a + 1u); n--) ins(b, 0x0083, INC_R + CP_N + JR_T);
        ins(b, 0x0083, INC_R + CP_N + JR_NT);
        ins(b, 0x0088, 104); /* the 26 nops up to the `ld a,$f3` at $00A2 */
    }

    /* The pending line events past the poll are dispatched at their own
     * cycle, then the tail writes bring no sync along. */
    for (;;) {
        uint32_t e = gbr.next_evt + 2u;
        if ((int32_t)(e - (b->cyc + 388u)) >= 0) break; /* past the hand-off */
        at(b, e);
    }
    b->frozen = 1;

    st(b, 0x00a3, 0xff25, 0xf3, LD_C_A);
    ins(b, 0x00a4, 8);
    st(b, 0x00a7, 0xff12, 0xf3, LD_C_A);
    ins(b, 0x00ab, 232);
    st(b, 0x00e3, 0xff70, 0x00, LDH_N_A);
    ins(b, 0x00e7, 104);
    st(b, 0x00ff, 0xff50, 0x11, LDH_N_A);
    gbr.a = 0x11; gbr.zr = 0; gbr.cf = gbr.hf = gbr.nf = 0;
    gbr.bc = 0x0000; gbr.de = 0x0008; gbr.hl = 0x007c; gbr.sp = 0xfffe; gbr.pc = 0x0100; gbr.ime = 0;
    gbr.cyc = b->cyc;
    GBL_BOOT_INSN_AT(gbr.cyc); /* the cartridge's first instruction */
    handoff_timer_view(2);
    if (out) { out->cycles = gbr.cyc; out->frames = gbl_frame; out->polls = b->polls; }
    return 0;
}

/* ---- CGB Rev 1 (2304 bytes), with its animation ------------------------------
 *
 * The program is the console's, instruction by instruction, with the CPU
 * registers in gbr, on the clock and the bus exactly as the interpreter runs
 * an instruction: devices are brought up to date at an instruction boundary
 * once an event is due, an instruction with one data access makes it in its
 * last M-cycle (gbl_acc_last), the others after their whole cost, and a VRAM
 * DMA adds its own stall in gbl_wr.  No sync is forced: the hand-off state
 * follows from the machine, not from hand-placed stamps.
 *
 * Its data: the logo and the header from the cartridge, the colour tables of
 * gbl_cgb_boot_data.h, the eight bytes of the (R) tile.  The boot ROM's own
 * "GAME BOY" drawing is not part of the repository: its VRAM bytes are written
 * as zeros.  They are erased by the program before the hand-off, so only the
 * (unrendered) animation would show them. */
#if GBL_CGB
#include "gbl_cgb_boot_data.h"

extern const uint8_t gbl_acc_last[256]; /* gbl_cycles.h, defined by gbl_cpu.c */

/* what the boot ROM reads of itself ($0000-$00FF and $0200-$08FF) */
static uint8_t cgb_rom(uint16_t a) {
    static const uint8_t hdma[10] = {0xd3, 0x00, 0x98, 0xa0, 0x12, 0xd3, 0x00, 0x80, 0x00, 0x40};
    static const uint8_t special[2] = {0x58, 0x43}; /* $007A: two title checksums */
    if (a >= 0x06c7u && a < 0x06c7u + sizeof cgb_tables) return cgb_tables[a - 0x06c7u];
    if (a >= 0x0012u && a < 0x0012u + sizeof cgb_key_colors) return cgb_key_colors[a - 0x0012u];
    if (a >= 0x0042u && a < 0x0072u) return logo_bytes[a - 0x0042u];
    if (a >= 0x0072u && a < 0x007au) return mark[a - 0x0072u];
    if (a >= 0x007au && a < 0x007cu) return special[a - 0x007au];
    if (a >= 0x0008u && a < 0x0012u) return hdma[a - 0x0008u];
    return 0;
}
static uint8_t m_rd(uint16_t a) {
    return a < 0x100u || (a >= 0x200u && a < 0x900u) ? cgb_rom(a) : gbl_rd(a);
}

/* an instruction boundary: the due events, then the trace */
static void begin(Boot *b, uint16_t pc) {
    if ((int32_t)(gbr.cyc - gbr.next_evt) >= 0) gbl_sync();
    gbr.pc = pc;
    GBL_BOOT_INSN_AT(gbr.cyc);
#if GBL_BOOT_HLE_TRACE_HOST || GBL_HOST_REF
    if (b->trace && pc != 0x0100) /* the cartridge's first instruction is not the boot's */
        fprintf(b->trace, "%" PRIu32 " %04x %02x %02x %04x %04x %04x %04x\n", gbr.cyc, pc, gbr.a,
                gbl_getf(), gbr.bc, gbr.de, gbr.hl, gbr.sp);
#else
    (void)b;
#endif
}
/* The instruction of opcode `op` at `pc` doing `stmt`: one data access falls in
 * its last M-cycle, anything else after its cost. */
#define I(pc, op, ...) do { begin(b, pc); gbr.cyc += gbl_cyc_main[op] - 4u * gbl_acc_last[op]; \
        __VA_ARGS__; gbr.cyc += 4u * gbl_acc_last[op]; } while (0)
/* a conditional jr / jp: `taken` cycles more */
#define BR(pc, op, taken) do { begin(b, pc); gbr.cyc += gbl_cyc_main[op] + ((taken) ? 4u : 0u); } while (0)
/* the CB prefix: register operand, and the (hl) operand's read and write */
#define CBR(pc, ...) do { begin(b, pc); gbr.cyc += 8u; __VA_ARGS__; } while (0)

static void push16(uint16_t v) {
    gbl_wr(--gbr.sp, (uint8_t)(v >> 8));
    gbl_wr(--gbr.sp, (uint8_t)v);
}
static uint16_t pop16(void) {
    uint16_t v = (uint16_t)(gbl_rd(gbr.sp) | (uint16_t)(gbl_rd((uint16_t)(gbr.sp + 1u)) << 8));
    gbr.sp = (uint16_t)(gbr.sp + 2u);
    return v;
}
#define CALL_(pc) I(pc, 0xcd, push16((uint16_t)((pc) + 3u)))
#define RET_(pc) I(pc, 0xc9, (void)pop16())
#define PUSH_(pc, v) I(pc, 0xc5, push16(v))
#define POP_(pc, r) I(pc, 0xc1, r = pop16())

static void logic(uint8_t r, uint8_t h) { gbr.zr = r; gbr.nf = 0; gbr.hf = h; gbr.cf = 0; }
#define AND_(v) do { gbr.a &= (v); logic(gbr.a, 1); } while (0)
#define OR_(v) do { gbr.a |= (v); logic(gbr.a, 0); } while (0)
#define XOR_(v) do { gbr.a ^= (v); logic(gbr.a, 0); } while (0)
static uint8_t rot_a(uint8_t op) { /* rlca 07, rrca 0f, rla 17, rra 1f: Z cleared */
    gbr.a = gbl_cbop(op, gbr.a);
    gbr.zr = 1;
    return gbr.a;
}
static void bit_(unsigned n, uint8_t v) { gbr.zr = (uint8_t)(v & (1u << n)); gbr.nf = 0; gbr.hf = 1; }
static void cpl_(void) { gbr.a = (uint8_t)~gbr.a; gbr.nf = 1; gbr.hf = 1; }

/* $0200 (from $8000) and $0203 (from hl): zeroes until bit 5 of H is set */
static void c_clear(Boot *b, uint16_t from) {
    if (from == 0x200u) I(0x0200, 0x21, gbr.hl = 0x8000);
    I(0x0203, 0xaf, XOR_(gbr.a));
    for (;;) {
        I(0x0204, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
        CBR(0x0205, bit_(5, gbr.h));
        BR(0x0207, 0x28, !gbr.zr);
        if (gbr.zr) break;
    }
    RET_(0x0209);
}
/* $020A: C bytes from (HL) to (DE) */
static void c_copy(Boot *b) {
    for (;;) {
        I(0x020a, 0x2a, gbr.a = m_rd(gbr.hl); gbr.hl++);
        I(0x020b, 0x12, gbl_wr(gbr.de, gbr.a));
        I(0x020c, 0x13, gbr.de++);
        I(0x020d, 0x0d, gbr.c = gbl_dec(gbr.c));
        BR(0x020e, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    RET_(0x0210);
}
/* $0211: wait for the next vertical blank (IF bit 0 by hand) */
static void c_vblank(Boot *b) {
    PUSH_(0x0211, gbr.hl);
    I(0x0212, 0x21, gbr.hl = 0xff0f);
    /* res 0,(hl): the read in the third M-cycle, the write in the fourth */
    begin(b, 0x0215);
    gbr.cyc += 8u;
    uint8_t v = gbl_rd(gbr.hl);
    gbr.cyc += 4u;
    gbl_wr(gbr.hl, (uint8_t)(v & ~1u));
    gbr.cyc += 4u;
    for (;;) {
        begin(b, 0x0217); /* bit 0,(hl) */
        gbr.cyc += 8u;
        v = gbl_rd(gbr.hl);
        gbr.cyc += 4u;
        bit_(0, v);
        BR(0x0219, 0x28, !gbr.zr);
        if (gbr.zr) break;
        b->polls++;
    }
    POP_(0x021b, gbr.hl);
    RET_(0x021c);
}
/* $021D: the keys, newly pressed ones kept in $D003/$D004 */
static void c_keys(Boot *b) {
    I(0x021d, 0x11, gbr.de = 0xff00);
    I(0x0220, 0x21, gbr.hl = 0xd003);
    I(0x0223, 0x0e, gbr.c = 0x0f);
    I(0x0225, 0x3e, gbr.a = 0x30);
    I(0x0227, 0x12, gbl_wr(gbr.de, gbr.a));
    I(0x0228, 0x3e, gbr.a = 0x20);
    I(0x022a, 0x12, gbl_wr(gbr.de, gbr.a));
    I(0x022b, 0x1a, gbr.a = gbl_rd(gbr.de));
    I(0x022c, 0x2f, cpl_());
    I(0x022d, 0xa1, AND_(gbr.c));
    CBR(0x022e, gbr.a = gbl_cbop(0x37, gbr.a));
    I(0x0230, 0x47, gbr.b = gbr.a);
    I(0x0231, 0x3e, gbr.a = 0x10);
    I(0x0233, 0x12, gbl_wr(gbr.de, gbr.a));
    I(0x0234, 0x1a, gbr.a = gbl_rd(gbr.de));
    I(0x0235, 0x2f, cpl_());
    I(0x0236, 0xa1, AND_(gbr.c));
    I(0x0237, 0xb0, OR_(gbr.b));
    I(0x0238, 0x4f, gbr.c = gbr.a);
    I(0x0239, 0x7e, gbr.a = gbl_rd(gbr.hl));
    I(0x023a, 0xa9, XOR_(gbr.c));
    I(0x023b, 0xe6, AND_(0xf0));
    I(0x023d, 0x47, gbr.b = gbr.a);
    I(0x023e, 0x2a, gbr.a = gbl_rd(gbr.hl); gbr.hl++);
    I(0x023f, 0xa9, XOR_(gbr.c));
    I(0x0240, 0xa1, AND_(gbr.c));
    I(0x0241, 0xb0, OR_(gbr.b));
    I(0x0242, 0x32, gbl_wr(gbr.hl, gbr.a); gbr.hl--);
    I(0x0243, 0x47, gbr.b = gbr.a);
    I(0x0244, 0x79, gbr.a = gbr.c);
    I(0x0245, 0x77, gbl_wr(gbr.hl, gbr.a));
    I(0x0246, 0x3e, gbr.a = 0x30);
    I(0x0248, 0x12, gbl_wr(gbr.de, gbr.a));
    RET_(0x0249);
}
/* $024A: B bytes of background palettes then E of object ones, from HL (D bytes
 * further) */
static void c_palettes(Boot *b) {
    I(0x024a, 0x3e, gbr.a = 0x80);
    I(0x024c, 0xe0, gbl_wr(0xff68, gbr.a));
    I(0x024e, 0xe0, gbl_wr(0xff6a, gbr.a));
    I(0x0250, 0x0e, gbr.c = 0x6b);
    for (;;) {
        I(0x0252, 0x2a, gbr.a = m_rd(gbr.hl); gbr.hl++);
        I(0x0253, 0xe2, gbl_wr((uint16_t)(0xff00u | gbr.c), gbr.a));
        I(0x0254, 0x05, gbr.b = gbl_dec(gbr.b));
        BR(0x0255, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    I(0x0257, 0x4a, gbr.c = gbr.d);
    I(0x0258, 0x09, gbl_addhl(gbr.bc));
    I(0x0259, 0x43, gbr.b = gbr.e);
    I(0x025a, 0x0e, gbr.c = 0x69);
    for (;;) {
        I(0x025c, 0x2a, gbr.a = m_rd(gbr.hl); gbr.hl++);
        I(0x025d, 0xe2, gbl_wr((uint16_t)(0xff00u | gbr.c), gbr.a));
        I(0x025e, 0x05, gbr.b = gbl_dec(gbr.b));
        BR(0x025f, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    RET_(0x0261);
}
/* $0262: the working palettes of $D800 to the palette registers */
static void c_show(Boot *b) {
    PUSH_(0x0262, gbr.bc);
    PUSH_(0x0263, gbr.de);
    PUSH_(0x0264, gbr.hl);
    I(0x0265, 0x21, gbr.hl = 0xd800);
    I(0x0268, 0x06, gbr.b = 1);
    I(0x026a, 0x16, gbr.d = 0x3f);
    I(0x026c, 0x1e, gbr.e = 0x40);
    CALL_(0x026e);
    c_palettes(b);
    POP_(0x0271, gbr.hl);
    POP_(0x0272, gbr.de);
    POP_(0x0273, gbr.bc);
    RET_(0x0274);
}
/* $0275: the sound registers and the wave RAM */
static void c_sound(Boot *b) {
    I(0x0275, 0x3e, gbr.a = 0x80);
    I(0x0277, 0xe0, gbl_wr(0xff26, gbr.a));
    I(0x0279, 0xe0, gbl_wr(0xff11, gbr.a));
    I(0x027b, 0x3e, gbr.a = 0xf3);
    I(0x027d, 0xe0, gbl_wr(0xff12, gbr.a));
    I(0x027f, 0xe0, gbl_wr(0xff25, gbr.a));
    I(0x0281, 0x3e, gbr.a = 0x77);
    I(0x0283, 0xe0, gbl_wr(0xff24, gbr.a));
    I(0x0285, 0x21, gbr.hl = 0xff30);
    I(0x0288, 0xaf, XOR_(gbr.a));
    I(0x0289, 0x0e, gbr.c = 0x10);
    for (;;) {
        I(0x028b, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
        I(0x028c, 0x2f, cpl_());
        I(0x028d, 0x0d, gbr.c = gbl_dec(gbr.c));
        BR(0x028e, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    RET_(0x0290);
}
/* $03C6/$03C7: two tile rows of the doubled bits of B */
static void c_logo_rows(Boot *b, uint16_t entry) {
    if (entry == 0x3c6u) I(0x03c6, 0x47, gbr.b = gbr.a);
    PUSH_(0x03c7, gbr.de);
    I(0x03c8, 0x16, gbr.d = 4);
    for (;;) {
        I(0x03ca, 0x58, gbr.e = gbr.b);
        CBR(0x03cb, gbr.b = gbl_cbop(0x10, gbr.b));
        I(0x03cd, 0x17, rot_a(0x17));
        CBR(0x03ce, gbr.e = gbl_cbop(0x13, gbr.e));
        I(0x03d0, 0x17, rot_a(0x17));
        I(0x03d1, 0x15, gbr.d = gbl_dec(gbr.d));
        BR(0x03d2, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    POP_(0x03d4, gbr.de);
    I(0x03d5, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
    I(0x03d6, 0x23, gbr.hl++);
    I(0x03d7, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
    I(0x03d8, 0x23, gbr.hl++);
    RET_(0x03d9);
}
/* $038F: the cartridge's logo, doubled, ORed into the tiles of bank 1 */
static void c_logo_big(Boot *b) {
    I(0x038f, 0x0e, gbr.c = 0);
    for (;;) {
        for (unsigned half = 0; half < 2; half++) {
            const uint16_t p = half ? 0x039fu : 0x0391u;
            I(p, 0x1a, gbr.a = m_rd(gbr.de));
            if (!half) {
                I(0x0392, 0xe6, AND_(0xf0));
                CBR(0x0394, bit_(1, gbr.c));
                BR(0x0396, 0x28, !gbr.zr);
                if (!gbr.zr) goto merge;
                CBR(0x0398, gbr.a = gbl_cbop(0x37, gbr.a));
            } else {
                I(0x03a0, 0xe6, AND_(0x0f));
                CBR(0x03a2, bit_(1, gbr.c));
                BR(0x03a4, 0x20, gbr.zr);
                if (gbr.zr) goto merge;
                CBR(0x03a6, gbr.a = gbl_cbop(0x37, gbr.a));
            }
        merge:
            I((uint16_t)(half ? 0x03a8 : 0x039a), 0x47, gbr.b = gbr.a);
            I((uint16_t)(half ? 0x03a9 : 0x039b), 0x23, gbr.hl++);
            I((uint16_t)(half ? 0x03aa : 0x039c), 0x7e, gbr.a = gbl_rd(gbr.hl));
            I((uint16_t)(half ? 0x03ab : 0x039d), 0xb0, OR_(gbr.b));
            I((uint16_t)(half ? 0x03ac : 0x039e), 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
        }
        I(0x03ad, 0x13, gbr.de++);
        CBR(0x03ae, bit_(0, gbr.c));
        BR(0x03b0, 0x28, !gbr.zr);
        if (gbr.zr) {
            PUSH_(0x03b2, gbr.de);
            I(0x03b3, 0x11, gbr.de = 0xfff8);
            CBR(0x03b6, bit_(1, gbr.c));
            BR(0x03b8, 0x28, !gbr.zr);
            if (gbr.zr) I(0x03ba, 0x11, gbr.de = 0x0008);
            I(0x03bd, 0x19, gbl_addhl(gbr.de));
            POP_(0x03be, gbr.de);
        }
        I(0x03bf, 0x0c, gbr.c = gbl_inc(gbr.c));
        I(0x03c0, 0x79, gbr.a = gbr.c);
        I(0x03c1, 0xfe, gbl_cp(0x18));
        BR(0x03c3, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    RET_(0x03c5);
}
static void c_title(Boot *b);

/* $03F0: the animation's tiles, maps and colours, then on into $0475 */
static void c_screen(Boot *b) {
    I(0x03f0, 0x3e, gbr.a = 1);
    I(0x03f2, 0xe0, gbl_wr(0xff4f, gbr.a));
    CALL_(0x03f4);
    c_clear(b, 0x200);
    I(0x03f7, 0x11, gbr.de = 0x0607);
    I(0x03fa, 0x21, gbr.hl = 0x8080);
    I(0x03fd, 0x0e, gbr.c = 0xc0);
    for (;;) { /* the "GAME BOY" drawing: zeros here */
        I(0x03ff, 0x1a, gbr.a = m_rd(gbr.de));
        I(0x0400, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
        I(0x0401, 0x23, gbr.hl++);
        I(0x0402, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
        I(0x0403, 0x23, gbr.hl++);
        I(0x0404, 0x13, gbr.de++);
        I(0x0405, 0x0d, gbr.c = gbl_dec(gbr.c));
        BR(0x0406, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    I(0x0408, 0x11, gbr.de = 0x0104);
    CALL_(0x040b);
    c_logo_big(b);
    I(0x040e, 0x01, gbr.bc = 0xffa8);
    I(0x0411, 0x09, gbl_addhl(gbr.bc));
    CALL_(0x0412);
    c_logo_big(b);
    I(0x0415, 0x01, gbr.bc = 0xfff8);
    I(0x0418, 0x09, gbl_addhl(gbr.bc));
    I(0x0419, 0x11, gbr.de = 0x0072);
    I(0x041c, 0x0e, gbr.c = 8);
    for (;;) {
        I(0x041e, 0x23, gbr.hl++);
        I(0x041f, 0x1a, gbr.a = m_rd(gbr.de));
        I(0x0420, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
        I(0x0421, 0x13, gbr.de++);
        I(0x0422, 0x0d, gbr.c = gbl_dec(gbr.c));
        BR(0x0423, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    I(0x0425, 0x21, gbr.hl = 0x98c2);
    I(0x0428, 0x06, gbr.b = 8);
    I(0x042a, 0x3e, gbr.a = 8);
    for (;;) {
        I(0x042c, 0x0e, gbr.c = 0x10);
        for (;;) {
            I(0x042e, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
            I(0x042f, 0x0d, gbr.c = gbl_dec(gbr.c));
            BR(0x0430, 0x20, gbr.zr);
            if (!gbr.zr) break;
        }
        I(0x0432, 0x11, gbr.de = 0x0010);
        I(0x0435, 0x19, gbl_addhl(gbr.de));
        I(0x0436, 0x05, gbr.b = gbl_dec(gbr.b));
        BR(0x0437, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    I(0x0439, 0xaf, XOR_(gbr.a));
    I(0x043a, 0xe0, gbl_wr(0xff4f, gbr.a));
    I(0x043c, 0x21, gbr.hl = 0x98c2);
    I(0x043f, 0x3e, gbr.a = 8);
    for (;;) {
        I(0x0441, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
        I(0x0442, 0x3c, gbr.a = gbl_inc(gbr.a));
        I(0x0443, 0xfe, gbl_cp(0x18));
        BR(0x0445, 0x20, gbr.zr);
        if (!gbr.zr) I(0x0447, 0x2e, gbr.l = 0xe2);
        I(0x0449, 0xfe, gbl_cp(0x28));
        BR(0x044b, 0x20, gbr.zr);
        if (!gbr.zr) I(0x044d, 0x21, gbr.hl = 0x9902);
        I(0x0450, 0xfe, gbl_cp(0x38));
        BR(0x0452, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    I(0x0454, 0x21, gbr.hl = 0x08d8);
    I(0x0457, 0x11, gbr.de = 0xd840);
    I(0x045a, 0x06, gbr.b = 8);
    for (;;) {
        I(0x045c, 0x3e, gbr.a = 0xff);
        I(0x045e, 0x12, gbl_wr(gbr.de, gbr.a));
        I(0x045f, 0x13, gbr.de++);
        I(0x0460, 0x12, gbl_wr(gbr.de, gbr.a));
        I(0x0461, 0x13, gbr.de++);
        I(0x0462, 0x0e, gbr.c = 2);
        CALL_(0x0464);
        c_copy(b);
        I(0x0467, 0x3e, gbr.a = 0);
        I(0x0469, 0x12, gbl_wr(gbr.de, gbr.a));
        I(0x046a, 0x13, gbr.de++);
        I(0x046b, 0x12, gbl_wr(gbr.de, gbr.a));
        I(0x046c, 0x13, gbr.de++);
        I(0x046d, 0x13, gbr.de++);
        I(0x046e, 0x13, gbr.de++);
        I(0x046f, 0x05, gbr.b = gbl_dec(gbr.b));
        BR(0x0470, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    CALL_(0x0472);
    c_show(b);
    c_title(b); /* $0475: no call, its ret ends $03F0 */
}
/* $0564: the 96 palettes of the sets of $D900, expanded to (DE) */
static void c_expand(Boot *b) {
    I(0x0564, 0x0e, gbr.c = 0x60);
    for (;;) {
        I(0x0566, 0x2a, gbr.a = m_rd(gbr.hl); gbr.hl++);
        PUSH_(0x0567, gbr.hl);
        PUSH_(0x0568, gbr.bc);
        I(0x0569, 0x21, gbr.hl = 0x07e8);
        I(0x056c, 0x06, gbr.b = 0);
        I(0x056e, 0x4f, gbr.c = gbr.a);
        I(0x056f, 0x09, gbl_addhl(gbr.bc));
        I(0x0570, 0x0e, gbr.c = 8);
        CALL_(0x0572);
        c_copy(b);
        POP_(0x0575, gbr.bc);
        POP_(0x0576, gbr.hl);
        I(0x0577, 0x0d, gbr.c = gbl_dec(gbr.c));
        BR(0x0578, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    RET_(0x057a);
}
/* $04E9: the thirty palette sets, shuffled by the three bits of $D00B */
static void c_sets(Boot *b) {
    I(0x04e9, 0x11, gbr.de = 0x0791);
    I(0x04ec, 0x21, gbr.hl = 0xd900);
    I(0x04ef, 0xfa, gbr.a = gbl_rd(0xd00b));
    I(0x04f2, 0x47, gbr.b = gbr.a);
    I(0x04f3, 0x0e, gbr.c = 0x1e);
    for (;;) {
        CBR(0x04f5, bit_(0, gbr.b));
        BR(0x04f7, 0x20, gbr.zr);
        if (!gbr.zr) { I(0x04f9, 0x13, gbr.de++); I(0x04fa, 0x13, gbr.de++); }
        I(0x04fb, 0x1a, gbr.a = m_rd(gbr.de));
        I(0x04fc, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
        BR(0x04fd, 0x20, gbr.zr);
        if (!gbr.zr) { I(0x04ff, 0x1b, gbr.de--); I(0x0500, 0x1b, gbr.de--); }
        CBR(0x0501, bit_(1, gbr.b));
        BR(0x0503, 0x20, gbr.zr);
        if (!gbr.zr) { I(0x0505, 0x13, gbr.de++); I(0x0506, 0x13, gbr.de++); }
        I(0x0507, 0x1a, gbr.a = m_rd(gbr.de));
        I(0x0508, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
        I(0x0509, 0x13, gbr.de++);
        I(0x050a, 0x13, gbr.de++);
        BR(0x050b, 0x20, gbr.zr);
        if (!gbr.zr) { I(0x050d, 0x1b, gbr.de--); I(0x050e, 0x1b, gbr.de--); }
        CBR(0x050f, bit_(2, gbr.b));
        BR(0x0511, 0x28, !gbr.zr);
        if (gbr.zr) {
            I(0x0513, 0x1b, gbr.de--);
            I(0x0514, 0x2b, gbr.hl--);
            I(0x0515, 0x1a, gbr.a = m_rd(gbr.de));
            I(0x0516, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
            I(0x0517, 0x13, gbr.de++);
        }
        I(0x0518, 0x1a, gbr.a = m_rd(gbr.de));
        I(0x0519, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
        I(0x051a, 0x13, gbr.de++);
        I(0x051b, 0x0d, gbr.c = gbl_dec(gbr.c));
        BR(0x051c, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    I(0x051e, 0x21, gbr.hl = 0xd900);
    I(0x0521, 0x11, gbr.de = 0xda00);
    CALL_(0x0524);
    c_expand(b);
    RET_(0x0527);
}
/* $0475: the palettes of a title, by its checksum and, for some, its fourth
 * letter (a cartridge without a Nintendo licensee code gets the default) */
static void c_title(Boot *b) {
    I(0x0475, 0x21, gbr.hl = 0x014b);
    I(0x0478, 0x7e, gbr.a = gbl_rd(gbr.hl));
    I(0x0479, 0xfe, gbl_cp(0x33));
    BR(0x047b, 0x20, gbr.zr);
    if (!gbr.zr) {
        I(0x047d, 0x2e, gbr.l = 0x44);
        I(0x047f, 0x1e, gbr.e = 0x30);
        I(0x0481, 0x2a, gbr.a = gbl_rd(gbr.hl); gbr.hl++);
        I(0x0482, 0xbb, gbl_cp(gbr.e));
        BR(0x0483, 0x20, gbr.zr);
        if (gbr.zr) goto none;
        I(0x0485, 0x1c, gbr.e = gbl_inc(gbr.e));
        BR(0x0486, 0x18, 0);
    } else {
        I(0x0488, 0x2e, gbr.l = 0x4b);
        I(0x048a, 0x1e, gbr.e = 0x01);
    }
    I(0x048c, 0x2a, gbr.a = gbl_rd(gbr.hl); gbr.hl++);
    I(0x048d, 0xbb, gbl_cp(gbr.e));
    BR(0x048e, 0x20, gbr.zr);
    if (gbr.zr) goto none;
    I(0x0490, 0x2e, gbr.l = 0x34);
    I(0x0492, 0x01, gbr.bc = 0x0010);
    for (;;) {
        I(0x0495, 0x2a, gbr.a = gbl_rd(gbr.hl); gbr.hl++);
        I(0x0496, 0x80, gbl_add(gbr.b));
        I(0x0497, 0x47, gbr.b = gbr.a);
        I(0x0498, 0x0d, gbr.c = gbl_dec(gbr.c));
        BR(0x0499, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    I(0x049b, 0xea, gbl_wr(0xd000, gbr.a));
    I(0x049e, 0x21, gbr.hl = 0x06c7);
    I(0x04a1, 0x0e, gbr.c = 0);
    for (;;) {
        I(0x04a3, 0x2a, gbr.a = m_rd(gbr.hl); gbr.hl++);
        I(0x04a4, 0xb8, gbl_cp(gbr.b));
        BR(0x04a5, 0x28, !gbr.zr);
        if (!gbr.zr) break;
        I(0x04a7, 0x0c, gbr.c = gbl_inc(gbr.c));
        I(0x04a8, 0x79, gbr.a = gbr.c);
        I(0x04a9, 0xfe, gbl_cp(0x4f));
        BR(0x04ab, 0x20, gbr.zr);
        if (!gbr.zr) { BR(0x04ad, 0x18, 0); goto none; }
    }
    I(0x04af, 0x79, gbr.a = gbr.c);
    I(0x04b0, 0xd6, gbl_sub(0x41));
    BR(0x04b2, 0x38, gbr.cf);
    if (gbr.cf) goto found;
    I(0x04b4, 0x21, gbr.hl = 0x0716);
    I(0x04b7, 0x16, gbr.d = 0);
    I(0x04b9, 0x5f, gbr.e = gbr.a);
    I(0x04ba, 0x19, gbl_addhl(gbr.de));
    for (;;) {
        I(0x04bb, 0xfa, gbr.a = gbl_rd(0x0137));
        I(0x04be, 0x57, gbr.d = gbr.a);
        I(0x04bf, 0x7e, gbr.a = m_rd(gbr.hl));
        I(0x04c0, 0xba, gbl_cp(gbr.d));
        BR(0x04c1, 0x28, !gbr.zr);
        if (!gbr.zr) goto found;
        I(0x04c3, 0x11, gbr.de = 0x000e);
        I(0x04c6, 0x19, gbl_addhl(gbr.de));
        I(0x04c7, 0x79, gbr.a = gbr.c);
        I(0x04c8, 0x83, gbl_add(gbr.e));
        I(0x04c9, 0x4f, gbr.c = gbr.a);
        I(0x04ca, 0xd6, gbl_sub(0x5e));
        BR(0x04cc, 0x38, gbr.cf);
        if (!gbr.cf) break;
    }
none:
    I(0x04ce, 0x0e, gbr.c = 0);
found:
    I(0x04d0, 0x21, gbr.hl = 0x0733);
    I(0x04d3, 0x06, gbr.b = 0);
    I(0x04d5, 0x09, gbl_addhl(gbr.bc));
    I(0x04d6, 0x7e, gbr.a = m_rd(gbr.hl));
    I(0x04d7, 0xe6, AND_(0x1f));
    I(0x04d9, 0xea, gbl_wr(0xd008, gbr.a));
    I(0x04dc, 0x7e, gbr.a = m_rd(gbr.hl));
    I(0x04dd, 0xe6, AND_(0xe0));
    I(0x04df, 0x07, rot_a(0x07));
    I(0x04e0, 0x07, rot_a(0x07));
    I(0x04e1, 0x07, rot_a(0x07));
    I(0x04e2, 0xea, gbl_wr(0xd00b, gbr.a));
    CALL_(0x04e5);
    c_sets(b);
    RET_(0x04e8);
}
/* $0528: the logo's colours of a button combination */
static void c_key_colors(Boot *b) {
    I(0x0528, 0x21, gbr.hl = 0x0012);
    I(0x052b, 0xfa, gbr.a = gbl_rd(0xd005));
    I(0x052e, 0x07, rot_a(0x07));
    I(0x052f, 0x07, rot_a(0x07));
    I(0x0530, 0x06, gbr.b = 0);
    I(0x0532, 0x4f, gbr.c = gbr.a);
    I(0x0533, 0x09, gbl_addhl(gbr.bc));
    I(0x0534, 0x11, gbr.de = 0xd840);
    I(0x0537, 0x06, gbr.b = 8);
    for (;;) {
        PUSH_(0x0539, gbr.hl);
        I(0x053a, 0x0e, gbr.c = 2);
        CALL_(0x053c);
        c_copy(b);
        for (uint16_t p = 0x053f; p <= 0x0544; p++) I(p, 0x13, gbr.de++);
        POP_(0x0545, gbr.hl);
        I(0x0546, 0x05, gbr.b = gbl_dec(gbr.b));
        BR(0x0547, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    I(0x0549, 0x11, gbr.de = 0xd842);
    I(0x054c, 0x0e, gbr.c = 2);
    CALL_(0x054e);
    c_copy(b);
    I(0x0551, 0x11, gbr.de = 0xd84a);
    I(0x0554, 0x0e, gbr.c = 2);
    CALL_(0x0556);
    c_copy(b);
    I(0x0559, 0x2b, gbr.hl--);
    I(0x055a, 0x2b, gbr.hl--);
    I(0x055b, 0x11, gbr.de = 0xd844);
    I(0x055e, 0x0e, gbr.c = 2);
    CALL_(0x0560);
    c_copy(b);
    RET_(0x0563);
}
/* $0589 (DMG cartridges, at one frame of the animation): the buttons held
 * choose the palettes */
static void c_choose(Boot *b) {
    CALL_(0x0589);
    c_keys(b);
    I(0x058c, 0x78, gbr.a = gbr.b);
    I(0x058d, 0xe6, AND_(0xff));
    BR(0x058f, 0x28, !gbr.zr);
    if (!gbr.zr) goto out;
    I(0x0591, 0x21, gbr.hl = 0x08e4);
    I(0x0594, 0x06, gbr.b = 0);
    for (;;) {
        I(0x0596, 0x2a, gbr.a = m_rd(gbr.hl); gbr.hl++);
        I(0x0597, 0xb9, gbl_cp(gbr.c));
        BR(0x0598, 0x28, !gbr.zr);
        if (!gbr.zr) break;
        I(0x059a, 0x04, gbr.b = gbl_inc(gbr.b));
        I(0x059b, 0x78, gbr.a = gbr.b);
        I(0x059c, 0xfe, gbl_cp(0x0c));
        BR(0x059e, 0x20, gbr.zr);
        if (!gbr.zr) goto out;
    }
    I(0x05a2, 0x78, gbr.a = gbr.b);
    I(0x05a3, 0xea, gbl_wr(0xd005, gbr.a));
    I(0x05a6, 0x3e, gbr.a = 0x1e);
    I(0x05a8, 0xea, gbl_wr(0xd002, gbr.a));
    I(0x05ab, 0x11, gbr.de = 0x000b);
    I(0x05ae, 0x19, gbl_addhl(gbr.de));
    I(0x05af, 0x56, gbr.d = m_rd(gbr.hl));
    I(0x05b0, 0x7a, gbr.a = gbr.d);
    I(0x05b1, 0xe6, AND_(0x1f));
    I(0x05b3, 0x5f, gbr.e = gbr.a);
    I(0x05b4, 0x21, gbr.hl = 0xd008);
    I(0x05b7, 0x3a, gbr.a = gbl_rd(gbr.hl); gbr.hl--);
    I(0x05b8, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
    I(0x05b9, 0x7b, gbr.a = gbr.e);
    I(0x05ba, 0x77, gbl_wr(gbr.hl, gbr.a));
    I(0x05bb, 0x7a, gbr.a = gbr.d);
    I(0x05bc, 0xe6, AND_(0xe0));
    I(0x05be, 0x07, rot_a(0x07));
    I(0x05bf, 0x07, rot_a(0x07));
    I(0x05c0, 0x07, rot_a(0x07));
    I(0x05c1, 0x5f, gbr.e = gbr.a);
    I(0x05c2, 0x21, gbr.hl = 0xd00b);
    I(0x05c5, 0x3a, gbr.a = gbl_rd(gbr.hl); gbr.hl--);
    I(0x05c6, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
    I(0x05c7, 0x7b, gbr.a = gbr.e);
    I(0x05c8, 0x77, gbl_wr(gbr.hl, gbr.a));
    CALL_(0x05c9);
    c_sets(b);
    CALL_(0x05cc);
    c_key_colors(b);
    RET_(0x05cf);
    return;
out:
    BR(0x05a0, 0x18, 0);
    RET_(0x05cf);
}
/* $03DA (two titles): the logo's map again in bank 0 */
static void c_special_map(Boot *b) {
    I(0x03da, 0x3e, gbr.a = 0x19);
    I(0x03dc, 0xea, gbl_wr(0x9910, gbr.a));
    I(0x03df, 0x21, gbr.hl = 0x992f);
    for (;;) {
        I(0x03e2, 0x0e, gbr.c = 0x0c);
        for (;;) {
            I(0x03e4, 0x3d, gbr.a = gbl_dec(gbr.a));
            BR(0x03e5, 0x28, !gbr.zr);
            if (!gbr.zr) { RET_(0x03ef); return; }
            I(0x03e7, 0x32, gbl_wr(gbr.hl, gbr.a); gbr.hl--);
            I(0x03e8, 0x0d, gbr.c = gbl_dec(gbr.c));
            BR(0x03e9, 0x20, gbr.zr);
            if (!gbr.zr) break;
        }
        I(0x03eb, 0x2e, gbr.l = 0x0f);
        BR(0x03ed, 0x18, 0);
    }
}
/* $05D0: the last vertical blank, the mode and the colours left to the game */
static void c_handoff_mode(Boot *b) {
    CALL_(0x05d0);
    c_vblank(b);
    I(0x05d3, 0xfa, gbr.a = gbl_rd(0x0143));
    CBR(0x05d6, bit_(7, gbr.a));
    BR(0x05d8, 0x28, !gbr.zr);
    if (gbr.zr) {
        I(0x05da, 0xe0, gbl_wr(0xff4c, gbr.a));
        BR(0x05dc, 0x18, 0);
    } else {
        I(0x05de, 0x3e, gbr.a = 4);
        I(0x05e0, 0xe0, gbl_wr(0xff4c, gbr.a));
        I(0x05e2, 0x3e, gbr.a = 1);
        I(0x05e4, 0xe0, gbl_wr(0xff6c, gbr.a));
        I(0x05e6, 0x21, gbr.hl = 0xda00);
        CALL_(0x05e9);
        { /* $057B: HL advanced to the chosen combination, 24 bytes each */
            I(0x057b, 0xfa, gbr.a = gbl_rd(0xd008));
            I(0x057e, 0x11, gbr.de = 0x0018);
            I(0x0581, 0x3c, gbr.a = gbl_inc(gbr.a));
            for (;;) {
                I(0x0582, 0x3d, gbr.a = gbl_dec(gbr.a));
                BR(0x0583, 0x28, !gbr.zr);
                if (!gbr.zr) break;
                I(0x0585, 0x19, gbl_addhl(gbr.de));
                BR(0x0586, 0x20, gbr.zr);
                if (!gbr.zr) break;
            }
            RET_(0x0588);
        }
        I(0x05ec, 0x06, gbr.b = 0x10);
        I(0x05ee, 0x16, gbr.d = 0);
        I(0x05f0, 0x1e, gbr.e = 8);
        CALL_(0x05f2);
        c_palettes(b);
        I(0x05f5, 0x21, gbr.hl = 0x007a);
        I(0x05f8, 0xfa, gbr.a = gbl_rd(0xd000));
        I(0x05fb, 0x47, gbr.b = gbr.a);
        I(0x05fc, 0x0e, gbr.c = 2);
        for (;;) {
            I(0x05fe, 0x2a, gbr.a = m_rd(gbr.hl); gbr.hl++);
            I(0x05ff, 0xb8, gbl_cp(gbr.b));
            begin(b, 0x0600); /* call z */
            gbr.cyc += gbl_cyc_main[0xcc];
            if (!gbr.zr) {
                gbr.cyc += 12u;
                push16(0x0603);
                c_special_map(b);
            }
            I(0x0603, 0x0d, gbr.c = gbl_dec(gbr.c));
            BR(0x0604, 0x20, gbr.zr);
            if (!gbr.zr) break;
        }
    }
    RET_(0x0606);
}
/* $0291: the animation, $4E steps of two vertical blanks */
static void c_animate(Boot *b) {
    for (;;) {
        CALL_(0x0291);
        c_vblank(b);
        CALL_(0x0294);
        c_show(b);
        I(0x0297, 0x79, gbr.a = gbr.c);
        I(0x0298, 0xfe, gbl_cp(0x38));
        BR(0x029a, 0x20, gbr.zr);
        if (!gbr.zr) {
            PUSH_(0x029c, gbr.hl);
            I(0x029d, 0xaf, XOR_(gbr.a));
            I(0x029e, 0xe0, gbl_wr(0xff4f, gbr.a));
            I(0x02a0, 0x21, gbr.hl = 0x99a7);
            I(0x02a3, 0x3e, gbr.a = 0x38);
            for (;;) {
                I(0x02a5, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
                I(0x02a6, 0x3c, gbr.a = gbl_inc(gbr.a));
                I(0x02a7, 0xfe, gbl_cp(0x3f));
                BR(0x02a9, 0x20, gbr.zr);
                if (!gbr.zr) break;
            }
            I(0x02ab, 0x3e, gbr.a = 1);
            I(0x02ad, 0xe0, gbl_wr(0xff4f, gbr.a));
            POP_(0x02af, gbr.hl);
        }
        PUSH_(0x02b0, gbr.bc);
        PUSH_(0x02b1, gbr.hl);
        I(0x02b2, 0x21, gbr.hl = 0x0143);
        begin(b, 0x02b5); /* bit 7,(hl) */
        gbr.cyc += 8u;
        uint8_t v = gbl_rd(gbr.hl);
        gbr.cyc += 4u;
        bit_(7, v);
        begin(b, 0x02b7); /* call z */
        gbr.cyc += gbl_cyc_main[0xcc];
        if (!gbr.zr) {
            gbr.cyc += 12u;
            push16(0x02ba);
            c_choose(b);
        }
        POP_(0x02ba, gbr.hl);
        POP_(0x02bb, gbr.bc);
        CALL_(0x02bc);
        c_vblank(b);
        I(0x02bf, 0x79, gbr.a = gbr.c);
        I(0x02c0, 0xd6, gbl_sub(0x30));
        begin(b, 0x02c2); /* jp nc */
        gbr.cyc += gbl_cyc_main[0xd2] + (!gbr.cf ? 4u : 0u);
        if (gbr.cf) {
            I(0x02c5, 0x79, gbr.a = gbr.c);
            I(0x02c6, 0xfe, gbl_cp(0x01));
            begin(b, 0x02c8); /* jp z */
            gbr.cyc += gbl_cyc_main[0xca] + (!gbr.zr ? 4u : 0u);
            if (gbr.zr) {
                I(0x02cb, 0x7d, gbr.a = gbr.l);
                I(0x02cc, 0xfe, gbl_cp(0xd1));
                BR(0x02ce, 0x28, !gbr.zr);
                if (gbr.zr) {
                    PUSH_(0x02d0, gbr.bc);
                    I(0x02d1, 0x06, gbr.b = 3);
                    for (;;) {
                        I(0x02d3, 0x0e, gbr.c = 1);
                        for (;;) {
                            I(0x02d5, 0x16, gbr.d = 3);
                            for (;;) {
                                I(0x02d7, 0x7e, gbr.a = gbl_rd(gbr.hl));
                                I(0x02d8, 0xe6, AND_(0xf8));
                                I(0x02da, 0xb1, OR_(gbr.c));
                                I(0x02db, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
                                I(0x02dc, 0x15, gbr.d = gbl_dec(gbr.d));
                                BR(0x02dd, 0x20, gbr.zr);
                                if (!gbr.zr) break;
                            }
                            I(0x02df, 0x0c, gbr.c = gbl_inc(gbr.c));
                            I(0x02e0, 0x79, gbr.a = gbr.c);
                            I(0x02e1, 0xfe, gbl_cp(0x06));
                            BR(0x02e3, 0x20, gbr.zr);
                            if (!gbr.zr) break;
                        }
                        I(0x02e5, 0x11, gbr.de = 0x0011);
                        I(0x02e8, 0x19, gbl_addhl(gbr.de));
                        I(0x02e9, 0x05, gbr.b = gbl_dec(gbr.b));
                        BR(0x02ea, 0x20, gbr.zr);
                        if (!gbr.zr) break;
                    }
                    I(0x02ec, 0x11, gbr.de = 0xffa1);
                    I(0x02ef, 0x19, gbl_addhl(gbr.de));
                    POP_(0x02f0, gbr.bc);
                }
                I(0x02f1, 0x04, gbr.b = gbl_inc(gbr.b));
                I(0x02f2, 0x78, gbr.a = gbr.b);
                I(0x02f3, 0x1e, gbr.e = 0x83);
                I(0x02f5, 0xfe, gbl_cp(0x62));
                BR(0x02f7, 0x28, !gbr.zr);
                int note = !gbr.zr;
                if (!note) {
                    I(0x02f9, 0x1e, gbr.e = 0xc1);
                    I(0x02fb, 0xfe, gbl_cp(0x64));
                    BR(0x02fd, 0x20, gbr.zr);
                    note = !gbr.zr;
                }
                if (note) {
                    I(0x02ff, 0x7b, gbr.a = gbr.e);
                    I(0x0300, 0xe0, gbl_wr(0xff13, gbr.a));
                    I(0x0302, 0x3e, gbr.a = 0x87);
                    I(0x0304, 0xe0, gbl_wr(0xff14, gbr.a));
                }
            }
        }
        I(0x0306, 0xfa, gbr.a = gbl_rd(0xd002));
        I(0x0309, 0xfe, gbl_cp(0x00));
        BR(0x030b, 0x28, !gbr.zr);
        if (gbr.zr) { /* a combination was just taken: the animation waits */
            I(0x030d, 0x3d, gbr.a = gbl_dec(gbr.a));
            I(0x030e, 0xea, gbl_wr(0xd002, gbr.a));
            I(0x0311, 0x79, gbr.a = gbr.c);
            I(0x0312, 0xfe, gbl_cp(0x01));
            begin(b, 0x0314); /* jp z */
            gbr.cyc += gbl_cyc_main[0xca] + (!gbr.zr ? 4u : 0u);
            if (!gbr.zr) continue;
        }
        I(0x0317, 0x0d, gbr.c = gbl_dec(gbr.c));
        begin(b, 0x0318); /* jp nz */
        gbr.cyc += gbl_cyc_main[0xc2] + (gbr.zr ? 4u : 0u);
        if (!gbr.zr) break;
    }
    RET_(0x031b);
}
/* $034A: one step of the fade: every colour of $D840 one notch whiter */
static void c_fade_step(Boot *b) {
    PUSH_(0x034a, gbr.bc);
    PUSH_(0x034b, gbr.de);
    PUSH_(0x034c, gbr.hl);
    I(0x034d, 0x21, gbr.hl = 0xd840);
    I(0x0350, 0x0e, gbr.c = 0x20);
    /* the three five-bit fields, each incremented unless already $1F */
#define SATURATE(p_cp, p_jr, p_inc) do { I(p_cp, 0xfe, gbl_cp(0x1f)); BR(p_jr, 0x28, !gbr.zr); \
        if (gbr.zr) I(p_inc, 0x3c, gbr.a = gbl_inc(gbr.a)); } while (0)
    for (;;) {
        I(0x0352, 0x7e, gbr.a = gbl_rd(gbr.hl));
        I(0x0353, 0xe6, AND_(0x1f));
        SATURATE(0x0355, 0x0357, 0x0359);
        I(0x035a, 0x57, gbr.d = gbr.a);
        I(0x035b, 0x2a, gbr.a = gbl_rd(gbr.hl); gbr.hl++);
        I(0x035c, 0x07, rot_a(0x07));
        I(0x035d, 0x07, rot_a(0x07));
        I(0x035e, 0x07, rot_a(0x07));
        I(0x035f, 0xe6, AND_(0x07));
        I(0x0361, 0x47, gbr.b = gbr.a);
        I(0x0362, 0x3a, gbr.a = gbl_rd(gbr.hl); gbr.hl--);
        I(0x0363, 0x07, rot_a(0x07));
        I(0x0364, 0x07, rot_a(0x07));
        I(0x0365, 0x07, rot_a(0x07));
        I(0x0366, 0xe6, AND_(0x18));
        I(0x0368, 0xb0, OR_(gbr.b));
        SATURATE(0x0369, 0x036b, 0x036d);
        I(0x036e, 0x0f, rot_a(0x0f));
        I(0x036f, 0x0f, rot_a(0x0f));
        I(0x0370, 0x0f, rot_a(0x0f));
        I(0x0371, 0x47, gbr.b = gbr.a);
        I(0x0372, 0xe6, AND_(0xe0));
        I(0x0374, 0xb2, OR_(gbr.d));
        I(0x0375, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
        I(0x0376, 0x78, gbr.a = gbr.b);
        I(0x0377, 0xe6, AND_(0x03));
        I(0x0379, 0x5f, gbr.e = gbr.a);
        I(0x037a, 0x7e, gbr.a = gbl_rd(gbr.hl));
        I(0x037b, 0x0f, rot_a(0x0f));
        I(0x037c, 0x0f, rot_a(0x0f));
        I(0x037d, 0xe6, AND_(0x1f));
        SATURATE(0x037f, 0x0381, 0x0383);
        I(0x0384, 0x07, rot_a(0x07));
        I(0x0385, 0x07, rot_a(0x07));
        I(0x0386, 0xb3, OR_(gbr.e));
        I(0x0387, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
        I(0x0388, 0x0d, gbr.c = gbl_dec(gbr.c));
        BR(0x0389, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
#undef SATURATE
    POP_(0x038b, gbr.hl);
    POP_(0x038c, gbr.de);
    POP_(0x038d, gbr.bc);
    RET_(0x038e);
}
/* $033E ($0341 goes on from where HL is): a VRAM DMA from five bytes */
static void c_dma(Boot *b, uint16_t entry) {
    if (entry == 0x33eu) I(0x033e, 0x21, gbr.hl = 0x0008);
    I(0x0341, 0x11, gbr.de = 0xff51);
    I(0x0344, 0x0e, gbr.c = 5);
    CALL_(0x0346);
    c_copy(b);
    RET_(0x0349);
}
/* $031C: the fade, then the screen cleared by VRAM DMA from the work RAM */
static void c_fade(Boot *b) {
    I(0x031c, 0x0e, gbr.c = 0x26);
    for (;;) {
        CALL_(0x031e);
        c_fade_step(b);
        CALL_(0x0321);
        c_vblank(b);
        CALL_(0x0324);
        c_show(b);
        I(0x0327, 0x0d, gbr.c = gbl_dec(gbr.c));
        BR(0x0328, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    CALL_(0x032a);
    c_vblank(b);
    I(0x032d, 0x3e, gbr.a = 1);
    I(0x032f, 0xe0, gbl_wr(0xff4f, gbr.a));
    CALL_(0x0331);
    c_dma(b, 0x33e);
    CALL_(0x0334);
    c_dma(b, 0x341);
    I(0x0337, 0xaf, XOR_(gbr.a));
    I(0x0338, 0xe0, gbl_wr(0xff4f, gbr.a));
    CALL_(0x033a);
    c_dma(b, 0x33e);
    RET_(0x033d);
}

static int boot_cgb(Boot *b, const GblBootInput *in, GblBootInfo *out) {
    gbr.a = 0; gbr.zr = 1; gbr.nf = gbr.hf = gbr.cf = 0;
    gbr.bc = gbr.de = gbr.hl = 0; gbr.sp = 0;
    I(0x0000, 0x31, gbr.sp = 0xfffe);
    I(0x0003, 0x3e, gbr.a = 2);
    I(0x0005, 0xc3, (void)0);
    I(0x007c, 0xe0, gbl_wr(0xff70, gbr.a));
    I(0x007e, 0x3e, gbr.a = 0xfc);
    I(0x0080, 0xe0, gbl_wr(0xff47, gbr.a));
    CALL_(0x0082);
    c_sound(b);
    CALL_(0x0085);
    c_clear(b, 0x200);
    I(0x0088, 0x26, gbr.h = 0xd0);
    CALL_(0x008a);
    c_clear(b, 0x203);
    I(0x008d, 0x21, gbr.hl = 0xfe00);
    I(0x0090, 0x0e, gbr.c = 0xa0);
    I(0x0092, 0xaf, XOR_(gbr.a));
    for (;;) {
        I(0x0093, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
        I(0x0094, 0x0d, gbr.c = gbl_dec(gbr.c));
        BR(0x0095, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    /* the header's logo to HRAM and, doubled, to the tiles */
    I(0x0097, 0x11, gbr.de = 0x0104);
    I(0x009a, 0x21, gbr.hl = 0x8010);
    I(0x009d, 0x4c, gbr.c = gbr.h);
    for (;;) {
        I(0x009e, 0x1a, gbr.a = gbl_rd(gbr.de));
        I(0x009f, 0xe2, gbl_wr((uint16_t)(0xff00u | gbr.c), gbr.a));
        I(0x00a0, 0x0c, gbr.c = gbl_inc(gbr.c));
        CALL_(0x00a1);
        c_logo_rows(b, 0x3c6);
        CALL_(0x00a4);
        c_logo_rows(b, 0x3c7);
        I(0x00a7, 0x13, gbr.de++);
        I(0x00a8, 0x7b, gbr.a = gbr.e);
        I(0x00a9, 0xfe, gbl_cp(0x34));
        BR(0x00ab, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    I(0x00ad, 0x11, gbr.de = 0x0072);
    I(0x00b0, 0x06, gbr.b = 8);
    for (;;) {
        I(0x00b2, 0x1a, gbr.a = m_rd(gbr.de));
        I(0x00b3, 0x13, gbr.de++);
        I(0x00b4, 0x22, gbl_wr(gbr.hl, gbr.a); gbr.hl++);
        I(0x00b5, 0x23, gbr.hl++);
        I(0x00b6, 0x05, gbr.b = gbl_dec(gbr.b));
        BR(0x00b7, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    CALL_(0x00b9);
    c_screen(b);
    I(0x00bc, 0x3e, gbr.a = 1);
    I(0x00be, 0xe0, gbl_wr(0xff4f, gbr.a));
    I(0x00c0, 0x3e, gbr.a = 0x91);
    I(0x00c2, 0xe0, gbl_wr(0xff40, gbr.a));
    I(0x00c4, 0x21, gbr.hl = 0x98b2);
    I(0x00c7, 0x06, gbr.b = 0x4e);
    I(0x00c9, 0x0e, gbr.c = 0x44);
    CALL_(0x00cb);
    c_animate(b);
    /* the first 24 bytes of the logo, from their HRAM copy */
    I(0x00ce, 0xaf, XOR_(gbr.a));
    I(0x00cf, 0xe0, gbl_wr(0xff4f, gbr.a));
    I(0x00d1, 0x0e, gbr.c = 0x80);
    I(0x00d3, 0x21, gbr.hl = 0x0042);
    I(0x00d6, 0x06, gbr.b = 0x18);
    for (;;) {
        I(0x00d8, 0xf2, gbr.a = gbl_rd((uint16_t)(0xff00u | gbr.c)));
        I(0x00d9, 0x0c, gbr.c = gbl_inc(gbr.c));
        I(0x00da, 0xbe, gbl_cp(m_rd(gbr.hl)));
        if (gbr.zr) { b->cyc = gbr.cyc; return lock(b, in, out, 0x00db); }
        BR(0x00db, 0x20, 0);
        I(0x00dd, 0x23, gbr.hl++);
        I(0x00de, 0x05, gbr.b = gbl_dec(gbr.b));
        BR(0x00df, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    I(0x00e1, 0x21, gbr.hl = 0x0134);
    I(0x00e4, 0x06, gbr.b = 0x19);
    I(0x00e6, 0x78, gbr.a = gbr.b);
    for (;;) {
        I(0x00e7, 0x86, gbl_add(gbl_rd(gbr.hl)));
        I(0x00e8, 0x2c, gbr.l = gbl_inc(gbr.l));
        I(0x00e9, 0x05, gbr.b = gbl_dec(gbr.b));
        BR(0x00ea, 0x20, gbr.zr);
        if (!gbr.zr) break;
    }
    I(0x00ec, 0x86, gbl_add(gbl_rd(gbr.hl)));
    if (gbr.zr) { b->cyc = gbr.cyc; return lock(b, in, out, 0x00ed); }
    BR(0x00ed, 0x20, 0);
    CALL_(0x00ef);
    c_fade(b);
    BR(0x00f2, 0x18, 0);
    CALL_(0x00f6);
    c_handoff_mode(b);
    I(0x00f9, 0xaf, XOR_(gbr.a));
    I(0x00fa, 0xe0, gbl_wr(0xff70, gbr.a));
    I(0x00fc, 0x3e, gbr.a = 0x11);
    I(0x00fe, 0xe0, gbl_wr(0xff50, gbr.a));
    begin(b, 0x0100); /* the cartridge's first instruction: events due there */
    gbr.ime = 0;
    if (out) { out->cycles = gbr.cyc; out->frames = gbl_frame; out->polls = b->polls; }
    return 0;
}
#endif /* GBL_CGB */

/* The power-on state the console gives a 2304-byte boot ROM (the same pokes
 * the machine's start does): the divider reset, the LCD off until the boot's
 * own LCDC write, and a clear IF.  The 256-byte DMG boot starts with the LCD on
 * (the power-on LCDC=$91) and gets none of this. */
static void colour_console_power_on(Boot *b) {
    gbl_wr(0xff04, 0);
    gbl_wr(0xff40, 0);
    gbl_io[0x0f] = 0;
    b->cyc = gbr.cyc;
}

const char *gbl_boot_hle_reason(int variant) {
    switch (variant) {
    case GBL_BOOT_DMG1: case GBL_BOOT_MGB: case GBL_BOOT_AGB:
    case GBL_BOOT_DMG_NOANIM: case GBL_BOOT_CGB_NOANIM: return 0;
    case GBL_BOOT_CGB1: return GBL_CGB ? 0 : "this build has no colour hardware";
    /* DMG0 and CGB0: written from public documentation, never measured */
    case GBL_BOOT_DMG0: return 0;
    case GBL_BOOT_CGB0: return GBL_CGB ? 0 : "this build has no colour hardware";
    case GBL_BOOT_SAMEBOY_DMG: case GBL_BOOT_SAMEBOY_CGB: case GBL_BOOT_SAMEBOY_AGB:
        return "SameBoy's boot programs are free software, not console hardware: give the file to use them";
    default: return "unknown boot variant";
    }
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
    case GBL_BOOT_CGB0:
    case GBL_BOOT_CGB1:
    case GBL_BOOT_CGB_NOANIM:
    case GBL_BOOT_AGB:
        colour_console_power_on(&b);
        break;
    default: break;
    }
#if GBL_CGB
    /* A colour console boots in colour mode whatever the cartridge; the
     * cartridge's own mode (gbl_power_on) comes back at the hand-off: this
     * runtime has no KEY0 compatibility mode, a DMG cartridge runs as a DMG. */
    const uint8_t cart_mode = gbl_cgb;
    if (variant == GBL_BOOT_CGB1 || variant == GBL_BOOT_CGB0) gbl_cgb = 1;
#endif
    switch (variant) {
    case GBL_BOOT_DMG0: b.dmg0 = 1; rc = boot_dmg(&b, in, out); break;
    case GBL_BOOT_DMG1: rc = boot_dmg(&b, in, out); break;
    case GBL_BOOT_MGB: b.mgb = 1; rc = boot_dmg(&b, in, out); break;
#if GBL_CGB
    case GBL_BOOT_CGB1: rc = boot_cgb(&b, in, out); break;
    case GBL_BOOT_CGB0: { /* CGB1 program, wave RAM left as at power-on */
        uint8_t wave[16];
        memcpy(wave, &gbl_io[0x30], sizeof wave);
        rc = boot_cgb(&b, in, out);
        memcpy(&gbl_io[0x30], wave, sizeof wave);
        break;
    }
#endif
    case GBL_BOOT_AGB: rc = boot_agb(&b, in, out); break;
    case GBL_BOOT_DMG_NOANIM: rc = boot_dmg_noanim(&b, in, out); break;
    case GBL_BOOT_CGB_NOANIM: rc = boot_cgb_noanim(&b, in, out); break;
    default: (void)in; (void)out; break;   /* gbl_boot_hle_reason() says why */
    }
#if GBL_CGB
    gbl_cgb = cart_mode;
#endif
#if GBL_BOOT_HLE_TRACE_HOST || GBL_HOST_REF
    if (b.trace) fclose(b.trace);
#endif
    return rc;
}

/* The console's own boot, for gbl_reset(): the DMG program for a DMG
 * cartridge, the CGB Rev 1 one for a colour cartridge (a DMG cartridge stays a
 * DMG: this runtime does not colour it).  Calls the programs directly: the
 * other variants are dropped from a firmware by the section garbage
 * collection. */
void gbl_boot_reset(void) {
    Boot b;
    memset(&b, 0, sizeof b);
    b.cyc = gbr.cyc;
    /* silent: no platform hook, no picture, and the boot's frames are not
     * counted (a host's frame 0 is the cartridge's first) */
    const uint32_t frame = gbl_frame;
    const uint8_t skip = gbl_skip_render;
    gbl_booting = 1;
    gbl_skip_render = 1;
#if GBL_CGB
    if (gbl_cgb) {
        colour_console_power_on(&b);
        gbl_boot_locked = boot_cgb(&b, 0, 0) != 0;
    } else
#endif
        gbl_boot_locked = boot_dmg(&b, 0, 0) != 0;
    gbl_skip_render = skip;
    gbl_booting = 0;
    gbl_frame = frame;
    if (gbl_boot_locked) {
        gbl_ie = 0;
        gbr.ime = 0;
    }
    gbl_update_evt();
}
