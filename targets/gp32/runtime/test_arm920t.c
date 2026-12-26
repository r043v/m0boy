#include "arm920t.h"

#include <stdio.h>
#include <stdlib.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "line %d: %s\n", __LINE__, #test); exit(1); \
} } while (0)

typedef struct {
    unsigned events, predicates;
    Arm920tTrace last;
    Arm920tAccess last_access;
    bool force;
} Events;

static void trace(void *context, const Arm920tTrace *event)
{
    Events *events = context;
    ++events->events;
    events->last = *event;
}

static void access(void *context, const Arm920tAccess *event)
{
    Events *events = context;
    events->last_access = *event;
}

static bool predicate(void *context, const Arm920tTrace *event)
{
    Events *events = context;
    ++events->predicates;
    return events->force || event->executed;
}

static void put(uint8_t *data, unsigned offset, unsigned width, uint32_t value)
{
    for (unsigned i = 0; i < width; ++i)
        data[offset + i] = (uint8_t)(value >> (8 * i));
}

static void instruction(Arm920t *cpu)
{
    CHECK(arm920t_step(cpu) == ARM920T_INSTRUCTION);
}

static uint32_t peek(const S3c2400Bus *bus, uint32_t address)
{
    S3c2400Access entry = s3c2400_bus_peek(bus, address, 4);
    CHECK(entry.accepted);
    return entry.value;
}

static void page_permissions_test(void)
{
    static uint8_t ram[0x18000];
    uint8_t rom[4];
    S3c2400Bus bus = {.boot_rom = rom, .boot_rom_size = sizeof rom,
                      .ram = ram, .ram_size = sizeof ram};
    const uint32_t base = S3C2400_SDRAM_BASE;
    put(ram, 0x14000, 4, 0xc02);
    /* AP pairs from low to high: no access, privileged, user RO, user RW. */
    for (unsigned fine = 0; fine <= 1; ++fine) {
        unsigned table = fine ? 0x12000 : 0x11000;
        put(ram, 0x14004, 4, (base + table) | (fine ? 0x63 : 0x61));
        for (unsigned type = 0; type <= 3; ++type) {
            unsigned stride = type == 1 ? 0x4000 : 0x400;
            for (unsigned q = 0; q < 4; ++q) {
                unsigned offset = q * stride + 0x34;
                unsigned index = offset >> (fine ? 10 : 12);
                uint32_t desc = type == 3 ? (base + q * stride) | (q << 4) | 3
                                          : base | 0xe40 | type;
                put(ram, table + index * 4, 4, desc);
                for (unsigned mode = 0; mode < 4; ++mode) {
                    bool user = mode & 1, write = mode & 2;
                    Arm920t cpu;
                    arm920t_reset(&cpu, (Arm920tConfig){.bus = &bus}, false);
                    cpu.ttbr = base + 0x14000;
                    cpu.domains = 1 | (1 << 6);
                    cpu.control |= 1;
                    if (user) cpu.cpsr = 0x10;
                    cpu.r[2] = 0x100000 + offset;
                    cpu.r[4] = 42;
                    put(ram, offset, 4, 17);
                    put(rom, 0, 4, write ? 0xe5824000 : 0xe5924000);
                    bool invalid = !type || (type == 3 && !fine);
                    bool denied = !q || (user && (q == 1 || (q == 2 && write)));
                    if (invalid || denied) {
                        CHECK(arm920t_step(&cpu) == ARM920T_EXCEPTION);
                        CHECK(cpu.dfsr == (invalid ? 0x37 : 0x3f));
                        CHECK(cpu.far == cpu.r[2] && cpu.r[4] == 42);
                        CHECK(peek(&bus, base + offset) == 17);
                    } else {
                        instruction(&cpu);
                        CHECK(cpu.r[4] == (write ? 42u : 17u));
                        CHECK(peek(&bus, base + offset) == cpu.r[4]);
                        if (q == 3 && user && !write && type != 3) {
                            /* Reuse the same TLB entry for a privileged-only quarter. */
                            uint32_t generation = cpu.tlb_generation;
                            cpu.r[15] = 0;
                            cpu.r[2] -= 2 * stride;
                            CHECK(arm920t_step(&cpu) == ARM920T_EXCEPTION);
                            CHECK(cpu.tlb_generation == generation);
                            CHECK(cpu.dfsr == 0x3f && cpu.far == cpu.r[2]);
                            CHECK(cpu.r[4] == 17);
                        }
                    }
                }
            }
        }
    }
}

