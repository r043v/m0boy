/* The shared 68000 runtime on a machine of its own: flat memory, one device
 * byte that ends the slice, no Mega Drive header.  The same program runs
 * interpreted, then through the accesses recompiled code uses. */
#include "../targets/m68k/runtime/m68k_cpu.h"
#include <stdio.h>
#include <string.h>

typedef M68kCpu M68kMachine;
static uint8_t ram[0x10000];
static unsigned device_writes;

static uint8_t m68k_rd8(M68kMachine *m, uint32_t a) { (void)m; return ram[a & 0xffffu]; }
static uint16_t m68k_rd16(M68kMachine *m, uint32_t a) { return (uint16_t)(m68k_rd8(m, a) << 8 | m68k_rd8(m, a + 1u)); }
static void m68k_wr8(M68kMachine *m, uint32_t a, uint8_t v) {
    if ((a & 0xffffffu) == 0xff0000u) { ++device_writes; m->slice_limit = 0; return; }
    ram[a & 0xffffu] = v;
}
static void m68k_wr16(M68kMachine *m, uint32_t a, uint16_t v) { m68k_wr8(m, a, (uint8_t)(v >> 8)); m68k_wr8(m, a + 1u, (uint8_t)v); }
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

int main(void) {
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
    for (unsigned i = 0; i < 24u; ++i) m68k_step_interp(&cpu);
    CHECK("sum", cpu.d[1], 135);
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
    if (!failures) puts("m68k runtime: ok");
    return failures != 0;
}
