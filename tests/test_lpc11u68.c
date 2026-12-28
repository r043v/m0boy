/* The Pokitto board model (lpc11u68.c): GPIO and buttons, system clock,
 * CT32B interrupts taken by running code, SSP and the three SRAM banks.
 * Expected values come from NXP UM10732.  Synthetic code only. */
#include "lpc11u68.h"
#include <stdio.h>
#include <string.h>

static int failures;
static void check(const char *what, uint32_t got, uint32_t want) {
    if (got != want) {
        fprintf(stderr, "FAIL %s: got %08x, want %08x\n", what, got, want);
        ++failures;
    }
}

static uint8_t flash[512];
static Lpc11u68 board, copy;

static void put16(unsigned at, uint16_t v) { flash[at] = (uint8_t)v; flash[at + 1] = (uint8_t)(v >> 8); }
static void put32(unsigned at, uint32_t v) { put16(at, (uint16_t)v); put16(at + 2, (uint16_t)(v >> 16)); }
static uint32_t rd(uint32_t a, unsigned n) { return m0_machine_read(&board.m, a, n); }
static void wr(uint32_t a, uint32_t v, unsigned n) { m0_machine_write(&board.m, a, v, n); }

/* reset: `b .` at 0x100; CT32B0 handler (vector 16+18) at 0x120: clears MR1
 * and counts in the word at 0x10000000 */
static void build(void) {
    memset(flash, 0, sizeof flash);
    put32(0, 0x10008000u);
    put32(4, 0x101u);
    put32((16u + 18u) * 4u, 0x121u);
    put16(0x100, 0xe7feu);
    put16(0x120, 0x4803u); /* ldr r0, [pc, #12]  -> 0x130: CT32B0 IR */
    put16(0x122, 0x2102u); /* movs r1, #2 */
    put16(0x124, 0x6001u); /* str r1, [r0] */
    put16(0x126, 0x4803u); /* ldr r0, [pc, #12]  -> 0x134: counter */
    put16(0x128, 0x6801u); /* ldr r1, [r0] */
    put16(0x12a, 0x3101u); /* adds r1, #1 */
    put16(0x12c, 0x6001u); /* str r1, [r0] */
    put16(0x12e, 0x4770u); /* bx lr */
    put32(0x130, 0x40014000u);
    put32(0x134, 0x10000000u);
}

static void fresh(void) {
    build();
    check("init", (uint32_t)lpc11u68_init(&board, flash, sizeof flash), 0);
}

static void gpio(void) {
    fresh();
    const uint32_t buttons_p1 = 1u << 9 | 1u << 4 | 1u << 10 | 1u << 13 | 1u << 3 | 1u << 25 | 1u << 7;
    check("undriven pins read the reset pull-up", rd(0xa0002104u, 4) & buttons_p1, buttons_p1);
    static const uint8_t pins[7] = {9, 4, 10, 13, 3, 25, 7};
    for (unsigned i = 0; i < 7; ++i) wr(0x40044060u + 4u * pins[i], 0x88u, 4); /* pull-down */
    check("buttons at rest", rd(0xa0002104u, 4) & buttons_p1, 0);
    lpc11u68_buttons(&board, LPC_BTN_A | LPC_BTN_LEFT);
    check("A and left pressed", rd(0xa0002104u, 4) & buttons_p1, 1u << 9 | 1u << 25);
    check("byte pin P1_9", rd(0xa0000000u + 32 + 9, 1), 1);
    check("word pin P1_9", rd(0xa0001000u + 4 * (32 + 9), 4), 0xffffffffu);
    lpc11u68_buttons(&board, 0);

    wr(0xa0002008u, 0x0000000fu, 4);            /* DIR2: P2_0..3 outputs */
    wr(0xa0002000u, 0x0000000fu, 4);            /* DIR0 */
    wr(0xa0000000u + 64 + 1, 1, 1);             /* B65: P2_1 */
    check("P2_1 does not alias port 0", rd(0xa0002100u, 4) & 0xfu, 0);
    check("P2_1 set", rd(0xa0002108u, 4) & 0xfu, 2);
    check("P2_1 byte pin", rd(0xa0000000u + 64 + 1, 1), 1);
    wr(0xa0002208u, 4, 4);                      /* SET2 */
    check("SET2 reads the output bits", rd(0xa0002208u, 4) & 0xfu, 6);
    wr(0xa0002288u, 2, 4);                      /* CLR2 */
    wr(0xa0002308u, 1, 4);                      /* NOT2 */
    check("clear and toggle", rd(0xa0002108u, 4) & 0xfu, 5);
    wr(0xa0002088u, 1, 4);                      /* MASK2: P2_0 masked */
    check("MPIN2 reads pins and not the mask", rd(0xa0002188u, 4) & 0xfu, 4);
    wr(0xa0002188u, 0xa, 4);                    /* writes P2_1 and P2_3, clears P2_2, keeps P2_0 */
    check("MPIN2 write honours the mask", rd(0xa0002108u, 4) & 0xfu, 0xb);
}