static void section_permissions_test(void)
{
    uint8_t rom[4], ram[0x8000] = {0};
    S3c2400Bus bus = {.boot_rom = rom, .boot_rom_size = sizeof rom,
                      .ram = ram, .ram_size = sizeof ram};
    /* Bit order: privileged read/write, user read/write. */
    static const unsigned rights[3][4] = {
        {0, 3, 7, 15}, {1, 3, 7, 15}, {5, 3, 7, 15}
    };
    put(ram, 0x4000, 4, 0xc02);
    for (unsigned sr = 0; sr < 3; ++sr)
    for (unsigned ap = 0; ap < 4; ++ap)
    for (unsigned domain = 0; domain <= 3; ++domain)
    for (unsigned mode = 0; mode < 4; ++mode) {
        if (domain == 2) continue;
        Arm920t cpu;
        arm920t_reset(&cpu, (Arm920tConfig){.bus = &bus}, false);
        cpu.ttbr = S3C2400_SDRAM_BASE + 0x4000;
        cpu.domains = 1 | (domain << 30);
        cpu.control |= 1 | (sr << 8);
        if (mode & 2) cpu.cpsr = 0x10;
        cpu.r[2] = 0x100000;
        cpu.r[4] = 42;
        put(ram, 0x4004, 4, S3C2400_SDRAM_BASE | (ap << 10) | 0x1e2);
        put(ram, 0, 4, 17);
        put(rom, 0, 4, mode & 1 ? 0xe5824000 : 0xe5924000);
        if (domain == 3 || (domain == 1 && (rights[sr][ap] & (1u << mode)))) {
            instruction(&cpu);
            CHECK(cpu.r[4] == (mode & 1 ? 42u : 17u));
            CHECK(peek(&bus, S3C2400_SDRAM_BASE) == cpu.r[4]);
        } else {
            CHECK(arm920t_step(&cpu) == ARM920T_EXCEPTION);
            CHECK(cpu.dfsr == (domain ? 0xfd : 0xf9));
            CHECK(cpu.far == 0x100000 && cpu.r[4] == 42);
            CHECK(peek(&bus, S3C2400_SDRAM_BASE) == 17);
        }
    }
}

static void walk_abort_test(void)
{
    uint8_t rom[4], ram[0x8000] = {0};
    S3c2400Bus bus = {.boot_rom = rom, .boot_rom_size = sizeof rom,
                      .ram = ram, .ram_size = sizeof ram};
    put(rom, 0, 4, 0xe5924000);
    put(ram, 0x4000, 4, 0xc02);
    for (unsigned fetch = 0; fetch <= 1; ++fetch)
    for (unsigned second = 0; second <= 1; ++second) {
        Arm920t cpu;
        arm920t_reset(&cpu, (Arm920tConfig){.bus = &bus}, false);
        cpu.ttbr = S3C2400_SDRAM_BASE + 0x4000;
        cpu.domains = 1;
        cpu.control |= 1;
        cpu.r[fetch ? 15 : 2] = 0x100020;
        cpu.r[4] = 42;
        cpu.far = 17;
        /* Truncate the L1 table or point L2 beyond installed RAM. */
        bus.ram_size = second ? sizeof ram : 0x4004;
        put(ram, 0x4004, 4, (S3C2400_SDRAM_BASE + 0x8000) | 0xa1);
        CHECK(arm920t_step(&cpu) == ARM920T_EXCEPTION);
        CHECK((fetch ? cpu.ifsr : cpu.dfsr) == (second ? 0x5e : 12));
        CHECK(cpu.r[15] == (fetch ? 12u : 16u));
        CHECK(cpu.far == (fetch ? 17u : 0x100020u) && cpu.r[4] == 42);
        CHECK(cpu.victim[!fetch] == 0 && !cpu.tlb[!fetch][0].offset_mask);
    }
}

static void tlb_replacement_test(void)
{
    uint8_t rom[4], ram[0x8000] = {0};
    S3c2400Bus bus = {.boot_rom = rom, .boot_rom_size = sizeof rom,
                      .ram = ram, .ram_size = sizeof ram};
    Arm920t cpu;
    arm920t_reset(&cpu, (Arm920tConfig){.bus = &bus}, false);
    cpu.ttbr = S3C2400_SDRAM_BASE + 0x4000;
    cpu.control |= 1;
    cpu.domains = 1;
    put(ram, 0x4000, 4, 0xc02);
    put(rom, 0, 4, 0xe5924000);
    for (unsigned i = 1; i <= 64; ++i) {
        put(ram, 0x4000 + 4 * i, 4, S3C2400_SDRAM_BASE | 0xc02);
        cpu.r[15] = 0;
        cpu.r[2] = i << 20;
        instruction(&cpu);
    }
    CHECK(cpu.victim[1] == 0 && cpu.victim[0] == 1);
    uint32_t generation = cpu.tlb_generation;
    cpu.r[15] = 0;
    cpu.r[2] = 65 << 20;
    CHECK(arm920t_step(&cpu) == ARM920T_EXCEPTION && cpu.dfsr == 5);
    CHECK(cpu.victim[1] == 0 && cpu.tlb[1][0].virtual_base == 0x100000);
    CHECK(cpu.tlb_generation == generation);
    put(ram, 0x4000 + 65 * 4, 4, S3C2400_SDRAM_BASE | 0xc02);
    cpu.r[15] = 0;
    instruction(&cpu);
    CHECK(cpu.victim[1] == 1 && cpu.tlb[1][0].virtual_base == cpu.r[2]);
    CHECK(cpu.tlb_generation == generation + 1);
    put(ram, 0x4004, 4, 0);
    cpu.r[15] = 0;
    cpu.r[2] = 0x100000;
    CHECK(arm920t_step(&cpu) == ARM920T_EXCEPTION && cpu.dfsr == 5);
}

