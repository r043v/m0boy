/* Every opcode of the 68000, one step each on a flat machine: the illegal ones
 * take vector 4, 10 or 11 with their own address stacked, the others do not.
 * Which is which is written here a second time, as the rows of the opcode map
 * of the M68000 Programmer's Reference Manual, apart from m68k_legal. */
#include "../targets/m68k/runtime/m68k_cpu.h"
#include <stdio.h>
#include <string.h>

typedef M68kCpu M68kMachine;
static uint8_t ram[0x10000];

static uint8_t m68k_rd8(M68kMachine *m, uint32_t a) { (void)m; return ram[a & 0xffffu]; }
static uint16_t m68k_rd16(M68kMachine *m, uint32_t a) { return (uint16_t)(m68k_rd8(m, a) << 8 | m68k_rd8(m, a + 1u)); }
static void m68k_wr8(M68kMachine *m, uint32_t a, uint8_t v) { (void)m; ram[a & 0xffffu] = v; }
static void m68k_wr16(M68kMachine *m, uint32_t a, uint16_t v) { m68k_wr8(m, a, (uint8_t)(v >> 8)); m68k_wr8(m, a + 1u, (uint8_t)v); }
#include "../targets/m68k/runtime/m68k_interp.h"

/* Effective addresses, a bit each: Dn An (An) (An)+ -(An) d16 d8+Xn abs.W abs.L d16(PC) d8(PC,Xn) #imm */
enum { DN = 1, AN = 2, IND = 4, POST = 8, PRE = 16, DISP = 32, INDEX = 64, ABSW = 128, ABSL = 256, PCD = 512, PCX = 1024, IMM = 2048 };
enum { ALL = 4095, DATA = ALL - AN, MEM_ALT = IND | POST | PRE | DISP | INDEX | ABSW | ABSL, DATA_ALT = DN | MEM_ALT,
       ALT = AN | DATA_ALT, CTL = IND | DISP | INDEX | ABSW | ABSL | PCD | PCX };
