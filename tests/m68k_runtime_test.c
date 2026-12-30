/* The shared 68000 runtime on a machine of its own: flat memory, one device
 * byte that ends the slice, no Mega Drive header.  The same program runs
 * interpreted, then through the accesses recompiled code uses. */
#include "../targets/m68k/runtime/m68k_cpu.h"
#include <stdio.h>
#include <string.h>

typedef M68kCpu M68kMachine;
static uint8_t ram[0x10000];
static unsigned device_writes, odd_word_reads;
static uint32_t write_addr[4];
static unsigned write_count, reads_before_write;

static uint8_t m68k_rd8(M68kMachine *m, uint32_t a) { (void)m; return ram[a & 0xffffu]; }
static uint16_t m68k_rd16(M68kMachine *m, uint32_t a) {
    if (a & 1u) ++odd_word_reads;
    if (!write_count && (a == 0x6000 || a == 0x6002)) ++reads_before_write;
    return (uint16_t)(m68k_rd8(m, a) << 8 | m68k_rd8(m, a + 1u));
}
static void m68k_wr8(M68kMachine *m, uint32_t a, uint8_t v) {
    if ((a & 0xffffffu) == 0xff0000u) { ++device_writes; m->slice_limit = 0; return; }
    ram[a & 0xffffu] = v;
}
static void m68k_wr16(M68kMachine *m, uint32_t a, uint16_t v) {
    if (write_count < 4) write_addr[write_count] = a;
    ++write_count;
    m68k_wr8(m, a, (uint8_t)(v >> 8));
    m68k_wr8(m, a + 1u, (uint8_t)v);
}
#include "../targets/m68k/runtime/m68k_interp.h"
#include "../targets/m68k/runtime/m68k_native.h"

static M68kMachine cpu;
static int failures;
#define CHECK(name, got, want) do { \
    const unsigned long g_ = (got), w_ = (want); \
    if (g_ != w_) { printf("%s: %lu, expected %lu\n", name, g_, w_); ++failures; } } while (0)

static void boot(const uint16_t *code, unsigned words) {
    memset(&cpu, 0, sizeof cpu);
    for (unsigned i = 0; i < words; ++i) m68k_wr16(&cpu, 0x1000u + 2u * i, code[i]);
    cpu.pc = 0x1000u;
    cpu.a[7] = 0x8000u;
    cpu.sr = 0x2000u;
    cpu.slice_limit = 1000000u;
}
static void device_region(M68kMachine *m) {
    uint32_t fc_ = m->frame_cycles, st_ = fc_, lim_ = m->slice_limit;
    fc_ += 12u;
    CHECK("region over before", M68K_OVER, 0);
    PUSH32(0x12345678u);
    CHECK("region read", RD32(0x7ffcu), 0x12345678u);
    CHECK("region pop", POP32(), 0x12345678u);
    WR8(0xff0000u, 1u);
    CHECK("region over after", M68K_OVER, 1);
    CHECK("region clock", m->cycles, 12);
    M68K_FLUSH();
}

/* Constant shift counts (an immediate in compiled code) take a closed form: the same as the loop of a count that is
 * only known at run time. */
#define SHIFT_ONE(type, left, count, size) do { \
    volatile unsigned n_ = (count); \
    uint16_t a_ = (uint16_t)(k & 31u), b_ = a_; \
    const uint32_t x_ = m68k_shift_sr(&a_, type, left, v, count, size), y_ = m68k_shift_sr(&b_, type, left, v, n_, size); \
    wrong += x_ != y_ || a_ != b_; } while (0)
#define SHIFT_COUNTS(type, left, size) \
    SHIFT_ONE(type, left, 1, size); SHIFT_ONE(type, left, 2, size); SHIFT_ONE(type, left, 3, size); SHIFT_ONE(type, left, 4, size); \
    SHIFT_ONE(type, left, 5, size); SHIFT_ONE(type, left, 6, size); SHIFT_ONE(type, left, 7, size); SHIFT_ONE(type, left, 8, size)