static void cache_test(void)
{
    const uint32_t ram_base = S3C2400_SDRAM_BASE;
    uint8_t rom[128] = {0}, ram[0x8000] = {0};
    S3c2400Bus bus = {.boot_rom = rom, .boot_rom_size = sizeof rom,
                     .ram = ram, .ram_size = sizeof ram};
    Events events = {0};
    Arm920t cpu, snapshot;
    arm920t_reset(&cpu, (Arm920tConfig){.bus = &bus, .context = &events,
                                      .access = access}, false);
    cpu.ttbr = ram_base + 0x4000;
    cpu.domains = 1;
    cpu.control |= 0x5005;
    cpu.r[2] = 0x00100000;
    cpu.r[3] = 0x00100020;
    put(ram, 0x4000, 4, 0x00000c02); /* Uncached ROM. */
    put(ram, 0x4004, 4, ram_base | 0xc0e); /* Cached write-back RAM. */
    put(ram, 0, 4, 0x12345678);
    put(ram, 0x20, 4, 0xe3a06001); /* MOV r6, #1 */
    put(rom, 0, 4, 0xe5924000); /* LDR r4, [r2] */
    put(rom, 4, 4, 0xe5825000); /* STR r5, [r2] */
    put(rom, 8, 4, 0xee072f3a); /* Clean D line by MVA. */
    put(rom, 12, 4, 0xee070f9a); /* Drain write buffer. */
    put(rom, 16, 4, 0xe5835000); /* STR r5, [r3] */
    put(rom, 20, 4, 0xee073f35); /* Invalidate I line by MVA. */
    put(rom, 24, 4, 0xee070f90); /* Wait for interrupt. */
    put(rom, 28, 4, 0xee093f30); /* Set I cache lockdown. */
    put(rom, 32, 4, 0xee194f30); /* Read I cache lockdown. */
    instruction(&cpu);
    CHECK(cpu.r[4] == 0x12345678 && !events.last_access.cache_hit);
    CHECK(events.last_access.virtual_address == cpu.r[2] &&
          events.last_access.physical == ram_base);
    cpu.r[5] = 0xdeadbeef;
    instruction(&cpu);
    CHECK(events.last_access.cache_hit && !events.last_access.buffered);
    CHECK(peek(&bus, ram_base) == 0x12345678);
    snapshot = cpu;
    cpu.r[15] = 0;
    instruction(&cpu);
    CHECK(cpu.r[4] == 0xdeadbeef && events.last_access.cache_hit);
    cpu = snapshot;
    instruction(&cpu);
    CHECK(cpu.write_count == 4 && peek(&bus, ram_base) == 0x12345678);
    instruction(&cpu);
    CHECK(!cpu.write_count && peek(&bus, ram_base) == 0xdeadbeef);

    cpu.r[15] = cpu.r[3];
    instruction(&cpu);
    CHECK(cpu.r[6] == 1 && !events.last_access.cache_hit);
    cpu.r[15] = 16;
    cpu.r[5] = 0xe3a06002;
    instruction(&cpu);
    CHECK(!events.last_access.cache_hit && events.last_access.buffered);
    CHECK(peek(&bus, ram_base + 0x20) == 0xe3a06001);
    /* A store miss may be reused, but the next load installs the line.
       The following store must hit and leave RAM unchanged. */
    snapshot = cpu;
    cpu.r[15] = 16;
    instruction(&cpu);
    CHECK(!events.last_access.cache_hit && events.last_access.buffered);
    cpu.r[2] = cpu.r[3];
    cpu.r[15] = 0;
    instruction(&cpu);
    CHECK(cpu.r[4] == 0xe3a06002 && !events.last_access.cache_hit);
    cpu.r[5] = 42;
    instruction(&cpu);
    CHECK(events.last_access.cache_hit && !events.last_access.buffered);
    CHECK(peek(&bus, ram_base + 0x20) == 0xe3a06002);
    cpu = snapshot;
    put(ram, 0x20, 4, 0xe3a06001);
    cpu.r[15] = cpu.r[3];
    instruction(&cpu);
    CHECK(cpu.r[6] == 1 && events.last_access.cache_hit);
    CHECK(peek(&bus, ram_base + 0x20) == 0xe3a06002);
    cpu.r[15] = 20;
    instruction(&cpu);
    cpu.r[15] = cpu.r[3];
    instruction(&cpu);
    CHECK(cpu.r[6] == 2 && !events.last_access.cache_hit);
    cpu.r[15] = 24;
    instruction(&cpu);
    CHECK(arm920t_step(&cpu) == ARM920T_WAITING);
    cpu.irq = true; /* A masked IRQ wakes WFI without taking the exception. */
    cpu.r[3] = 1u << 26;
    instruction(&cpu);
    instruction(&cpu);
    CHECK(cpu.r[4] == (1u << 26) && cpu.cache[0].victim[1] == 1);
}