typedef struct { uint16_t mask, value, ea; } Row;   /* ea 0: the mask says it all */
#define SIZES(mask, value, ea) {mask, value, ea}, {mask, (value) | 0x40, ea}, {mask, (value) | 0x80, ea}
static const Row rows[] = {
    SIZES(0xffc0, 0x0000, DATA_ALT), SIZES(0xffc0, 0x0200, DATA_ALT), SIZES(0xffc0, 0x0400, DATA_ALT),   /* ORI ANDI SUBI */
    SIZES(0xffc0, 0x0600, DATA_ALT), SIZES(0xffc0, 0x0a00, DATA_ALT), SIZES(0xffc0, 0x0c00, DATA_ALT),   /* ADDI EORI CMPI */
    {0xffff, 0x003c, 0}, {0xffff, 0x007c, 0}, {0xffff, 0x023c, 0}, {0xffff, 0x027c, 0}, {0xffff, 0x0a3c, 0}, {0xffff, 0x0a7c, 0},
    {0xffc0, 0x0800, DATA - IMM}, {0xffc0, 0x0840, DATA_ALT}, {0xffc0, 0x0880, DATA_ALT}, {0xffc0, 0x08c0, DATA_ALT},   /* BTST BCHG BCLR BSET #n */
    {0xf1c0, 0x0100, DATA}, {0xf1c0, 0x0140, DATA_ALT}, {0xf1c0, 0x0180, DATA_ALT}, {0xf1c0, 0x01c0, DATA_ALT},   /* with Dn */
    {0xf138, 0x0108, 0},                                                    /* MOVEP */
    {0xffc0, 0x40c0, DATA_ALT}, {0xffc0, 0x44c0, DATA}, {0xffc0, 0x46c0, DATA},   /* MOVE SR/CCR */
    SIZES(0xffc0, 0x4000, DATA_ALT), SIZES(0xffc0, 0x4200, DATA_ALT), SIZES(0xffc0, 0x4400, DATA_ALT),   /* NEGX CLR NEG */
    SIZES(0xffc0, 0x4600, DATA_ALT), SIZES(0xffc0, 0x4a00, DATA_ALT),       /* NOT TST */
    {0xffc0, 0x4800, DATA_ALT}, {0xffc0, 0x4ac0, DATA_ALT},                 /* NBCD TAS */
    {0xfff8, 0x4840, 0}, {0xffc0, 0x4840, CTL}, {0xfff8, 0x4880, 0}, {0xfff8, 0x48c0, 0},   /* SWAP PEA EXT */
    {0xffc0, 0x4880, IND | PRE | DISP | INDEX | ABSW | ABSL}, {0xffc0, 0x48c0, IND | PRE | DISP | INDEX | ABSW | ABSL},
    {0xffc0, 0x4c80, CTL | POST}, {0xffc0, 0x4cc0, CTL | POST},             /* MOVEM */
    {0xfff0, 0x4e40, 0}, {0xfff8, 0x4e50, 0}, {0xfff8, 0x4e58, 0}, {0xfff0, 0x4e60, 0},     /* TRAP LINK UNLK USP */
    {0xffff, 0x4e70, 0}, {0xffff, 0x4e71, 0}, {0xffff, 0x4e72, 0}, {0xffff, 0x4e73, 0}, {0xffff, 0x4e75, 0},
    {0xffff, 0x4e76, 0}, {0xffff, 0x4e77, 0},
    {0xffc0, 0x4e80, CTL}, {0xffc0, 0x4ec0, CTL}, {0xf1c0, 0x4180, DATA}, {0xf1c0, 0x41c0, CTL},   /* JSR JMP CHK LEA */
    {0xf0f8, 0x50c8, 0}, {0xf0c0, 0x50c0, DATA_ALT},                        /* DBcc Scc */
    {0xf0c0, 0x5000, DATA_ALT}, {0xf0c0, 0x5040, ALT}, {0xf0c0, 0x5080, ALT},   /* ADDQ SUBQ */
    {0xf000, 0x6000, 0}, {0xf100, 0x7000, 0},                               /* Bcc MOVEQ */
    SIZES(0xf1c0, 0x8000, DATA), {0xf1c0, 0x80c0, DATA}, {0xf1c0, 0x81c0, DATA},   /* OR DIVU DIVS */
    {0xf1f0, 0x8100, 0}, SIZES(0xf1c0, 0x8100, MEM_ALT),                    /* SBCD OR */
    {0xf1c0, 0x9000, ALL - AN}, {0xf1c0, 0x9040, ALL}, {0xf1c0, 0x9080, ALL}, {0xf0c0, 0x90c0, ALL},   /* SUB SUBA */
    SIZES(0xf1f0, 0x9100, 0), SIZES(0xf1c0, 0x9100, MEM_ALT),               /* SUBX SUB */
    {0xf1c0, 0xb000, ALL - AN}, {0xf1c0, 0xb040, ALL}, {0xf1c0, 0xb080, ALL}, {0xf0c0, 0xb0c0, ALL},   /* CMP CMPA */
    SIZES(0xf1f8, 0xb108, 0), SIZES(0xf1c0, 0xb100, DATA_ALT),              /* CMPM EOR */
    SIZES(0xf1c0, 0xc000, DATA), {0xf1c0, 0xc0c0, DATA}, {0xf1c0, 0xc1c0, DATA},   /* AND MULU MULS */
    {0xf1f0, 0xc100, 0}, {0xf1f8, 0xc140, 0}, {0xf1f8, 0xc148, 0}, {0xf1f8, 0xc188, 0},   /* ABCD EXG */
    SIZES(0xf1c0, 0xc100, MEM_ALT),
    {0xf1c0, 0xd000, ALL - AN}, {0xf1c0, 0xd040, ALL}, {0xf1c0, 0xd080, ALL}, {0xf0c0, 0xd0c0, ALL},   /* ADD ADDA */
    SIZES(0xf1f0, 0xd100, 0), SIZES(0xf1c0, 0xd100, MEM_ALT),               /* ADDX ADD */
    SIZES(0xf0c0, 0xe000, 0), {0xf8c0, 0xe0c0, MEM_ALT},                    /* shifts */
};