static void clocks(void) {
    fresh();
    check("no lock while powered down", rd(0x4004800cu, 4), 0);
    check("IRC after reset", lpc11u68_clock_hz(&board), 12000000u);
    /* PokittoLib's order: crystal, PLL M, power, wait for lock, switch */
    wr(0x40048040u, 1, 4);
    wr(0x40048008u, 3u | 1u << 5, 4);                       /* M = 4 */
    wr(0x40048238u, rd(0x40048238u, 4) & ~(1u << 7 | 1u << 5), 4);
    check("lock", rd(0x4004800cu, 4) & 1u, 1);
    wr(0x40048070u, 3, 4);
    check("not switched before the update strobe", lpc11u68_clock_hz(&board), 12000000u);
    wr(0x40048074u, 0, 4);
    wr(0x40048074u, 1, 4);
    check("48 MHz", lpc11u68_clock_hz(&board), 48000000u);
    const uint64_t before = board.frames;
    for (unsigned i = 0; i < 8; ++i) { board.m.cpu.cycles += 800000u; m0_machine_sync(&board.m); }
    check("frames at 48 MHz", (uint32_t)(board.frames - before), 8);
    wr(0x40048008u, 5u | 1u << 5, 4);                       /* M = 6 */
    check("72 MHz", lpc11u68_clock_hz(&board), 72000000u);
}

static void timer(void) {
    fresh();
    wr(0x4001400cu, 1, 4);                      /* PR: one count every two clocks */
    wr(0x4001401cu, 99, 4);                     /* MR1 */
    wr(0x40014014u, 3u << 3, 4);                /* MR1I, MR1R */
    wr(0xe000e100u, 1u << 18, 4);
    wr(0x40014004u, 1, 4);                      /* CEN */
    const uint64_t start = board.m.cpu.cycles;
    while (board.m.cpu.cycles - start < 10100u && !board.m.cpu.fault) m0_cpu_step(&board.m.cpu);
    check("no fault", board.m.cpu.fault, 0);
    /* the first match at 99 counts, then every 100 counts, 2 clocks each:
     * 198, 398, ... 9998 (the fiftieth); stop before the next one, once its
     * handler has run */
    check("CT32B0 handler entries", rd(0x10000000u, 4), 50);
    check("IR cleared by the handler", rd(0x40014000u, 4), 0);
    const uint32_t tc = rd(0x40014008u, 4);
    check("TC below the reset match", tc <= 99u, 1);

    fresh();
    wr(0x40018018u, 10, 4);                     /* CT32B1 MR0 */
    wr(0x40018014u, 1u | 4u, 4);                /* MR0I, MR0S */
    wr(0x40018004u, 1, 4);
    board.m.cpu.cycles += 1000;
    m0_machine_sync(&board.m);
    check("CT32B1 is interrupt 19", board.m.nvic_pending, 1u << 19);
    check("stopped on the match", rd(0x40018008u, 4), 10);
    check("CEN cleared by MR0S", rd(0x40018004u, 4), 0);
    wr(0x40018000u, 1, 4);
    check("IR is write one to clear", rd(0x40018000u, 4), 0);
}

static void ssp(void) {
    fresh();
    check("transmit FIFO ready", rd(0x4004000cu, 4) & 2u, 2);
    check("nothing received", rd(0x4004000cu, 4) & 4u, 0);
    wr(0x40040000u, 7, 4);
    wr(0x40040004u, 2, 4);
    wr(0x40040008u, 0x40, 4);
    check("one frame back", rd(0x4004000cu, 4) & 4u, 4);
    check("no card: the line reads high", rd(0x40040008u, 4), 0xff);
    check("FIFO empty again", rd(0x4004000cu, 4) & 4u, 0);
}

static void banks(void) {
    fresh();
    wr(0x10000004u, 0x11111111u, 4);
    wr(0x20000004u, 0x22222222u, 4);
    wr(0x20004004u, 0x33333333u, 4);
    wr(0x20004004u, 0x44u, 1);
    check("main SRAM", rd(0x10000004u, 4), 0x11111111u);
    check("SRAM1", rd(0x20000004u, 4), 0x22222222u);
    check("USB SRAM", rd(0x20004004u, 4), 0x33333344u);
    check("main SRAM ends at 32 KiB", rd(0x10008000u, 4), 0);

    memcpy(&copy, &board, sizeof copy);
    lpc11u68_detach(&copy);
    wr(0x10000004u, 0, 4);
    wr(0x20000004u, 0, 4);
    wr(0x20004004u, 0, 4);
    memcpy(&board, &copy, sizeof board);
    lpc11u68_attach(&board, flash, sizeof flash);
    check("main SRAM restored", rd(0x10000004u, 4), 0x11111111u);
    check("SRAM1 restored", rd(0x20000004u, 4), 0x22222222u);
    check("USB SRAM restored", rd(0x20004004u, 4), 0x33333344u);
}

int main(void) {
    gpio();
    clocks();
    timer();
    ssp();
    banks();
    if (failures) return 1;
    puts("lpc11u68 ok");
    return 0;
}