/* Read and execute each MOV through independent data and instruction paths. */
static void check_views(Arm920t *cpu, unsigned page, unsigned code, unsigned data)
{
    cpu->r[2] = 0x100000 + page * 0x1000;
    cpu->r[15] = 0;
    cpu->r[4] = cpu->r[6] = 0;
    instruction(cpu);
    CHECK(cpu->r[4] == (0xe3a06000u | data));
    cpu->r[15] = cpu->r[2];
    instruction(cpu);
    CHECK(cpu->r[6] == code);
}

static void split_invalidation_test(void)
{
    const uint32_t base = S3C2400_SDRAM_BASE;
    for (unsigned crn = 7; crn <= 8; ++crn)
    for (unsigned crm = 5; crm <= 7; ++crm)
    for (unsigned targeted = 0; targeted <= (crm != 7); ++targeted) {
        uint8_t rom[8] = {0}, ram[0x8000] = {0};
        S3c2400Bus bus = {.boot_rom = rom, .boot_rom_size = sizeof rom,
                          .ram = ram, .ram_size = sizeof ram};
        Arm920t cpu;
        arm920t_reset(&cpu, (Arm920tConfig){.bus = &bus}, false);
        cpu.ttbr = base + 0x4000;
        cpu.domains = 1;
        bool cache = crn == 7;
        cpu.control |= cache ? 0x5005 : 1;
        put(rom, 0, 4, 0xe5924000); /* LDR r4, [r2] */
        put(rom, 4, 4, 0xee000f10u | (crn << 16) | (targeted << 5) | crm);
        put(ram, 0x4000, 4, 0xc02);
        put(ram, 0x4004, 4, base | 0x401);
        for (unsigned page = 0; page < 2; ++page) {
            unsigned offset = page * 0x1000;
            put(ram, 0x400 + page * 4, 4, (base + offset) | (cache ? 0xffe : 0xff2));
            put(ram, offset, 4, 0xe3a06001);
            check_views(&cpu, page, 1, 1);
            /* Change backing bytes for c7, only the mapping for c8. */
            if (cache)
                put(ram, offset, 4, 0xe3a06002);
            else {
                put(ram, offset + 0x2000, 4, 0xe3a06002);
                put(ram, 0x400 + page * 4, 4, (base + offset + 0x2000) | 0xff2);
            }
            check_views(&cpu, page, 1, 1);
        }
        cpu.r[0] = 0x100010; /* Same line and page as the first MOV. */
        cpu.r[15] = 4;
        instruction(&cpu);
        check_views(&cpu, 0, crm == 6 ? 1 : 2, crm == 5 ? 1 : 2);
        check_views(&cpu, 1, targeted || crm == 6 ? 1 : 2, targeted || crm == 5 ? 1 : 2);
    }
}

