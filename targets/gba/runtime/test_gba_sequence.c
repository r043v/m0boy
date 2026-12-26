#include "gba_aot_code.h"
#undef CHECK
#include <stdio.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)

static GbaBus g;
static const uint8_t bios[16384];
static unsigned credited; /* the prefetch counted as mGBA does */

/* Execute a warm-up, one tested instruction and a trailing NOP. Subtract
   the sequential NOP cost to include the burst restart in the result. */
static int measure(unsigned thumb, uint32_t instruction, unsigned wait, unsigned expected)
{
    uint8_t rom[24] = {0};
    unsigned size = thumb ? 2 : 4;
    uint32_t nop = thumb ? 0x46c0 : 0xe1a00000;
    for (unsigned i = 0; i < size; ++i) {
        rom[i] = rom[2 * size + i] = nop >> (8 * i);
        rom[size + i] = instruction >> (8 * i);
    }
    CHECK(gba_init(&g, bios, sizeof bios, rom, sizeof rom));
    gba_waitcnt(&g, wait);
    g.prefetch_mgba = credited;
    g.cpu.r[15] = 0x08000000;
    g.cpu.r[13] = 0x03001000;
    g.cpu.r[0] = g.cpu.r[2] = 0x12345678;
    g.cpu.r[1] = 0xff;
    if (thumb) g.cpu.cpsr |= A4_T;
    CHECK(gba_step(&g) == A4_NEXT);
    unsigned start = gba_line_cycle(&g);
    CHECK(gba_step(&g) == A4_NEXT);
    CHECK(gba_step(&g) == A4_NEXT);
    unsigned sequential = (wait & 16 ? 2 : 3) * (size / 2);
    CHECK(gba_line_cycle(&g) - start == expected + sequential);
    return 0;
}

/* The credit pays the waits of the program: a transfer costs its whole time,
   and what is left of the credit serves afterwards. */
static int transfer(void)
{
    static uint8_t rom[64];
    static GbaBus g;
    CHECK(gba_init(&g, NULL, 0, rom, sizeof rom));
    g.prefetch_mgba = 1;
    g.credit = 5;
    g.sequential = g.prefetch_on = 1;
    g.dma[3].read = 0x03000000;
    g.dma[3].write = 0x03000100;
    g.dma[3].left = g.dma[3].count = 4;
    g.dma[3].control = 0x8400;
    g.dma_pending = 8;
    unsigned start = gba_line_cycle(&g);
    gba_events(&g);
    CHECK(gba_line_cycle(&g) - start == 1 + 4 * 2 + 1);
    CHECK(g.credit == 5 && g.sequential && g.prefetch_on);
    return 0;
}

/* LDRH r0,[r2]; ANDS r0,r1; CMP r0,#0; BEQ start. Compare the
   native back edge against four real steps for each ROM wait setting. */
static int poll(unsigned wait, uint32_t port)
{
    static const uint8_t rom[16] = {0x10,0x88, 0x08,0x40, 0,0x28, 0xfb,0xd0};
    const uint32_t pc = 0x08000000;
    CHECK(gba_init(&g, bios, sizeof bios, rom, sizeof rom));
    gba_waitcnt(&g, wait | 0x4000);
    g.cpu.cpsr |= A4_T;
    g.cpu.r[15] = pc;
    g.cpu.r[1] = 1;
    g.cpu.r[2] = port;
    gba_refill_at(&g, pc, 2);
    uint32_t sample;
    unsigned cost = gba_poll_cost(&g, pc, port, 4, &sample);
    CHECK(cost && sample == (port == 0x04000004 ? g.dispstat : 0));
    unsigned start = g.now;
    for (unsigned i = 0; i < 4; ++i) gba_step(&g);
    CHECK(g.cpu.r[15] == pc && g.now - start == cost);
    CHECK(g.prefetch_at == g.now && !g.prefetch_count && g.prefetch_head == pc + 4);
    CHECK(!gba_poll_cost(&g, pc, 0x04000100, 4, &sample));
    CHECK(!gba_poll_cost(&g, pc, port + 1, 4, &sample));
    g.attention = GBA_IRQ;
    CHECK(!gba_poll_cost(&g, pc, port, 4, &sample));
    g.attention = 0;
    g.next = g.now + 3 * g.cost[8][0][1];
    CHECK(!gba_rom_run(&g, pc, 2, 3) && g.now == start + cost);
    ++g.next;
    CHECK(gba_rom_run(&g, pc, 2, 3) && g.now + 1 == g.next);
    return 0;
}