#define SHIFT_SIZES(type) \
    SHIFT_COUNTS(type, 0, 1); SHIFT_COUNTS(type, 0, 2); SHIFT_COUNTS(type, 0, 4); \
    SHIFT_COUNTS(type, 1, 1); SHIFT_COUNTS(type, 1, 2); SHIFT_COUNTS(type, 1, 4)
static unsigned constant_shifts(void) {
    unsigned wrong = 0;
    uint32_t v = 0;
    for (unsigned k = 0; k < 20000u; ++k) {
        v = k < 512u ? k * 0x01010101u ^ (k >> 8) * 0x80000000u : v * 0x9e3779b9u + 0x7f4a7c15u;
        SHIFT_SIZES(0); SHIFT_SIZES(1); SHIFT_SIZES(3);
    }
    return wrong;
}

/* Motorola MC68000UM, sections 6 and 8. The platform has already
 * accepted the interrupt. Use literal vector offsets and inspect the
 * frame as bytes before RTE can hide a matching push/pop error. */
static void check_autovectors(void) {
    static const uint16_t vectors[] = {0x64, 0x68, 0x6c, 0x70, 0x74, 0x78, 0x7c};
    static const uint16_t rte[] = {0x4e73};
    for (unsigned i = 0; i < 7; ++i) {
        m68k_wr16(&cpu, vectors[i], (uint16_t)(0x10 + i));
        m68k_wr16(&cpu, vectors[i] + 2, 0x1000);
    }
    for (unsigned supervisor = 0; supervisor <= 1; ++supervisor) {
        for (unsigned level = 1; level <= 7; ++level) {
            boot(rte, 1);
            const uint16_t saved = (supervisor ? 0xa015u : 0x8015u) | ((level - 1) << 8);
            cpu.sr = saved;
            cpu.pc = 0x345678;
            cpu.a[7] = supervisor ? 0x8000 : 0x6000;
            cpu.usp = supervisor ? 0x6000 : 0x8000;
            memset(ram + 0x7ffa, 0xcc, 6);
            m68k_interrupt(&cpu, level);
            CHECK("IRQ vector", cpu.pc, ((0xfu + level) << 16) | 0x1000u);
            CHECK("IRQ live SR", cpu.sr, 0x2015u | (level << 8));
            CHECK("IRQ SSP", cpu.a[7], 0x7ffa);
            CHECK("IRQ USP", cpu.usp, 0x6000);
            CHECK("IRQ clocks", cpu.cycles, 44);
            const uint8_t frame[] = {(uint8_t)(saved >> 8), 0x15, 0, 0x34, 0x56, 0x78};
            CHECK("IRQ frame", memcmp(ram + 0x7ffa, frame, sizeof frame) == 0, 1);
            m68k_step_interp(&cpu);
            CHECK("RTE PC", cpu.pc, 0x345678);
            CHECK("RTE SR", cpu.sr, saved);
            CHECK("RTE active stack", cpu.a[7], supervisor ? 0x8000 : 0x6000);
            CHECK("RTE other stack", cpu.usp, supervisor ? 0x6000 : 0x8000);
        }
    }
}