static void dirty_line_test(void)
{
    const uint32_t base = S3C2400_SDRAM_BASE;
    for (unsigned crm = 6; crm <= 14; crm += 4)
    for (unsigned op = 1; op <= (crm == 6 ? 1 : 2); ++op)
    for (unsigned halves = 1; halves <= 3; ++halves) {
        uint8_t rom[16] = {0}, ram[0x8000] = {0};
        S3c2400Bus bus = {.boot_rom = rom, .boot_rom_size = sizeof rom,
                          .ram = ram, .ram_size = sizeof ram};
        Arm920t cpu;
        arm920t_reset(&cpu, (Arm920tConfig){.bus = &bus}, false);
        cpu.ttbr = base + 0x4000;
        cpu.domains = 1;
        cpu.control |= 0x5005;
        cpu.cache[1].victim[3] = 5;
        cpu.r[2] = 0x100060;
        cpu.r[0] = op == 1 ? cpu.r[2] : (5u << 26) | (3u << 5);
        put(ram, 0x4000, 4, 0xc02);
        put(ram, 0x4004, 4, base | 0xc0e);
        put(rom, 0, 4, 0xe5924000); /* Allocate the line. */
        put(rom, 4, 4, 0xe5825000); /* STR r5, [r2] */
        put(rom, 8, 4, 0xee070f10u | (op << 5) | crm);
        put(rom, 12, 4, 0xee070f9a); /* Drain. */
        instruction(&cpu);
        for (unsigned half = 0; half < 2; ++half) {
            if (!(halves & (1u << half))) continue;
            cpu.r[2] = 0x100060 + half * 16;
            cpu.r[5] = half + 1;
            cpu.r[15] = 4;
            instruction(&cpu);
        }
        instruction(&cpu);
        unsigned written = crm == 6 ? 0 : halves;
        CHECK(cpu.write_count == 4 * ((written & 1) + (written >> 1)));
        CHECK(cpu.cache[1].lines[3][5].valid == (crm == 10));
        CHECK(!peek(&bus, base + 0x60) && !peek(&bus, base + 0x70));
        instruction(&cpu);
        CHECK(!cpu.write_count);
        CHECK(peek(&bus, base + 0x60) == (written & 1));
        CHECK(peek(&bus, base + 0x70) == (written & 2));
    }
}

static void run_at(Arm920t *cpu, uint32_t pc, uint32_t address)
{
    cpu->r[15] = pc;
    cpu->r[2] = address;
    instruction(cpu);
}

static void writeback_pressure_test(void)
{
    const uint32_t base = S3C2400_SDRAM_BASE, va = 0x100000;
    uint8_t rom[32] = {0}, ram[0x8000] = {0};
    S3c2400Bus bus = {.boot_rom = rom, .boot_rom_size = sizeof rom,
                      .ram = ram, .ram_size = sizeof ram};
    Arm920t cpu;
    arm920t_reset(&cpu, (Arm920tConfig){.bus = &bus}, false);
    cpu.ttbr = base + 0x4000;
    cpu.domains = 1;
    cpu.control |= 0x5005;
    put(ram, 0x4000, 4, 0xc0a); /* Keep instruction fetches on one cached line. */
    put(ram, 0x4004, 4, base | 0xc0e);
    put(rom, 0, 4, 0xe5924000);  /* LDR r4, [r2] */
    put(rom, 4, 4, 0xe5825000);  /* STR r5, [r2] */
    put(rom, 8, 4, 0xee090f10); /* D-cache lockdown */
    put(rom, 12, 4, 0xee072f3a); /* Clean by MVA */
    put(rom, 16, 4, 0xee070f9a); /* Drain */

    /* Keep way zero dirty and cycle through ways 62 and 63 in segment zero. */
    run_at(&cpu, 0, va);
    cpu.r[5] = 123;
    run_at(&cpu, 4, va);
    cpu.r[0] = 62u << 26;
    run_at(&cpu, 8, 0);
    for (unsigned i = 1; i <= 4; ++i) {
        run_at(&cpu, 0, va + 256 * i);
        CHECK(cpu.r[4] == 0 && cpu.cache[1].victim[0] == (i % 2 ? 63 : 62));
        cpu.r[5] = i;
        run_at(&cpu, 4, va + 256 * i);
        CHECK(!cpu.write_count && !peek(&bus, base));
        for (unsigned j = 1; j <= i; ++j)
            CHECK(peek(&bus, base + 256 * j) == (j + 2 <= i ? j : 0));
    }
    run_at(&cpu, 0, va);
    CHECK(cpu.r[4] == 123 && !peek(&bus, base));

    /* Three full lines in other segments. Each step retires one queued word. */
    for (unsigned i = 0; i < 24; ++i) {
        uint32_t addr = va + 32 + 4 * i;
        if (!(i % 8)) run_at(&cpu, 0, addr);
        cpu.r[5] = i + 1;
        run_at(&cpu, 4, addr);
    }
    run_at(&cpu, 12, va + 32);
    CHECK(cpu.write_count == 8);
    run_at(&cpu, 12, va + 64);
    CHECK(cpu.write_count == 15);
    run_at(&cpu, 12, va + 96);
    CHECK(cpu.write_count == 16);
    for (unsigned i = 0; i < 24; ++i)
        CHECK(peek(&bus, base + 32 + 4 * i) == (i < 8 ? i + 1 : 0));
    run_at(&cpu, 16, 0);
    CHECK(!cpu.write_count && !peek(&bus, base));
    for (unsigned i = 0; i < 24; ++i)
        CHECK(peek(&bus, base + 32 + 4 * i) == i + 1);
    run_at(&cpu, 12, va);
    run_at(&cpu, 16, 0);
    CHECK(peek(&bus, base) == 123);
}

