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
    if (!b->frozen) at(b, b->cyc + cost - 4u);
    gbl_wr(a, v);
    ins(b, pc, cost);
}
static uint8_t ld(Boot *b, uint16_t pc, uint16_t a, uint32_t cost) {
    if (!b->frozen) at(b, b->cyc + cost - 4u);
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
    if (!b->frozen) at(b, b->cyc + cost - 4u);
    uint8_t v = gbl_rd(a);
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

/* The boot's last full sync of the real machine is a LY=144 flip: the line
 * start brings the frame housekeeping along, the timer with it, and whatever
 * runs after it (the polls that fall through, the frozen tail) advances
 * nothing.  The timer's view therefore lands on that flip's cycle: the
 * line_start the last sync crossed, plus `at_flip` when the boot turned the
 * LCD on itself (the native line starts two dots before the enable the
 * housekeeping runs on).  The two state structs are not exported (gbl_ppu.c,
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
    ins(b, 0x00fc, LD_R_N); gbr.a = 1;
    st(b, 0x00fe, 0xff50, 1, LDH_N_A);
    gbr.bc = 0x0013; gbr.de = 0x00d8; gbr.hl = 0x014d; gbr.sp = 0xfffe; gbr.pc = 0x0100; gbr.ime = 0;
    /* The hand-off itself is not a device access: the devices keep the frozen
     * view, only the clock lands on the hand-off cycle. */
    gbr.cyc = b->cyc;
    handoff_timer_view(0);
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
    handoff_timer_view(2);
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
    case GBL_BOOT_CGB0:
    case GBL_BOOT_CGB1:
    case GBL_BOOT_CGB_NOANIM:
    case GBL_BOOT_AGB:
        /* The power-on state the console gives a 2304-byte boot ROM (the same
         * pokes the machine's start does): the divider reset, the LCD off
         * until the boot's own LCDC write, and a clear IF.  The 256-byte DMG
         * boot starts with the LCD on (the power-on LCDC=$91) and gets none
         * of this. */
        gbl_wr(0xff04, 0);
        gbl_wr(0xff40, 0);
        gbl_io[0x0f] = 0;
        b.cyc = gbr.cyc;
        break;
    default: break;
    }
    switch (variant) {
    case GBL_BOOT_DMG1: rc = boot_dmg(&b, in, out); break;
    case GBL_BOOT_AGB: rc = boot_agb(&b, in, out); break;
    case GBL_BOOT_DMG_NOANIM: rc = boot_dmg_noanim(&b, in, out); break;
    case GBL_BOOT_CGB_NOANIM: rc = boot_cgb_noanim(&b, in, out); break;
    default: (void)in; (void)out; break;   /* not run by this build yet */
    }
#if GBL_BOOT_HLE_TRACE_HOST || GBL_HOST_REF
    if (b.trace) fclose(b.trace);
#endif
    return rc;
}

/* The console's own boot, for gbl_reset(): the DMG program for a DMG
 * cartridge.  A CGB cartridge needs the CGB Rev 1 program with its animation,
 * which is not written yet: it starts from the post-boot registers
 * (gbl_skip_boot).  Calls the variant directly: the others are dropped from a
 * firmware by the section garbage collection. */
void gbl_boot_reset(void) {
#if GBL_CGB
    if (gbl_cgb) {
        gbl_skip_boot();
        return;
    }
#endif
    Boot b;
    memset(&b, 0, sizeof b);
    b.cyc = gbr.cyc;
    /* silent: no platform hook, no picture, and the boot's frames are not
     * counted (a host's frame 0 is the cartridge's first) */
    const uint32_t frame = gbl_frame;
    const uint8_t skip = gbl_skip_render;
    gbl_booting = 1;
    gbl_skip_render = 1;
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