static int spans(void)
{
    static const uint8_t rom[64];
    for (unsigned size = 2; size <= 4; size += 2)
        for (unsigned seq = 0; seq <= 1; seq++)
            for (unsigned prefetch = 0; prefetch <= 1; prefetch++) {
                const uint32_t pc = 0x08000000;
                CHECK(gba_init(&g, bios, sizeof bios, rom, sizeof rom));
                gba_waitcnt(&g, prefetch << 14);
                gba_refill_at(&g, pc, size);
                g.sequential = seq;
                static GbaBus reference;
                reference = g;
                for (unsigned i = 0; i < 5; i++) gba_fetch_at(&reference, pc + i * size, size);
                g.next = reference.now;
                unsigned start = g.now;
                CHECK(!gba_rom_run(&g, pc, size, 5) && g.now == start);
                ++g.next;
                CHECK(gba_rom_run(&g, pc, size, 5));
                CHECK(g.now == reference.now && g.last_fetch == reference.last_fetch);
                CHECK(g.prefetch_at == reference.prefetch_at && g.prefetch_head == reference.prefetch_head);
            }
    return 0;
}

/* Compare a reservation with the individual FIFO transitions, including
   clock wrap, stale queue entries on a restart and a full FIFO. */
static int fifo_spans(unsigned size, unsigned count, unsigned duty, unsigned queued, unsigned on)
{
    const uint32_t pc = 0x08000000;
    g.waitcnt = 0x4000;
    g.cost[8][0][1] = duty;
    g.cost[8][1][1] = 2 * duty;
    for (unsigned elapsed = 0; elapsed <= 80; ++elapsed) {
        g.prefetch_on = on;
        g.prefetch_count = queued;
        g.prefetch_head = pc + 2 * size;
        g.prefetch_at = 0xfffffff0;
        g.now = g.prefetch_at + elapsed;
        g.next = g.now + 999;
        if (!gba_cart_span(&g, pc, size, count, 1)) {
            CHECK(g.now == 0xfffffff0u + elapsed && g.prefetch_count == queued);
            continue;
        }
        uint32_t end = g.now, at = g.prefetch_at, head = g.prefetch_head;
        CHECK(g.prefetch_on && !g.prefetch_count);
        g.prefetch_on = on;
        g.prefetch_count = queued;
        g.prefetch_head = pc + 2 * size;
        g.prefetch_at = 0xfffffff0;
        g.now = g.prefetch_at + elapsed;
        for (unsigned i = 0; i < count; ++i)
            g.now += gba_prefetch(&g, pc + (2 + i) * size, size, 1);
        CHECK(end == g.now && at == g.prefetch_at && head == g.prefetch_head && !g.prefetch_count);
    }
    return 0;
}

int main(void)
{
    for (unsigned size = 2; size <= 4; size += 2)
        for (unsigned count = 1; count <= 17; ++count)
            for (unsigned duty = 1; duty <= 9; ++duty)
                for (unsigned queued = 0; queued <= 8; ++queued)
                    for (unsigned on = 0; on <= 1; ++on)
                        CHECK(!fifo_spans(size, count, duty, queued, on));
    CHECK(!spans());
    CHECK(!transfer());
    /* WS0 first/second access pairs: 5/3, 4/3, 5/2, 4/2. */
    static const unsigned wait[] = {0, 4, 16, 20};
    static const unsigned load_arm[] = {10, 9, 9, 8};
    static const unsigned load_thumb[] = {7, 6, 7, 6};
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(!poll(wait[i], 0x03000000));
        CHECK(!poll(wait[i], 0x04000004));
        CHECK(!measure(0, 0xe59d2000, wait[i], load_arm[i]));
        CHECK(!measure(1, 0x9a00, wait[i], load_thumb[i]));
        CHECK(!measure(0, 0xe58d2000, wait[i], load_arm[i] - 1));
        CHECK(!measure(1, 0x9200, wait[i], load_thumb[i] - 1));
        CHECK(!measure(0, 0xe0000291, wait[i], load_arm[i] + 2));
        CHECK(!measure(1, 0x4348, wait[i], load_thumb[i] + 2));
        CHECK(!measure(1, 0x4088, wait[i], load_thumb[i] - 1));
    }
    CHECK(!measure(0, 0x00000291, 0, 6)); /* Failed predicate preserves burst. */
    /* Credited: a load from RAM and a multiplication cost their fetch alone,
       until the buffer is full. */
    credited = 1;
    CHECK(!measure(0, 0xe59d2000, 0x4014, 4));
    CHECK(!measure(1, 0x9a00, 0x4014, 2));
    CHECK(!measure(1, 0x4348, 0x4014, 2));
    CHECK(!measure(0, 0xe8bd1ffc, 0x4014, 4));     /* eleven words */
    CHECK(!measure(1, 0x4088, 0x4014, 2 + 1));     /* a shift by a register pays its cycle */
    CHECK(!measure(1, 0x4088, 0x0014, 2 + 1));
    return 0;
}