static void tlb_lockdown_test(void)
{
    const uint32_t ram_base = S3C2400_SDRAM_BASE;
    uint8_t rom[32] = {0}, ram[0x8000] = {0};
    S3c2400Bus bus = {.boot_rom = rom, .boot_rom_size = sizeof rom,
                     .ram = ram, .ram_size = sizeof ram};
    Arm920t cpu;
    arm920t_reset(&cpu, (Arm920tConfig){.bus = &bus}, false);
    cpu.ttbr = ram_base + 0x4000;
    cpu.control |= 1;
    cpu.domains = 1;
    cpu.r[0] = 1; /* Preserve the next DTLB fill. */
    cpu.r[2] = 0x00100000;
    cpu.r[3] = 0x04100000; /* Base 1, victim 1, no preserve. */
    put(rom, 0, 4, 0xee0a0f10);
    put(rom, 4, 4, 0xe5924000);
    put(rom, 8, 4, 0xee0a3f10);
    put(rom, 12, 4, 0xee080f16); /* Invalidate all unpreserved DTLB entries. */
    put(rom, 16, 4, 0xe5924000);
    put(rom, 20, 4, 0xee082f36); /* Invalidate the preserved entry by MVA. */
    put(rom, 24, 4, 0xe5924000);
    put(rom, 28, 4, 0xee1a5f10);
    put(ram, 0x4000, 4, 0xc02);
    put(ram, 0x4004, 4, ram_base | 0x401);
    put(ram, 0x400, 4, (ram_base + 0x1000) | 0xff2);
    put(ram, 0x1000, 4, 1);
    put(ram, 0x2000, 4, 2);
    instruction(&cpu);
    instruction(&cpu);
    CHECK(cpu.r[4] == 1);
    instruction(&cpu);
    put(ram, 0x400, 4, (ram_base + 0x2000) | 0xff2);
    instruction(&cpu);
    instruction(&cpu);
    CHECK(cpu.r[4] == 1);
    instruction(&cpu);
    instruction(&cpu);
    instruction(&cpu);
    CHECK(cpu.r[4] == 2 && cpu.r[5] == 0x04200000);
}

static bool rejected_mmio_read(void *context, uint32_t address, uint8_t width,
                               bool side_effects, uint32_t *value)
{
    (void)context;
    (void)address;
    (void)width;
    (void)side_effects;
    (void)value;
    return false;
}

static bool record_mmio_write(void *context, uint32_t address, uint8_t width, uint32_t value)
{
    CHECK(address == 0x14000000 && width == 4);
    *(uint32_t *)context = value;
    return true;
}

static void data_abort_test(void)
{
    uint8_t rom[8] = {0}, ram[4] = {0};
    uint32_t written = 0;
    S3c2400Bus bus = {.boot_rom = rom, .boot_rom_size = sizeof rom,
                     .ram = ram, .ram_size = sizeof ram,
                     .mmio = {rejected_mmio_read, record_mmio_write, &written}};
    Arm920t cpu;
    arm920t_reset(&cpu, (Arm920tConfig){.bus = &bus}, false);
    put(rom, 0, 4, 0xe1020091); /* SWP r0, r1, [r2] */
    put(rom, 4, 4, 0xe8b00003); /* LDMIA r0!, {r0, r1} */
    put(ram, 0, 4, 0xdeadbeef);
    cpu.r[0] = 1;
    cpu.r[1] = 0x12345678;
    cpu.r[2] = 0x14000000;
    CHECK(arm920t_step(&cpu) == ARM920T_EXCEPTION);
    CHECK(cpu.r[0] == 1 && cpu.far == cpu.r[2] && cpu.dfsr == 8);
    CHECK(written == 0x12345678);
    cpu.r[15] = 4;
    cpu.r[0] = S3C2400_SDRAM_BASE;
    CHECK(arm920t_step(&cpu) == ARM920T_EXCEPTION);
    CHECK(cpu.r[0] == S3C2400_SDRAM_BASE && cpu.far == S3C2400_SDRAM_BASE + 4);
}

