/*
 * gbl_boot_hle - the console's boot ROM, rewritten as native code (gbl_boot_hle.h).
 *
 * The boot is a program; here it is the same program without the CPU: every
 * effect the real one has on the machine (a register write, a tile row, a stack
 * push, a note) is played at the cycle the real one reaches it, and between two
 * effects nothing is interpreted.  A stamp is the sum of the costs of the
 * instructions skipped, taken from the runtime's own cycle table (gbl_cycles.h):
 * the HLE follows the machine it runs on, whatever its timing, and a phase keeps
 * its duration when the cartridge changes it (the logo, the checksum).  Devices
 * (PPU, APU, timer) are brought to each stamp with gbl_sync(): the state is the
 * one the timed accesses produce, not a picture of the real boot's end.
 *
 * A wait is the only thing that depends on the machine's clock: the boot polls
 * a register in a loop of `period` cycles, and the read of the poll that starts
 * at cycle t sees the register 4 cycles before the instruction ends (its last
 * M-cycle).  The first poll that sees the wanted value is found by skipping
 * whole lines of polls (gbl_ppu_stable_until) instead of polling them all.
 */
/* the cycle table as a declaration only (gbl_cycles.h) */
#define GBL_CYCLES_EXTERN
#include <string.h>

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
#define LD_A_R    C(0x7f)   /* ld a,r     */
#define LD_R_A    C(0x4f)   /* ld r,a     */
#define LD_A_RP   C(0x0a)   /* ld a,(rp)  */
#define LD_RP_A   C(0x02)   /* ld (rp),a  */
#define LD_HL_A   C(0x77)   /* ld (hl),a  */
#define LD_HLI_A  C(0x22)   /* ld (hl+),a */
#define LD_HLD_A  C(0x32)   /* ld (hl-),a */
#define LDH_A_N   C(0xf0)   /* ldh a,(n)  */
#define LDH_N_A   C(0xe0)   /* ldh (n),a  */
#define LD_NN_A   C(0xea)   /* ld (nn),a  */
#define INC_RP    C(0x03)   /* inc rp     */
#define DEC_R     C(0x05)   /* dec r      */
#define RL_R      8u        /* rl r       */
#define RLA       C(0x17)   /* rla        */
#define PUSH      C(0xc5)   /* push       */
#define POP       C(0xc1)   /* pop        */
#define CALL      C(0xcd)   /* call       */
#define RET       C(0xc9)   /* ret        */
#define JR_NT     C(0x20)   /* jr cc (not taken) */
#define JR_T      (JR_NT + 4u)
#define CP_N      C(0xfe)   /* cp n       */
#define CP_HL     C(0xbe)   /* cp (hl)    */
#define ADD_A_HL  C(0x86)   /* add a,(hl) */
#define SUB_R     C(0x90)   /* sub r      */

typedef struct {
    uint32_t cyc;   /* start of the next instruction */
    uint32_t polls;
    uint16_t sp;
} Boot;

/* Bring the devices to `cyc`. */
static void at(Boot *b, uint32_t cyc) {
    gbr.cyc = cyc;
    gbl_sync();
}

/* The access of an instruction starting now whose only access is its last
 * M-cycle (a store, a load of one byte): 4 cycles before it ends. */
static void wr(Boot *b, uint16_t a, uint8_t v, uint32_t cost) {
    at(b, b->cyc + cost - 4u);
    gbl_wr(a, v);
    b->cyc += cost;
}
static uint8_t rd(Boot *b, uint16_t a, uint32_t cost) {
    at(b, b->cyc + cost - 4u);
    uint8_t v = gbl_rd(a);
    b->cyc += cost;
    return v;
}
/* push bc: the high byte first, as the CPU writes it */
static void push(Boot *b, uint16_t v) {
    b->sp = (uint16_t)(b->sp - 2);
    gbl_wr((uint16_t)(b->sp + 1), (uint8_t)(v >> 8));
    gbl_wr(b->sp, (uint8_t)v);
}

/* First poll (start cycle) of a loop of `period` cycles whose read of register
 * $FF00+n sees (value & mask) == want.  The caller resumes at that poll. */
