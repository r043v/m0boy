/* Exercise the generated pages of test_gp32_native.py at their exit points. */
#include "arm920t.h"
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
    static Arm920t cpu;
    uint8_t ram[256] = {0};
    S3c2400Bus bus = {.ram = ram, .ram_size = sizeof ram};
    Arm920tConfig config = {.bus = &bus};
    uint64_t steps = 0, misses = 0;
    unsigned budget = 1, pending = 0;
    Arm920tAot run = {.steps = &steps, .left = 1, .budget = &budget,
                      .pending = &pending, .cost = 1, .interpreted = &misses};
    const uint32_t base = S3C2400_SDRAM_BASE;
    arm920t_reset(&cpu, config, false);

    /* Changed ARM and Thumb opcodes must execute once at the original PC. */
    cpu.r[15] = base + 0x1c;
    ram[0x1c] = 1;
    ram[0x1e] = 0x80;
    ram[0x1f] = 0xe2; /* ADD r0, r0, #1 */
    CHECK(arm920t_aot_run(&cpu, &run) == ARM920T_INSTRUCTION);
    CHECK(misses == 1 && cpu.r[0] == 1 && cpu.r[15] == base + 0x20);
    cpu.cpsr |= 32;
    cpu.r[15] = base + 0x7c;
    ram[0x7c] = 2;
    ram[0x7d] = 0x30; /* ADDS r0, #2 */
    CHECK(arm920t_aot_run(&cpu, &run) == ARM920T_INSTRUCTION);
    CHECK(misses == 2 && cpu.r[0] == 3 && cpu.r[15] == base + 0x7e);

    /* A matching instruction consumes the last slot and leaves accounting to the caller. */
    cpu.r[15] = base + 0x86;
    ram[0x86] = 1;
    ram[0x87] = 0x20;
    CHECK(arm920t_aot_run(&cpu, &run) == ARM920T_INSTRUCTION);
    CHECK(misses == 2 && cpu.r[0] == 1 && cpu.r[15] == base + 0x88);
    CHECK(run.pc == base + 0x86 && !steps && !pending && budget == 1);

    cpu.irq = true;
    cpu.cpsr &= ~128u;
    CHECK(arm920t_aot_run(&cpu, &run) == ARM920T_EXCEPTION);
    CHECK(cpu.r[15] == 0x18 && cpu.r[14] == base + 0x8c && (cpu.cpsr & 63) == 18);
    return 0;
}