static void signed_half_test(void)
{
    uint8_t rom[4] = {0}, ram[4] = {0x34, 0x80};
    S3c2400Bus bus = {.boot_rom = rom, .boot_rom_size = sizeof rom,
                     .ram = ram, .ram_size = sizeof ram};
    for (unsigned mode = 0; mode < 8; ++mode) {
        bool thumb = mode & 1, check = mode & 2, odd = mode & 4;
        Events events = {0};
        Arm920t cpu;
        arm920t_reset(&cpu, (Arm920tConfig){.bus = &bus, .context = &events,
                                          .access = access}, false);
        if (thumb) cpu.cpsr |= 0x20;
        if (check) cpu.control |= 2;
        put(rom, 0, 4, thumb ? 0x5e88 : 0xe19100f2); /* LDRSH r0, [r1, r2] */
        cpu.r[0] = 123;
        cpu.r[1] = S3C2400_SDRAM_BASE;
        cpu.r[2] = odd;
        if (odd && check) {
            CHECK(arm920t_step(&cpu) == ARM920T_EXCEPTION);
            CHECK(cpu.r[0] == 123 && cpu.r[15] == 0x10);
            CHECK(cpu.far == S3C2400_SDRAM_BASE + 1 && cpu.dfsr == 1);
        } else {
            instruction(&cpu);
            CHECK(cpu.r[0] == (odd ? 0xffffff80u : 0xffff8034u));
            CHECK(events.last_access.width == (odd ? 1 : 2));
            CHECK(events.last_access.virtual_address == S3C2400_SDRAM_BASE + odd);
        }
    }
}

static void fiq_transfer_test(void)
{
    uint8_t rom[12] = {0}, ram[28] = {0};
    S3c2400Bus bus = {.boot_rom = rom, .boot_rom_size = sizeof rom,
                     .ram = ram, .ram_size = sizeof ram};
    Arm920t cpu;
    arm920t_reset(&cpu, (Arm920tConfig){.bus = &bus}, false);
    put(rom, 0, 4, 0xe8c07f00); /* STMIA r0, {r8-r14}^ */
    put(rom, 4, 4, 0xe8d07f00); /* LDMIA r0, {r8-r14}^ */
    put(rom, 8, 4, 0xe8f08100); /* LDMIA r0!, {r8, pc}^ */
    cpu.r[0] = S3C2400_SDRAM_BASE;
    arm920t_set_status(&cpu, 0x1f);
    for (unsigned r = 8; r <= 14; ++r) cpu.r[r] = 100 + r;
    arm920t_set_status(&cpu, 0x11);
    for (unsigned r = 8; r <= 14; ++r) cpu.r[r] = 200 + r;
    instruction(&cpu);
    for (unsigned i = 0; i < 7; ++i) {
        CHECK(peek(&bus, cpu.r[0] + 4*i) == 108 + i);
        put(ram, 4*i, 4, 308 + i);
    }
    instruction(&cpu);
    for (unsigned r = 8; r <= 14; ++r) CHECK(cpu.r[r] == 200 + r);

    /* With PC in the list, load the current bank before returning to Thumb. */
    cpu.spsr[1] = 0x3f;
    put(ram, 0, 4, 408);
    put(ram, 4, 4, 0x42);
    instruction(&cpu);
    CHECK(cpu.cpsr == 0x3f && cpu.r[15] == 0x42);
    CHECK(cpu.r[0] == S3C2400_SDRAM_BASE + 8);
    for (unsigned r = 8; r <= 14; ++r) CHECK(cpu.r[r] == 300 + r);
    arm920t_set_status(&cpu, 0x11);
    CHECK(cpu.r[8] == 408);
    for (unsigned r = 9; r <= 14; ++r) CHECK(cpu.r[r] == 200 + r);
}

