/* Exercise the generated pages of test_gp32_native.py at their exit points. */
#include "arm920t.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static unsigned loads, stores;
static Arm920tAccess last_load, last_store;

static void observe(void *context, const Arm920tAccess *event)
{
    (void)context;
    if (event->kind == S3C2400_LOAD) {
        ++loads;
        last_load = *event;
    } else if (event->kind == S3C2400_STORE) {
        ++stores;
        last_store = *event;
    }
}

static unsigned no_stable_io(const S3c2400Bus *bus, uint32_t address, uint32_t *value)
{
    (void)bus; (void)address; (void)value;
    return 0;
}

int main(void)
{
    static Arm920t cpu;
    uint8_t ram[0x500] = {0};
    S3c2400Bus bus = {.ram = ram, .ram_size = sizeof ram};
    Arm920tConfig config = {.bus = &bus};
    uint64_t misses = 0;
    unsigned budget = 1;
    Arm920tAot run = {.left = 1, .budget = &budget, .cost = 1, .interpreted = &misses};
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
    CHECK(run.pc == base + 0x86 && budget == 1);

    cpu.irq = true;
    cpu.cpsr &= ~128u;
    CHECK(arm920t_aot_run(&cpu, &run) == ARM920T_EXCEPTION);
    CHECK(cpu.r[15] == 0x18 && cpu.r[14] == base + 0x8c && (cpu.cpsr & 63) == 18);
    /* The literal is live data, even when the instruction is unchanged. */
    config.access = observe;
    arm920t_reset(&cpu, config, false);
    cpu.cpsr |= 32;
    const uint32_t status = cpu.cpsr;
    ram[0x116] = 2;
    ram[0x117] = 0x4f;
    ram[0x123] = 0x80;
    for (unsigned i = 1; i <= 2; ++i) {
        ram[0x120] = i;
        cpu.r[15] = base + 0x116;
        CHECK(arm920t_aot_run(&cpu, &run) == ARM920T_INSTRUCTION);
        CHECK(loads == i && last_load.virtual_address == base + 0x120 && last_load.width == 4);
        CHECK(cpu.r[7] == 0x80000000u + i && cpu.r[15] == base + 0x118 && cpu.cpsr == status);
    }

    /* Keep the instruction mapped but remove the literal. Stop before the next slot. */
    bus.ram_size = 0x120;
    cpu.r[15] = base + 0x116;
    run.left = budget = 2;
    CHECK(arm920t_aot_run(&cpu, &run) == ARM920T_EXCEPTION);
    CHECK(cpu.r[15] == 0x10 && cpu.r[14] == base + 0x11e && (cpu.cpsr & 63) == 0x17);
    CHECK(cpu.spsr[4] == status && cpu.far == base + 0x120 && cpu.dfsr == 8);
    CHECK(cpu.r[7] == 0x80000002u && loads == 2 && misses == 2);
    CHECK(run.pc == base + 0x116 && budget == 2 && run.left == 2);

    /* Exercise the largest SP-relative displacement at the end of RAM. */
    bus.ram_size = sizeof ram;
    ram[0x128] = ram[0x12c] = 0xff;
    ram[0x129] = 0x97;
    ram[0x12d] = 0x9e;
    arm920t_reset(&cpu, config, false);
    cpu.cpsr |= 32;
    cpu.r[13] = base + 0x100;
    cpu.r[7] = 0x89abcdefu;
    cpu.r[15] = base + 0x128;
    run.left = budget = 1;
    CHECK(arm920t_aot_run(&cpu, &run) == ARM920T_INSTRUCTION);
    CHECK(stores == 1 && last_store.virtual_address == base + 0x4fc && last_store.width == 4);
    CHECK(last_store.value == cpu.r[7] && cpu.r[15] == base + 0x12a);
    CHECK(cpu.r[13] == base + 0x100 && cpu.cpsr == status);
    cpu.r[15] = base + 0x12c;
    CHECK(arm920t_aot_run(&cpu, &run) == ARM920T_INSTRUCTION);
    CHECK(loads == 3 && last_load.virtual_address == base + 0x4fc && last_load.width == 4);
    CHECK(cpu.r[6] == 0x89abcdefu && cpu.r[15] == base + 0x12e);
    CHECK(cpu.r[13] == base + 0x100 && cpu.cpsr == status && misses == 2);

    /* A failed store must not touch the backing bytes or report a completed access. */
    bus.ram_size = 0x4fc;
    for (unsigned at = 0x128; at <= 0x12c; at += 4) {
        arm920t_reset(&cpu, config, false);
        cpu.cpsr |= 32;
        cpu.r[13] = base + 0x100;
        cpu.r[15] = base + at;
        cpu.r[6] = 42;
        run.left = budget = 2;
        CHECK(arm920t_aot_run(&cpu, &run) == ARM920T_EXCEPTION);
        CHECK(cpu.r[15] == 0x10 && cpu.r[14] == base + at + 8 && (cpu.cpsr & 63) == 0x17);
        CHECK(cpu.spsr[4] == status && cpu.far == base + 0x4fc && cpu.dfsr == 8);
        CHECK(cpu.r[6] == 42 && loads == 3 && stores == 1 && misses == 2);
        CHECK(ram[0x4fc] == 0xef && ram[0x4fd] == 0xcd && ram[0x4fe] == 0xab && ram[0x4ff] == 0x89);
        CHECK(run.pc == base + at && budget == 2 && run.left == 2);
    }
    /* Unaligned word stores align down, loads rotate, and CP15.A faults both. */
    bus.ram_size = sizeof ram;
    ram[0x136] = 0xef;
    ram[0x137] = 0x67;
    ram[0x13a] = 0xee;
    ram[0x13b] = 0x6f;
    for (unsigned strict = 0; strict <= 1; ++strict) {
        for (unsigned at = 0x136; at <= 0x13a; at += 4) {
            arm920t_reset(&cpu, config, false);
            cpu.cpsr |= 32;
            if (strict) cpu.control |= 2;
            cpu.r[5] = base + 0x381;
            cpu.r[7] = strict ? 0 : 0x12345678;
            cpu.r[6] = 42;
            cpu.r[15] = base + at;
            run.left = budget = strict ? 2 : 1;
            if (strict) {
                CHECK(arm920t_aot_run(&cpu, &run) == ARM920T_EXCEPTION);
                CHECK(cpu.far == base + 0x3fd && cpu.dfsr == 1 && cpu.r[6] == 42);
                CHECK(cpu.r[15] == 0x10 && cpu.r[14] == base + at + 8 && cpu.spsr[4] == status);
                CHECK(run.pc == base + at && budget == 2 && run.left == 2);
            } else {
                CHECK(arm920t_aot_run(&cpu, &run) == ARM920T_INSTRUCTION);
                CHECK(cpu.r[15] == base + at + 2 && cpu.cpsr == status);
                if (at == 0x13a) CHECK(cpu.r[6] == 0x78123456);
            }
            CHECK(cpu.r[5] == base + 0x381 && misses == 2);
            CHECK(stores == 2 && loads == (strict || at == 0x13a ? 4 : 3));
            CHECK(ram[0x3fc] == 0x78 && ram[0x3fd] == 0x56 && ram[0x3fe] == 0x34 && ram[0x3ff] == 0x12);
        }
    }
    /* Compare each interior exit against single steps, including a patch
       which consumes the carry left by CMP (ADCS r0, r0). */
    config.access = NULL;
    bus.ram_size = sizeof ram;
    for (unsigned count = 1; count <= 4; ++count) {
        for (unsigned patch = 0; patch <= 1; ++patch) {
            static Arm920t ref;
            const uint8_t bytes[] = {0xff, 0x20, 1, 0x30, 0, 0x28, 1, 0x38};
            for (unsigned i = 0; i < sizeof bytes; ++i) ram[0x144 + i] = bytes[i];
            if (patch) { ram[0x14a] = 0x40; ram[0x14b] = 0x41; }
            arm920t_reset(&cpu, config, false);
            cpu.cpsr |= 32;
            cpu.r[15] = base + 0x144;
            ref = cpu;
            for (unsigned i = 0; i < count; ++i)
                CHECK(arm920t_step(&ref) == ARM920T_INSTRUCTION);
            run.left = budget = count;
            misses = 0;
            CHECK(arm920t_aot_run(&cpu, &run) == ARM920T_INSTRUCTION);
            CHECK(cpu.r[0] == ref.r[0] && cpu.cpsr == ref.cpsr && cpu.r[15] == ref.r[15]);
            CHECK(budget == 1 && run.left == 1);
            CHECK(misses == (patch && count == 4));
        }
    }
    const uint32_t poll[] = {0xe5910000, 0xe3500000, 0x0afffffc};
    memcpy(ram + 0x14c, poll, sizeof poll);
    config.access = NULL;
    arm920t_reset(&cpu, config, false);
    cpu.r[15] = base + 0x14c;
    cpu.r[1] = base + 0x400;
    run.left = budget = 120;
    run.stable_read = no_stable_io;
    misses = 0;
    CHECK(arm920t_aot_run(&cpu, &run) == ARM920T_INSTRUCTION);
    CHECK(!misses && !cpu.r[0]);
#ifdef M0_ARM_EVENT_WAIT
    CHECK(!budget && run.left > 100);
#else
    CHECK(budget == 1 && run.left == 1);
#endif
    return 0;
}