static uint32_t poll(Boot *b, uint8_t n, uint8_t mask, uint8_t want, uint32_t period) {
    uint32_t t = b->cyc;
    for (;;) {
        at(b, t + LDH_A_N - 4u);
        b->polls++;
        if ((gbl_rd((uint16_t)(0xff00u + n)) & mask) == want) return t;
        /* the register cannot change before the PPU's next transition: every
         * poll that reads before it sees the same value */
        uint32_t limit = gbl_ppu_stable_until(), now = t + LDH_A_N - 4u;
        uint32_t skip = limit > now ? (limit - 1u - now) / period : 0;
        t += (skip + 1u) * period;
    }
}

/* A boot that locks spins forever (`jr` to itself: no access, nothing changes
 * any more): the machine is left where the real one locks. */
static int lock(Boot *b, const GblBootInput *in, GblBootInfo *out) {
    (void)in;
    at(b, b->cyc);
    if (out) { out->cycles = gbr.cyc; out->frames = gbl_frame; out->polls = b->polls; }
    return 1;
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

/* ---- DMG (the 256-byte boot ROM, Rev 1) ------------------------------------- */

/* $0095/$0096: two tile rows of the logo from the byte in C, through A.  Four
 * times the top bit of C goes into A (twice: a pixel is two bits) and the top
 * bit of A into C, with BC pushed around the first pair: the pop brings C back
 * before the second RL C, so both halves of the row see the same C bit.  The
 * carry is part of the way through: it comes in from the caller (the CP that
 * ends the byte loop), and the second call ($0096) starts from the carry, C
 * and A as the first one left them. */
static uint8_t logo_rows(Boot *b, uint8_t a, uint8_t *cp, uint8_t *fp) {
    uint8_t c = *cp, f = *fp;
    for (uint8_t n = 4; n; n--) {
        uint8_t c0 = c, k;
        push(b, (uint16_t)((n << 8) | c0));      /* push bc */
        k = (uint8_t)((c << 1) | f); f = c >> 7; c = k;   /* rl c */
        k = (uint8_t)((a << 1) | f); f = a >> 7; a = k;   /* rla */
        b->sp = (uint16_t)(b->sp + 2);           /* pop bc */
        c = c0;
        k = (uint8_t)((c << 1) | f); f = c >> 7; c = k;
        k = (uint8_t)((a << 1) | f); f = a >> 7; a = k;
    }
    *cp = c;
    *fp = f;
    return a;
}
/* $0096: ld b,4 ; 4 x (push bc, rl c, rla, pop bc, rl c, rla, dec b, jr nz) ;
 * ld (hl+),a, inc hl, ld (hl+),a, inc hl ; ret.  The rows are written here. */
#define ROWS_LOOP (PUSH + RL_R + RLA + POP + RL_R + RLA + DEC_R)
static uint32_t logo_tile(Boot *b, uint8_t *a, uint8_t *c, uint8_t *f, uint16_t hl) {
    uint8_t r;
    r = logo_rows(b, *a, c, f);
    b->sp = (uint16_t)(b->sp + 2);     /* ret */
    gbl_vram_wr((uint16_t)(hl - 0x8000u), r); gbl_vram_wr((uint16_t)(hl + 2u - 0x8000u), r);
    r = logo_rows(b, r, c, f);
    b->sp = (uint16_t)(b->sp + 2);     /* ret */
    gbl_vram_wr((uint16_t)(hl + 4u - 0x8000u), r); gbl_vram_wr((uint16_t)(hl + 6u - 0x8000u), r);
    /* $0095: call, ld c,a ; $0096 x2: call, ld b,4, loop, two stores, ret */
    return CALL + LD_R_A + 2u * (CALL + LD_R_N + 4u * ROWS_LOOP + 3u * JR_T + JR_NT
                                 + 2u * (LD_HLI_A + INC_RP) + RET);
}

static int boot_dmg(Boot *b, const GblBootInput *in, GblBootInfo *out) {
    const uint8_t *rom = gbl_rom;
    uint32_t c = b->cyc;
    uint8_t a;
    b->sp = 0xfffe;

    /* $0000: SP=$FFFE, A=0, VRAM cleared from $9FFF down.  LCD off: no device
     * looks at these cycles, the fill is a memset and the clock jumps. */
    memset(gbl_vram, 0, 0x2000);
    c += LD_SP_N + 4u + LD_RP_N + 8192u * (LD_HLD_A + 8u + JR_T);

    /* $000C: the audio channels set up, BGP=$FC. */
    c += LD_RP_N + LD_R_N + LD_R_N;
    b->cyc = c; wr(b, 0xff26, 0x80, LD_HLD_A);
    wr(b, 0xff11, 0x80, LD_RP_A);
    c = b->cyc + 4u + LD_R_N;              /* inc c ; ld a,$f3 */
    b->cyc = c; wr(b, 0xff12, 0xf3, LD_RP_A);
    wr(b, 0xff25, 0xf3, LD_HLD_A);
    c = b->cyc + LD_R_N;
    b->cyc = c; wr(b, 0xff24, 0x77, LD_HL_A);
    c = b->cyc + LD_R_N;
    b->cyc = c; wr(b, 0xff47, 0xfc, LDH_N_A);

    /* $0021: the logo ($0104-$0133), one tile per byte: four low-plane rows at
     * $8010+8n (the high plane stays clear). */
    c = b->cyc + LD_RP_N + LD_RP_N;
    uint8_t f = 0;   /* the carry the first byte's rows start from: the `xor a` of the clear loop */
    for (unsigned i = 0; i < 48; i++) {
        uint8_t cc = gbl_load_u8(rom + 0x104u + i);
        a = cc;
        c += LD_A_RP + CALL; push(b, 0x002b);
        c += logo_tile(b, &a, &cc, &f, (uint16_t)(0x8010u + 8u * i));
        /* inc de ; ld a,e ; cp $34: carry while E < $34, clear on the last byte */
        c += INC_RP + LD_R_A + CP_N + JR_T;
        f = (uint8_t)(((i + 0x04u) & 0xffu) < 0x34u);
    }
    /* $0034: the (R) tile in the high plane at $8190-$819E. */
    c += LD_RP_N + LD_R_N;
    for (unsigned i = 0; i < 8; i++) {
        gbl_vram_wr((uint16_t)(0x190u + 2u * i), mark[i]);
        c += LD_A_RP + INC_RP + LD_HLI_A + INC_RP + DEC_R + (i < 7 ? JR_T : JR_NT);
    }

    /* $0040: the tile map: $19 at $9910, $18..$01 up to $992F, $0C..$01 up to $990F. */
    gbl_vram_wr(0x1910, 0x19);
    c += LD_R_N + LD_NN_A + LD_RP_N + LD_R_N;
    a = 0x19;
    for (uint8_t cc = 0x0c, l = 0x2f;;) {
        a--; c += DEC_R;
        if (!a) { c += JR_NT; break; }
        c += JR_NT;
        gbl_vram_wr((uint16_t)(0x1900u + l), a);
        c += LD_HLD_A + DEC_R;
        if (!--cc) { c += JR_NT + LD_H_N + JR_T; cc = 0x0c; l = 0x0f; }   /* ld l,$0f */
        else { c += JR_T; l--; }
    }
    /* $0055: SCY=$64, LCD on. */
    c += LD_H_A + LD_R_N + LD_R_A;
    b->cyc = c; wr(b, 0xff42, 0x64, LDH_N_A);
    c = b->cyc + LD_R_N;
    b->cyc = c; wr(b, 0xff40, 0x91, LDH_N_A);

    /* $005F: the scroll.  Two passes over the wait: 100 steps of SCY-1 (B=1),
     * then 32 steps at SCY=0 (B=0).  A step waits for line $90 twice (E=2),
     * each wait being 12 polls of the line (C): the first poll of the 12
     * catches the line, the others fall inside it (the line lasts 456 cycles,
     * an iteration 44).  At steps $62 and $64 of the first pass a note is
     * played (frequencies $083 and $0C1). */
    c += INC_RP;   /* inc b: B=1 */
    uint8_t bb = 1, h = 0, d = 0x64;
    for (int pass = 0; pass < 2; pass++) {
        for (;;) {
            c += LD_R_N + LD_R_N;                       /* ld e,2 ; ld c,$0c */
            for (unsigned e = 0; e < 2; e++) {
                for (unsigned k = 0; k < 12; k++) {
                    b->cyc = c;
                    /* ldh a,(ff44) ; cp $90 ; jr nz */
                    c = poll(b, 0x44, 0xff, 0x90, LDH_A_N + CP_N + JR_T) + LDH_A_N + CP_N + JR_NT;
                    c += DEC_R + (k < 11 ? JR_T : JR_NT);    /* dec c ; jr nz */
                }
                c += DEC_R + (e < 1 ? JR_T : JR_NT);        /* dec e ; jr nz */
            }
            /* $0070: ld c,$13 ; inc h ; ld a,h ; ld e,$83 ; cp $62 ; jr z */
            c += LD_R_N + INC_RP + LD_R_A + LD_R_N + CP_N;
            h = (uint8_t)(h + 1);
            uint8_t note = 0;
            if (h == 0x62) { c += JR_T; note = 0x83; }
            else {
                c += JR_NT;
                /* ld e,$c1 ; cp $64 ; jr nz */
                if (h == 0x64) { c += LD_R_N + CP_N + JR_NT; note = 0xc1; }
                else c += LD_R_N + CP_N + JR_T;
            }
            if (note) {
                /* ld a,e ; ld (ff00+c),a ; inc c ; ld a,$87 ; ld (ff00+c),a */
                c += LD_R_A;
                b->cyc = c; wr(b, 0xff13, note, LD_RP_A);
                c = b->cyc + INC_RP + LD_R_N;
                b->cyc = c; wr(b, 0xff14, 0x87, LD_RP_A);
                c = b->cyc;
            }
            /* $0086: SCY -= B ; dec d ; jr nz */
            a = rd(b, 0xff42, LDH_A_N);
            c += SUB_R;
            b->cyc = c; wr(b, 0xff42, (uint8_t)(a - bb), LDH_N_A);
            c = b->cyc + DEC_R;
            if (!--d) { c += JR_NT; break; }
            c += JR_T;
        }
        /* $008E: dec b ; jr nz,$00e0.  Not taken after the first pass: ld d,$20,
         * jr $0060 (32 steps, B=0).  Taken after the second: $00e0-$00e2 is
         * header data read as code (`inc b`: B back to 0). */
        bb--; c += DEC_R;
        if (pass == 0) { c += JR_NT + LD_R_N + JR_T; d = 0x20; }
        else c += JR_T + INC_RP;
    }

    /* $00E0: the logo of the header against the boot ROM's copy, byte by byte
     * up to $0133 (ld hl,$0104 ; ld de,$00a8), then the header checksum
     * ($0134-$014C), which ends in A=0. */
    c += LD_RP_N + LD_RP_N;
    for (unsigned i = 0; i < 48; i++) {
        /* ld a,(de) ; inc de ; cp (hl) ; jr nz,$00e9 ; inc hl ; ld a,l ; cp $34 ; jr nz */
        c += LD_A_RP + INC_RP + CP_HL;
        if (gbl_load_u8(rom + 0x104u + i) != logo_bytes[i]) return lock(b, in, out);
        c += JR_NT + INC_RP + LD_R_A + CP_N + (i < 47 ? JR_T : JR_NT);
    }
    c += LD_R_N;   /* ld b,$19 */
    a = 0;
    for (unsigned i = 0; i < 25; i++) {
        /* ld a,b ; add a,(hl) ; inc hl ; dec b ; jr nz */
        a = (uint8_t)(a + gbl_load_u8(rom + 0x134u + i));
        c += LD_R_A + ADD_A_HL + INC_RP + DEC_R + (i < 24 ? JR_T : JR_NT);
    }
    a = (uint8_t)(a + gbl_load_u8(rom + 0x14du));   /* add a,(hl) */
    c += ADD_A_HL;
    if (a) return lock(b, in, out);                    /* jr nz,$00fa: spins on itself */
    /* $00FC: ld a,1 ; ldh ($ff50),a: the boot ROM leaves, the PC runs on into
     * $0100 with A=1 and Z. */
    c += JR_NT + LD_R_N;
    b->cyc = c; wr(b, 0xff50, 0x01, LDH_N_A);
    at(b, b->cyc);
    gbr.a = 0x01; gbr.zr = gbr.nf = gbr.hf = gbr.cf = 0;
    gbr.bc = 0x0013; gbr.de = 0x00d8; gbr.hl = 0x014d; gbr.sp = 0xfffe; gbr.pc = 0x0100;
    if (out) { out->cycles = gbr.cyc; out->frames = gbl_frame; out->polls = b->polls; }
    return 0;
}

int gbl_boot_hle(int variant, const GblBootInput *in, GblBootInfo *out) {
    Boot b = { gbr.cyc, 0, 0xfffe };
    switch (variant) {
    case GBL_BOOT_DMG1: return boot_dmg(&b, in, out);
    default: (void)in; (void)out; return -1;   /* not run by this build yet */
    }
}