int main(void)
{
    uint8_t rom[128] = {0}, ram[0x8000] = {0};
    S3c2400Bus bus = {.boot_rom = rom, .boot_rom_size = sizeof rom,
                     .ram = ram, .ram_size = sizeof ram};
    Events events = {0};
    Arm920tConfig config = {.bus = &bus, .trace = trace, .context = &events,
                            .predicate = predicate};
    Arm920t cpu;

    put(rom, 0, 4, 0xe3a00001);  /* MOV r0, #1 */
    put(rom, 4, 4, 0xe3500000);  /* CMP r0, #0 */
    put(rom, 8, 4, 0x03a010ff);  /* MOVEQ r1, #255 */
    put(rom, 12, 4, 0xe12fff12); /* BX r2 */
    put(rom, 24, 4, 0xe25ef004); /* SUBS pc, lr, #4 */
    put(rom, 32, 2, 0x2105);     /* MOVS r1, #5 */
    put(rom, 34, 2, 0xd000);     /* BEQ +0 */
    put(rom, 36, 2, 0x3103);     /* ADDS r1, #3 */
    put(rom, 38, 2, 0xb402);     /* PUSH {r1} */
    put(rom, 40, 2, 0xbc08);     /* POP {r3} */
    arm920t_reset(&cpu, config, false);
    cpu.r[2] = 33;
    cpu.r[13] = S3C2400_SDRAM_BASE + 0x100;
    instruction(&cpu);
    instruction(&cpu);
    instruction(&cpu);
    CHECK(cpu.r[1] == 0 && !events.last.executed && events.last.pc == 8);
    events.force = true;
    cpu.r[15] = 8;
    instruction(&cpu);
    CHECK(cpu.r[1] == 255 && events.last.executed);
    events.force = false;
    instruction(&cpu);
    CHECK(cpu.r[15] == 32 && (cpu.cpsr & 32));
    instruction(&cpu);
    instruction(&cpu);
    CHECK(cpu.r[15] == 36 && !events.last.executed && events.last.thumb);
    instruction(&cpu);
    instruction(&cpu);
    instruction(&cpu);
    CHECK(cpu.r[3] == 8 && cpu.r[13] == S3C2400_SDRAM_BASE + 0x100);
    CHECK(events.predicates == 3);

    cpu.cpsr &= ~128u;
    cpu.irq = true;
    CHECK(arm920t_step(&cpu) == ARM920T_EXCEPTION);
    CHECK(cpu.r[15] == 24 && cpu.r[14] == 46 && (cpu.cpsr & 63) == 18);
    cpu.irq = false;
    instruction(&cpu);
    CHECK(cpu.r[15] == 42 && (cpu.cpsr & 63) == 51);
    CHECK(cpu.r[13] == S3C2400_SDRAM_BASE + 0x100);

    put(rom, 42, 2, 0x4258); /* NEG r0, r3 */
    instruction(&cpu);
    CHECK(cpu.r[0] == 0xfffffff8u && (cpu.cpsr >> 28) == 8);

    put(rom, 0, 4, 0xee110f10); /* MRC p15, 0, r0, c1, c0, 0 */
    put(rom, 4, 4, 0xee020f10); /* MCR p15, 0, r0, c2, c0, 0 */
    put(rom, 8, 4, 0xee033f10); /* MCR p15, 0, r3, c3, c0, 0 */
    put(rom, 12, 4, 0xee011f10); /* MCR p15, 0, r1, c1, c0, 0 */
    put(rom, 16, 4, 0xe5924000); /* LDR r4, [r2] */
    put(rom, 20, 4, 0xe5824000); /* STR r4, [r2] */
    put(ram, 0x4000, 4, 0x00000c02); /* Identity-mapped ROM section */
    put(ram, 0x4004, 4, S3C2400_SDRAM_BASE | 0x421); /* Coarse table, domain 1 */
    put(ram, 0x400, 4, (S3C2400_SDRAM_BASE + 0x1000) | 0xff2);
    put(ram, 0x1000, 4, 0x12345678);
    arm920t_reset(&cpu, config, false);
    instruction(&cpu);
    CHECK(cpu.r[0] == 0x78);
    cpu.r[0] = S3C2400_SDRAM_BASE + 0x4000;
    cpu.r[1] = 0x7b;
    cpu.r[2] = 0x00100000;
    cpu.r[3] = 5;
    instruction(&cpu);
    instruction(&cpu);
    instruction(&cpu);
    instruction(&cpu);
    CHECK(cpu.r[4] == 0x12345678 && events.last.physical == 16);
    cpu.r[2]++;
    CHECK(arm920t_step(&cpu) == ARM920T_EXCEPTION);
    CHECK(cpu.dfsr == 1 && cpu.far == 0x00100001 && cpu.r[14] == 28);

    cpu.r[15] = 16;
    cpu.r[2] = 0x00100000;
    cpu.domains = 1;
    CHECK(arm920t_step(&cpu) == ARM920T_EXCEPTION);
    CHECK(cpu.dfsr == 0x1b && cpu.far == 0x00100000);
    cpu.r[15] = 0x00200000;
    CHECK(arm920t_step(&cpu) == ARM920T_EXCEPTION);
    CHECK(cpu.ifsr == 5 && cpu.r[15] == 12);

    /* Cache a data translation, change the descriptor, then invalidate it. */
    put(rom, 32, 4, 0xee082f36); /* MCR p15, 0, r2, c8, c6, 1 */
    put(ram, 0x400, 4, (S3C2400_SDRAM_BASE + 0x2000) | 0xff2);
    put(ram, 0x2000, 4, 0xaabbccdd);
    cpu.domains = 5;
    cpu.r[15] = 16;
    instruction(&cpu);
    CHECK(cpu.r[4] == 0x12345678);
    cpu.r[15] = 32;
    instruction(&cpu);
    cpu.r[15] = 16;
    instruction(&cpu);
    CHECK(cpu.r[4] == 0xaabbccdd);

    page_permissions_test();
    section_permissions_test();
    walk_abort_test();
    tlb_replacement_test();
    cache_test();
    split_invalidation_test();
    dirty_line_test();
    writeback_pressure_test();
    tlb_lockdown_test();
    data_abort_test();
    signed_half_test();
    fiq_transfer_test();
    return 0;
}