static unsigned ea_bit(unsigned mode, unsigned reg) { return mode < 7u ? 1u << mode : reg < 5u ? 1u << (7u + reg) : 0u; }
static int documented(uint16_t op) {
    const unsigned top = op >> 12;
    if (top >= 1u && top <= 3u) {                        /* MOVE, MOVEA: two addresses */
        const unsigned src = ea_bit(op >> 3 & 7u, op & 7u), dst = ea_bit(op >> 6 & 7u, op >> 9 & 7u);
        return (src & (top == 1u ? ALL - AN : ALL)) && (dst & (top == 1u ? DATA_ALT : ALT));
    }
    for (unsigned i = 0; i < sizeof rows / sizeof *rows; ++i)
        if ((op & rows[i].mask) == rows[i].value && (!rows[i].ea || (ea_bit(op >> 3 & 7u, op & 7u) & rows[i].ea))) return 1;
    return 0;
}

static M68kMachine cpu;
static int failures;
#define CHECK(name, got, want) do { \
    const unsigned long g_ = (got), w_ = (want); \
    if (g_ != w_) { if (failures < 40) printf("%04x %s: %lx, expected %lx\n", op, name, g_, w_); ++failures; } } while (0)

enum { AT = 0x1000, STACK = 0x8000 };
static void vector(unsigned n, uint32_t to) { m68k_wr16(&cpu, 4u * n, 0); m68k_wr16(&cpu, 4u * n + 2u, (uint16_t)to); }
static void step(uint16_t op, uint16_t sr) {
    memset(ram, 0, sizeof ram);
    memset(&cpu, 0, sizeof cpu);
    for (unsigned n = 2; n < 64; ++n) vector(n, 0x3000u);
    vector(4, 0x2000u); vector(10, 0x2100u); vector(11, 0x2200u);
    m68k_wr16(&cpu, AT, op);
    for (unsigned i = 0; i < 8; ++i) cpu.d[i] = i, cpu.a[i] = 0x4000u + 0x100u * i;
    cpu.a[7] = STACK;
    cpu.usp = 0x7000u;
    cpu.sr = sr;
    cpu.pc = AT;
    cpu.slice_limit = 1000000u;
    m68k_step_interp(&cpu);
}

int main(void) {
    unsigned illegal = 0;
    for (unsigned i = 0; i < 65536u; ++i) {
        const uint16_t op = (uint16_t)i;
        const unsigned want = op >> 12 == 10u ? 0x2100u : op >> 12 == 15u ? 0x2200u : 0x2000u;
        CHECK("legal", !!m68k_legal(op), !!documented(op));
        step(op, 0x2715u);
        CHECK("fault", cpu.fault, 0);
        if (documented(op)) { CHECK("no exception", cpu.pc == 0x2000u || cpu.pc == 0x2100u || cpu.pc == 0x2200u, 0); continue; }
        ++illegal;
        CHECK("vector", cpu.pc, want);
        CHECK("stacked sr", m68k_rd16(&cpu, STACK - 6u), 0x2715);
        CHECK("stacked pc", m68k_rd32(&cpu, STACK - 4u), AT);
        CHECK("stack", cpu.a[7], STACK - 6u);
        CHECK("sr", cpu.sr, 0x2715);
        CHECK("time", cpu.cycles, 34);
        CHECK("registers", cpu.d[3] == 3 && cpu.a[3] == 0x4300u && cpu.usp == 0x7000u, 1);
        /* from user mode, tracing: the supervisor stack takes the frame, T goes */
        step(op, 0x8015u);
        CHECK("user sr", cpu.sr, 0x2015);
        CHECK("user stack", cpu.a[7], 0x7000u - 6u);
        CHECK("user usp", cpu.usp, STACK);
        CHECK("user stacked sr", m68k_rd16(&cpu, 0x7000u - 6u), 0x8015);
    }
    if (!failures) printf("m68k illegal: ok, %u opcodes of 65536\n", illegal);
    else printf("%d failures\n", failures);
    return failures != 0;
}