int main(void) {
    for (unsigned word = 0; word < 2; ++word) {
        const uint16_t code[] = {word ? 0x6000 : 0x60fd, 0xfffd};
        boot(code, 2);
        m68k_wr32(&cpu, 12, 0x2222);
        m68k_step_interp(&cpu);
        CHECK("BRA vector", cpu.pc, 0x2222);
        CHECK("BRA time", cpu.cycles, 60);
        CHECK("BRA SSP", cpu.a[7], 0x7ff2);
        CHECK("BRA status", m68k_rd16(&cpu, 0x7ff2), (code[0] & 0xffe0u) | 0x16u);
        CHECK("BRA target", m68k_rd32(&cpu, 0x7ff4), 0xfff);
        CHECK("BRA IR", m68k_rd16(&cpu, 0x7ff8), code[0]);
        CHECK("BRA PC", m68k_rd32(&cpu, 0x7ffc), 0x1002);
    }
    for (unsigned word = 0; word < 2; ++word) {
        const uint16_t code[] = {word ? 0x6100 : 0x61fd, 0xfffd};
        boot(code, 2);
        cpu.sr = 0;
        cpu.usp = 0x6000;
        m68k_wr32(&cpu, 12, 0x2222);
        m68k_step_interp(&cpu);
        CHECK("BSR vector", cpu.pc, 0x2222);
        CHECK("BSR time", cpu.cycles, 68);
        CHECK("BSR USP", cpu.usp, 0x7ffc);
        CHECK("BSR return", m68k_rd32(&cpu, 0x7ffc), word ? 0x1004 : 0x1002);
        CHECK("BSR SSP", cpu.a[7], 0x5ff2);
        CHECK("BSR target", m68k_rd32(&cpu, 0x5ff4), 0xfff);
        CHECK("BSR PC", m68k_rd32(&cpu, 0x5ffc), 0xfff);
    }
    for (unsigned taken = 0; taken < 2; ++taken) {
        const uint16_t code[] = {0x56ca, 0xfffd}; /* DBNE D2 */
        boot(code, 2);
        cpu.d[2] = 0x12340002;
        if (taken) cpu.sr |= M68K_Z;
        m68k_wr32(&cpu, 12, 0x2222);
        m68k_step_interp(&cpu);
        CHECK("DBcc counter", cpu.d[2], 0x12340002);
        CHECK("DBcc PC", cpu.pc, taken ? 0x2222 : 0x1004);
        CHECK("DBcc time", cpu.cycles, taken ? 60 : 12);
        CHECK("DBcc SSP", cpu.a[7], taken ? 0x7ff2 : 0x8000);
        if (taken) {
            CHECK("DBcc target", m68k_rd32(&cpu, 0x7ff4), 0xfff);
            CHECK("DBcc stacked PC", m68k_rd32(&cpu, 0x7ffc), 0x1004);
        }
    }
    for (unsigned indirect = 0; indirect < 2; ++indirect) {
        const uint16_t code[] = {indirect ? 0x4ed0 : 0x4ef9, 0x1234, 0x5679};
        boot(code, 3);
        cpu.a[0] = 0x12345679;
        m68k_wr32(&cpu, 12, 0x2222);
        m68k_step_interp(&cpu);
        CHECK("JMP vector", cpu.pc, 0x2222);
        CHECK("JMP time", cpu.cycles, indirect ? 58 : 62);
        CHECK("JMP target", m68k_rd32(&cpu, 0x7ff4), 0x12345679);
        CHECK("JMP stacked PC", m68k_rd32(&cpu, 0x7ffc), 0x1002);
    }
    for (unsigned indirect = 0; indirect < 2; ++indirect) {
        const uint16_t code[] = {indirect ? 0x4e90 : 0x4eb9, 0x1234, 0x5679};
        boot(code, 3);
        cpu.sr = 0;
        cpu.usp = 0x6000;
        cpu.a[0] = 0x12345679;
        m68k_wr32(&cpu, 12, 0x2222);
        m68k_step_interp(&cpu);
        CHECK("JSR vector", cpu.pc, 0x2222);
        CHECK("JSR time", cpu.cycles, indirect ? 58 : 62);
        CHECK("JSR no return push", cpu.usp, 0x8000);
        CHECK("JSR target", m68k_rd32(&cpu, 0x5ff4), 0x12345679);
        CHECK("JSR stacked PC", m68k_rd32(&cpu, 0x5ffc), indirect ? 0x1002 : 0x1006);
    }
    {
        const uint16_t code[] = {0x4e75};
        boot(code, 1);
        cpu.sr = 0;
        cpu.usp = 0x6000;
        m68k_wr32(&cpu, 12, 0x2222);
        m68k_wr32(&cpu, 0x8000, 0x12345679);
        m68k_step_interp(&cpu);
        CHECK("RTS vector", cpu.pc, 0x2222);
        CHECK("RTS time", cpu.cycles, 66);
        CHECK("RTS popped user stack", cpu.usp, 0x8004);
        CHECK("RTS target", m68k_rd32(&cpu, 0x5ff4), 0x12345679);
        CHECK("RTS stacked PC", m68k_rd32(&cpu, 0x5ffc), 0x1002);
    }
    {
        const uint16_t code[] = {0x4e77};
        boot(code, 1);
        cpu.sr = 0x0310;
        cpu.usp = 0x6000;
        m68k_wr32(&cpu, 12, 0x2222);
        m68k_wr16(&cpu, 0x8000, 0xffe5);
        m68k_wr32(&cpu, 0x8002, 0x12345679);
        m68k_step_interp(&cpu);
        CHECK("RTR vector", cpu.pc, 0x2222);
        CHECK("RTR time", cpu.cycles, 70);
        CHECK("RTR popped user stack", cpu.usp, 0x8006);
        CHECK("RTR target", m68k_rd32(&cpu, 0x5ff4), 0x12345679);
        CHECK("RTR stacked restored CCR", m68k_rd16(&cpu, 0x5ffa), 0x0305);
        CHECK("RTR stacked PC", m68k_rd32(&cpu, 0x5ffc), 0x1002);
    }
    for (unsigned supervisor = 0; supervisor < 2; ++supervisor) {
        const uint16_t code[] = {0x4e73};
        const uint16_t restored = (uint16_t)(0x8315 | (supervisor ? M68K_S : 0));
        boot(code, 1);
        cpu.usp = 0x6000;
        m68k_wr32(&cpu, 12, 0x2222);
        m68k_wr16(&cpu, 0x8000, restored);
        m68k_wr32(&cpu, 0x8002, 0x12345679);
        m68k_step_interp(&cpu);
        CHECK("RTE vector", cpu.pc, 0x2222);
        CHECK("RTE time", cpu.cycles, 70);
        CHECK("RTE user stack", cpu.usp, 0x6000);
        CHECK("RTE supervisor stack", cpu.a[7], 0x7ff8);
        CHECK("RTE fetch status", m68k_rd16(&cpu, 0x7ff8), supervisor ? 0x4e76 : 0x4e72);
        CHECK("RTE target", m68k_rd32(&cpu, 0x7ffa), 0x12345679);
        CHECK("RTE stacked SR", m68k_rd16(&cpu, 0x8000), restored);
        CHECK("RTE stacked PC", m68k_rd32(&cpu, 0x8002), 0x1002);
    }
    static const uint16_t operand_postinc[] = {0x4a58, 0x4a98, 0x4658, 0x4698, 0x4458, 0x4498, 0x4058, 0x4098, 0x4258, 0x4298,
                                               0xd058, 0xd098, 0xd158, 0xd198, 0x9058, 0x9098, 0x9158, 0x9198, 0x5158, 0x5198,
                                               0x8058, 0x8198, 0xc058, 0xc198, 0xb098, 0xb158, 0xe0d8, 0xe7d8,
                                               0x90d8, 0x91d8, 0xb0d8, 0xb1d8, 0xd0d8, 0xd1d8, 0x80d8, 0x81d8, 0xc0d8, 0xc1d8};
    for (unsigned i = 0; i < sizeof operand_postinc / sizeof *operand_postinc; ++i) {
        const uint16_t *code = &operand_postinc[i];
        const int lng = (*code & 0xc0u) == 0x80u || *code == 0x91d8 || *code == 0xb1d8 || *code == 0xd1d8;
        boot(code, 1);
        /* Exercise NEGX with both values of X and sticky Z. */
        const uint16_t sr = *code == 0x4098 ? 0x200b : 0x201f;
        cpu.sr = sr;
        cpu.a[0] = 0x12345679;
        m68k_wr32(&cpu, 12, 0x2222);
        ram[0x5679] = 0xa5;
        write_count = odd_word_reads = 0;
        m68k_step_interp(&cpu);
        CHECK("Operand no operand read", odd_word_reads, 0);
        CHECK("Operand frame writes only", write_count, 7);
        CHECK("Operand unchanged operand", ram[0x5679], 0xa5);
        CHECK("Operand vector", cpu.pc, 0x2222);
        CHECK("Operand time", cpu.cycles, 58);
        CHECK("Operand postincrement", cpu.a[0], lng ? 0x12345679 : 0x1234567b);
        CHECK("Operand status", m68k_rd16(&cpu, 0x7ff2), (*code & 0xffe0u) | 0x15u);
        CHECK("Operand address", m68k_rd32(&cpu, 0x7ff4), 0x12345679);
        CHECK("Operand stacked SR", m68k_rd16(&cpu, 0x7ffa), sr);
        CHECK("Operand stacked PC", m68k_rd32(&cpu, 0x7ffc), 0x1002);
    }
    {
        const uint16_t code[] = {0xd0ba, 1}; /* ADD.L (1,PC),D0 */
        boot(code, 2);
        cpu.sr = 0x201f;
        cpu.d[0] = 123;
        m68k_wr32(&cpu, 12, 0x2222);
        m68k_step_interp(&cpu);
        CHECK("ADD unchanged D0", cpu.d[0], 123);
        CHECK("ADD program read", m68k_rd16(&cpu, 0x7ff2), 0xd0b6);
        CHECK("ADD address", m68k_rd32(&cpu, 0x7ff4), 0x1003);
        CHECK("ADD stacked PC", m68k_rd32(&cpu, 0x7ffc), 0x1002);
        CHECK("ADD time", cpu.cycles, 62);
    }
    /* Sweep every odd address in the upper half of RAM, away from code and stack. */
    for (uint32_t addr = 0x8001; addr <= 0xffff; addr += 2) {
        const uint16_t code[] = {0x0490, 0, 2}; /* SUBI.L #2,(A0) */
        boot(code, 3);
        cpu.a[0] = addr;
        m68k_wr32(&cpu, 12, 0x2222);
        write_count = odd_word_reads = 0;
        m68k_step_interp(&cpu);
        CHECK("SUBI vector", cpu.pc, 0x2222);
        CHECK("SUBI no operand read", odd_word_reads, 0);
        CHECK("SUBI frame writes only", write_count, 7);
        CHECK("SUBI address", m68k_rd32(&cpu, 0x7ff4), addr);
        CHECK("SUBI stacked PC", m68k_rd32(&cpu, 0x7ffc), 0x1006);
        CHECK("SUBI time", cpu.cycles, 66);
        if (failures) break;
    }
    {
        const uint16_t code[] = {0x3100, 0x4e71}; /* MOVE.W D0,-(A0) */
        boot(code, 2);
        cpu.a[0] = 0x4003;
        cpu.d[0] = 0x8000;
        m68k_wr32(&cpu, 12, 0x2222);
        write_count = 0;
        m68k_step_interp(&cpu);
        CHECK("MOVE fault frame only", write_count, 7);
        CHECK("MOVE predecrement", cpu.a[0], 0x4001);
        CHECK("MOVE write status", m68k_rd16(&cpu, 0x7ff2), 0x4e65);
        CHECK("MOVE prefetched IR", m68k_rd16(&cpu, 0x7ff8), 0x4e71);
        CHECK("MOVE flags", m68k_rd16(&cpu, 0x7ffa), 0x2008);
        CHECK("MOVE time", cpu.cycles, 62);
    }
    {
        const uint16_t code[] = {0xd388}; /* ADDX.L -(A0),-(A1) */
        boot(code, 1);
        cpu.a[0] = 0x4004;
        cpu.a[1] = 0x5005;
        m68k_wr32(&cpu, 12, 0x2222);
        odd_word_reads = 0;
        m68k_step_interp(&cpu);
        CHECK("ADDX no odd read", odd_word_reads, 0);
        CHECK("ADDX source completed", cpu.a[0], 0x4000);
        CHECK("ADDX destination pending", cpu.a[1], 0x5005);
        CHECK("ADDX first failed word", m68k_rd32(&cpu, 0x7ff4), 0x5003);
        CHECK("ADDX time", cpu.cycles, 68);
    }
    static const uint16_t sum[] = {
        0x7009,                 /* moveq #9,d0       4 */
        0x7200,                 /* moveq #0,d1       4 */
        0xd240,                 /* add.w d0,d1       4 */
        0x51c8, 0xfffc,         /* dbra d0,*-2      10, 14 when it ends */
        0xc2fc, 0x0003,         /* mulu #3,d1       42 + 2 * bits */
        0x4e41,                 /* trap #1          34 */
    };
    boot(sum, sizeof sum / sizeof *sum);
    m68k_wr16(&cpu, 33u * 4u + 2u, 0x2000u);
    write_count = 0;
    for (unsigned i = 0; i < 24u; ++i) m68k_step_interp(&cpu);
    CHECK("sum", cpu.d[1], 135);
    CHECK("trap writes", write_count, 3);
    CHECK("trap PC low", write_addr[0], 0x7ffe);
    CHECK("trap SR", write_addr[1], 0x7ffa);
    CHECK("trap PC high", write_addr[2], 0x7ffc);
    CHECK("trap pc", cpu.pc, 0x2000);
    CHECK("return address", m68k_rd32(&cpu, cpu.a[7] + 2u), 0x1010);
    CHECK("time", cpu.cycles, 8 + 10 * 4 + 9 * 10 + 14 + (42 + 2 * 2) + 34);
    CHECK("fault", cpu.fault, 0);

    m68k_wr16(&cpu, 0x6cu, 0);
    m68k_wr16(&cpu, 0x6eu, 0x3000u);        /* level 3 autovector */
    const uint32_t before = cpu.cycles;
    m68k_interrupt(&cpu, 3);
    CHECK("interrupt pc", cpu.pc, 0x3000);
    CHECK("interrupt mask", cpu.sr >> 8 & 7u, 3);
    CHECK("interrupt time", cpu.cycles - before, 44);

    boot(sum, 0);
    device_region(&cpu);
    CHECK("device", device_writes, 1);
    static const uint16_t moves[] = {0x2108, 0x22c0}; /* move.l a0,-(a0); move.l d0,(a1)+ */
    boot(moves, 2);
    cpu.a[0] = 0x12344004;
    cpu.a[1] = 0x5000;
    cpu.d[0] = 0x56789abc;
    write_count = 0;
    m68k_step_interp(&cpu);
    CHECK("predecrement writes", write_count, 2);
    CHECK("low first", write_addr[0], 0x12344002);
    CHECK("high second", write_addr[1], 0x12344000);
    CHECK("source before decrement", m68k_rd32(&cpu, 0x4000), 0x12344004);
    CHECK("decrement once", cpu.a[0], 0x12344000);
    write_count = 0;
    m68k_step_interp(&cpu);
    CHECK("postincrement writes", write_count, 2);
    CHECK("high first", write_addr[0], 0x5000);
    CHECK("low second", write_addr[1], 0x5002);
    static const uint16_t movem[] = {0x48e0, 0x8080, 0x48d1, 0x0101}; /* D0/A0 to -(A0), then (A1) */
    boot(movem, 4);
    cpu.a[0] = 0x12344008;
    cpu.a[1] = 0x5000;
    cpu.d[0] = 0x56789abc;
    write_count = 0;
    m68k_step_interp(&cpu);
    CHECK("MOVEM predecrement writes", write_count, 4);
    for (unsigned i = 0; i < 4; ++i) CHECK("MOVEM descending", write_addr[i], 0x12344006u - 2u * i);
    CHECK("MOVEM original base", m68k_rd32(&cpu, 0x4004), 0x12344008);
    CHECK("MOVEM data", m68k_rd32(&cpu, 0x4000), cpu.d[0]);
    CHECK("MOVEM final base", cpu.a[0], 0x12344000);
    write_count = 0;
    m68k_step_interp(&cpu);
    CHECK("MOVEM indirect writes", write_count, 4);
    for (unsigned i = 0; i < 4; ++i) CHECK("MOVEM ascending", write_addr[i], 0x5000u + 2u * i);
    static const uint16_t clear[] = {0x4298, 0x4280}; /* clr.l (a0)+; clr.l d0 */
    boot(clear, 2);
    cpu.a[0] = 0x6000;
    cpu.d[0] = 0x12345678;
    cpu.sr = 0x201f;
    m68k_wr32(&cpu, 0x6000, cpu.d[0]);
    write_count = reads_before_write = 0;
    m68k_step_interp(&cpu);
    CHECK("CLR reads before write", reads_before_write, 2);
    CHECK("CLR writes", write_count, 2);
    CHECK("CLR low first", write_addr[0], 0x6002);
    CHECK("CLR high second", write_addr[1], 0x6000);
    CHECK("CLR memory", m68k_rd32(&cpu, 0x6000), 0);
    CHECK("CLR increment once", cpu.a[0], 0x6004);
    CHECK("CLR flags", cpu.sr, 0x2014);
    write_count = 0;
    m68k_step_interp(&cpu);
    CHECK("CLR register", cpu.d[0], 0);
    CHECK("CLR register writes", write_count, 0);
    static const struct {
        uint16_t op, sr, expected_sr;
        uint32_t input, result;
    } unary[] = {
        {0x4498, 0x2000, 0x201b, 0x80000000u, 0x80000000u}, /* NEG overflow */
        {0x4098, 0x2014, 0x2015, 0xffffffffu, 0},           /* NEGX retains Z */
        {0x4098, 0x2010, 0x2011, 0xffffffffu, 0},           /* NEGX leaves Z clear */
        {0x4698, 0x2017, 0x2018, 0x12345678, 0xedcba987u}, /* NOT preserves X */
    };
    for (unsigned i = 0; i < sizeof unary / sizeof *unary; ++i) {
        boot(&unary[i].op, 1);
        cpu.a[0] = 0x6000;
        cpu.sr = unary[i].sr;
        m68k_wr32(&cpu, 0x6000, unary[i].input);
        write_count = reads_before_write = 0;
        m68k_step_interp(&cpu);
        CHECK("unary reads before write", reads_before_write, 2);
        CHECK("unary writes", write_count, 2);
        CHECK("unary low first", write_addr[0], 0x6002);
        CHECK("unary high second", write_addr[1], 0x6000);
        CHECK("unary result", m68k_rd32(&cpu, 0x6000), unary[i].result);
        CHECK("unary increment once", cpu.a[0], 0x6004);
        CHECK("unary flags", cpu.sr, unary[i].expected_sr);
    }
    static const struct {
        uint16_t op, sr;
        uint32_t dst, src, result;
    } binary[] = {
        {0xd198, 0x2015, 0xffffffffu, 1, 0},                    /* ADD carry */
        {0x9198, 0x2019, 0, 1, 0xffffffffu},                    /* SUB borrow */
        {0xc198, 0x2014, 0x55555555, 0xaaaaaaaau, 0},           /* AND keeps X */
        {0x8198, 0x2018, 0x80000000u, 0x123456, 0x80123456u},   /* OR keeps X */
    };
    for (unsigned i = 0; i < sizeof binary / sizeof *binary; ++i) {
        /* D0,(A0)+ and the reverse direction with the same operands. */
        const uint16_t ops[] = {binary[i].op, (uint16_t)(binary[i].op ^ 0x0100u)};
        boot(ops, 2);
        cpu.a[0] = 0x6000;
        cpu.d[0] = binary[i].src;
        cpu.sr = 0x201f;
        m68k_wr32(&cpu, 0x6000, binary[i].dst);
        m68k_wr32(&cpu, 0x6004, binary[i].src);
        write_count = reads_before_write = 0;
        m68k_step_interp(&cpu);
        CHECK("binary reads before write", reads_before_write, 2);
        CHECK("binary writes", write_count, 2);
        CHECK("binary low first", write_addr[0], 0x6002);
        CHECK("binary high second", write_addr[1], 0x6000);
        CHECK("binary memory result", m68k_rd32(&cpu, 0x6000), binary[i].result);
        CHECK("binary source", cpu.d[0], binary[i].src);
        CHECK("binary increment once", cpu.a[0], 0x6004);
        CHECK("binary flags", cpu.sr, binary[i].sr);
        cpu.d[0] = binary[i].dst;
        write_count = 0;
        m68k_step_interp(&cpu);
        CHECK("binary register result", cpu.d[0], binary[i].result);
        CHECK("binary register writes", write_count, 0);
        CHECK("binary register flags", cpu.sr, binary[i].sr);
    }
    /* Immediate and quick encodings have separate decoders. */
    static const uint16_t immediate[] = {0x0698, 0x0498, 0x0298, 0x0098, 0x5298, 0x5398};
    for (unsigned i = 0; i < sizeof immediate / sizeof *immediate; ++i) {
        const uint16_t code[] = {immediate[i], 0, 1};
        boot(code, 3);
        cpu.a[0] = 0x6000;
        m68k_wr32(&cpu, 0x6000, 2);
        write_count = reads_before_write = 0;
        m68k_step_interp(&cpu);
        CHECK("immediate reads", reads_before_write, 2);
        CHECK("immediate writes", write_count, 2);
        CHECK("immediate low first", write_addr[0], 0x6002);
        CHECK("immediate high second", write_addr[1], 0x6000);
        CHECK("immediate increment", cpu.a[0], 0x6004);
    }
    /* EOR.L and EORI.L with identical operands, first to (A0)+ then to D1. */
    static const uint16_t eor[] = {0xb198, 0xb181};
    static const uint16_t eori[] = {0x0a98, 0x8000, 0x1234, 0x0a81, 0x8000, 0x1234};
    for (unsigned i = 0; i < 2; ++i) {
        boot(i ? eori : eor, i ? 6 : 2);
        cpu.a[0] = 0x6000;
        cpu.d[0] = cpu.d[1] = 0x80001234u;
        cpu.sr = 0x201f;
        m68k_wr32(&cpu, 0x6000, 0x12345678);
        write_count = reads_before_write = 0;
        m68k_step_interp(&cpu);
        CHECK("EOR reads before write", reads_before_write, 2);
        CHECK("EOR writes", write_count, 2);
        CHECK("EOR low first", write_addr[0], 0x6002);
        CHECK("EOR high second", write_addr[1], 0x6000);
        CHECK("EOR memory result", m68k_rd32(&cpu, 0x6000), 0x9234444cu);
        CHECK("EOR increment once", cpu.a[0], 0x6004);
        CHECK("EOR flags", cpu.sr, 0x2018);
        write_count = 0;
        m68k_step_interp(&cpu);
        CHECK("EOR register result", cpu.d[1], 0);
        CHECK("EOR register writes", write_count, 0);
        CHECK("EOR register flags", cpu.sr, 0x2014);
    }
    /* Both operands use -(A0): read the source before the second decrement. */
    static const uint16_t extend[] = {0xd188, 0x9188}; /* ADDX.L, SUBX.L */
    for (unsigned sub = 0; sub < 2; ++sub) {
        boot(&extend[sub], 1);
        cpu.a[0] = 0x6008;
        cpu.sr = 0x2014;
        m68k_wr32(&cpu, 0x6004, 1);
        m68k_wr32(&cpu, 0x6000, sub ? 0 : 0xfffffffeu);
        write_count = reads_before_write = 0;
        m68k_step_interp(&cpu);
        CHECK("extend double decrement", cpu.a[0], 0x6000);
        CHECK("extend destination reads", reads_before_write, 2);
        CHECK("extend writes", write_count, 2);
        CHECK("extend low first", write_addr[0], 0x6002);
        CHECK("extend high second", write_addr[1], 0x6000);
        CHECK("extend source", m68k_rd32(&cpu, 0x6004), 1);
        CHECK("extend result", m68k_rd32(&cpu, 0x6000), sub ? 0xfffffffeu : 0);
        CHECK("extend flags", cpu.sr, sub ? 0x2019 : 0x2015);
    }
    check_autovectors();
    CHECK("constant shifts", constant_shifts(), 0);
    if (!failures) puts("m68k runtime: ok");
    return failures != 0;
}
