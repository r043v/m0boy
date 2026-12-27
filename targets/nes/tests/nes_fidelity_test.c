/* Behaviour checks of the NES runtime against the NESdev Wiki's description
 * of the hardware (sprite priority, BRK, unofficial opcodes, PPU ports, APU
 * units).  No ROM: every program and picture is built here.  Prints one line
 * per failed check, exits nonzero if any. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nes.h"
#include "nes_native.h" /* the bus */

static int failures;
#define CHECK(what, got, want) check(what, (unsigned long)(got), (unsigned long)(want), __LINE__)
static void check(const char *what, unsigned long got, unsigned long want, int line) {
    if (got == want) return;
    printf("FAIL line %d: %s: got %#lx, want %#lx\n", line, what, got, want);
    failures++;
}

static uint8_t prg[32768];

/* a fresh machine with CHR-RAM, `code` at $8000 (reset and IRQ/BRK vectors) */
static void boot(const uint8_t *code, unsigned n) {
    memset(prg, 0xEA, sizeof prg);
    if (n) memcpy(prg, code, n);
    prg[0x7FFC] = 0x00; prg[0x7FFD] = 0x80;
    prg[0x7FFE] = 0x00; prg[0x7FFF] = 0x90;
    nes_init(prg, sizeof prg, 0, 0, 1);
}
/* one instruction; returns its cycles */
static unsigned step(void) {
    const uint32_t at = machine.cpu.cycles;
    nes6502_run(&machine.cpu, at + 1);
    return machine.cpu.cycles - at;
}

/* --- CPU ------------------------------------------------------------- */
static void test_brk(void) {
    const uint8_t code[] = { 0x00, 0xFF };
    boot(code, sizeof code);
    step();
    const uint8_t s = machine.cpu.s;
    CHECK("BRK vector", machine.cpu.pc, 0x9000);
    CHECK("BRK pushes PC+2", machine.ram[0x100 + (uint8_t)(s + 2)] | machine.ram[0x100 + (uint8_t)(s + 3)] << 8, 0x8002);
    CHECK("BRK pushes B", machine.ram[0x100 + (uint8_t)(s + 1)] & 0x30, 0x30);
}

/* one unofficial instruction on zero page $10 */
static unsigned run_op(uint8_t op, uint8_t arg, uint8_t a, uint8_t x, uint8_t m, uint8_t carry) {
    const uint8_t code[] = { op, arg, 0x00 };
    boot(code, sizeof code);
    machine.cpu.a = a;
    machine.cpu.x = x;
    machine.cpu.p = (uint8_t)(NES_P_I | NES_P_U | carry);
    machine.ram[0x10] = m;
    return step();
}
#define FLAGS (NES_P_C | NES_P_Z | NES_P_V | NES_P_N)
static void expect(const char *what, unsigned cycles, unsigned want_cycles, uint8_t a, uint8_t m, uint8_t flags) {
    char name[80];
    snprintf(name, sizeof name, "%s A", what);
    CHECK(name, machine.cpu.a, a);
    snprintf(name, sizeof name, "%s memory", what);
    CHECK(name, machine.ram[0x10], m);
    snprintf(name, sizeof name, "%s flags", what);
    CHECK(name, machine.cpu.p & FLAGS, flags);
    snprintf(name, sizeof name, "%s cycles", what);
    CHECK(name, cycles, want_cycles);
}
static void test_unofficial(void) {
    unsigned c;
    c = run_op(0x07, 0x10, 0x01, 0, 0x81, 0); expect("SLO", c, 5, 0x03, 0x02, NES_P_C);
    c = run_op(0x27, 0x10, 0x03, 0, 0x81, 1); expect("RLA", c, 5, 0x03, 0x03, NES_P_C);
    c = run_op(0x47, 0x10, 0xFF, 0, 0x03, 0); expect("SRE", c, 5, 0xFE, 0x01, NES_P_C | NES_P_N);
    c = run_op(0x67, 0x10, 0x10, 0, 0x02, 0); expect("RRA", c, 5, 0x11, 0x01, 0);
    c = run_op(0xC7, 0x10, 0x40, 0, 0x41, 0); expect("DCP", c, 5, 0x40, 0x40, NES_P_C | NES_P_Z);
    c = run_op(0xE7, 0x10, 0x10, 0, 0x00, 1); expect("ISC", c, 5, 0x0F, 0x01, NES_P_C);
    c = run_op(0xA7, 0x10, 0x00, 0, 0x80, 0); expect("LAX", c, 3, 0x80, 0x80, NES_P_N);
    CHECK("LAX X", machine.cpu.x, 0x80);
    c = run_op(0x87, 0x10, 0xF0, 0x3C, 0, 0); expect("SAX", c, 3, 0xF0, 0x30, 0);
    c = run_op(0x0B, 0x80, 0xFF, 0, 0, 0); expect("ANC", c, 2, 0x80, 0, NES_P_C | NES_P_N);
    c = run_op(0x4B, 0x03, 0xFF, 0, 0, 0); expect("ALR", c, 2, 0x01, 0, NES_P_C);
    c = run_op(0x6B, 0xFF, 0x80, 0, 0, 1); expect("ARR", c, 2, 0xC0, 0, NES_P_N | NES_P_V | NES_P_C);
    c = run_op(0xCB, 0x01, 0x0F, 0xF3, 0, 0); expect("AXS", c, 2, 0x0F, 0, NES_P_C);
    CHECK("AXS X", machine.cpu.x, 0x02);
    c = run_op(0xEB, 0x01, 0x10, 0, 0, 1); expect("SBC #$EB", c, 2, 0x0F, 0, NES_P_C);
    CHECK("SBC #$EB length", machine.cpu.pc, 0x8002);
    run_op(0xB3, 0x20, 0, 0, 0, 0);
    CHECK("LAX (d),y length", machine.cpu.pc, 0x8002);
    run_op(0x0F, 0x10, 0, 0, 0, 0);
    CHECK("SLO abs length", machine.cpu.pc, 0x8003);
    run_op(0x02, 0, 0, 0, 0, 0);
    CHECK("JAM stays", machine.cpu.pc, 0x8000);
    {   /* NOP abs,x pays the page crossing */
        const uint8_t code[] = { 0x1C, 0xFF, 0x00 };
        boot(code, sizeof code);
        machine.cpu.x = 1;
        CHECK("NOP abs,x crossing cycles", step(), 5);
        CHECK("NOP abs,x length", machine.cpu.pc, 0x8003);
    }
}

/* --- PPU ------------------------------------------------------------- */
static uint16_t ref_row[264];
static uint16_t panel[240][NES_PANEL_W];
static uint16_t panel_buffer[NES_PANEL_W];
static void on_row(void *host, unsigned line, const uint16_t *pixels) {
    (void)host;
    if (line == 16) memcpy(ref_row, pixels, sizeof ref_row);
}
static void on_panel(void *host, unsigned row) {
    (void)host;
    memcpy(panel[row], panel_buffer, sizeof panel_buffer);
}
static void vram(uint16_t at, uint8_t value) {
    nes_bus_write(0x2006, (uint8_t)(at >> 8));
    nes_bus_write(0x2006, (uint8_t)at);
    nes_bus_write(0x2007, value);
}
static void tile(unsigned n, unsigned colour) {
    for (unsigned i = 0; i < 8; i++) {
        vram((uint16_t)(n * 16 + i), colour & 1 ? 0xFF : 0);
        vram((uint16_t)(n * 16 + 8 + i), colour & 2 ? 0xFF : 0);
    }
}
static void sprite(unsigned n, unsigned y, unsigned t, unsigned attr, unsigned x) {
    machine.oam[n * 4] = (uint8_t)y;
    machine.oam[n * 4 + 1] = (uint8_t)t;
    machine.oam[n * 4 + 2] = (uint8_t)attr;
    machine.oam[n * 4 + 3] = (uint8_t)x;
    machine.ppu.oam_dirty = 1;
}
/* tiles 1..3 are solid colours 1..3; the background is tile `bg` */
static void scene(unsigned bg) {
    boot(0, 0);
    for (unsigned n = 1; n < 4; n++) tile(n, n);
    for (unsigned i = 0; i < 960; i++) vram((uint16_t)(0x2000 + i), (uint8_t)bg);
    for (unsigned i = 0; i < 64; i++) vram((uint16_t)(0x23C0 + i), 0);
    vram(0x3F00, 0x0F);
    vram(0x3F03, 0x30); /* background colour 3 */
    vram(0x3F11, 0x16); /* sprite palette 0 */
    vram(0x3F12, 0x2A);
    for (unsigned n = 0; n < 64; n++) sprite(n, 0xF0, 0, 0, 0);
}
/* renders a frame with rendering on; the pixel at screen x 64, line 16 */
static void render(unsigned *reference, unsigned *panel_pixel) {
    nes_bus_write(0x2006, 0);
    nes_bus_write(0x2006, 0);
    nes_bus_write(0x2000, 0);
    nes_bus_write(0x2005, 0);
    nes_bus_write(0x2005, 0);
    nes_bus_write(0x2001, 0x1E);
    machine.row = on_row;
    machine.ppu.panel = on_panel;
    machine.ppu.panel_out = panel_buffer;
    nes_ppu_line(&machine.ppu, 261);
    for (unsigned y = 0; y < 240; y++) nes_ppu_line(&machine.ppu, y);
    *reference = ref_row[64];
    *panel_pixel = panel[16 * 128 / 240][42];
}
static void test_priority(void) {
    unsigned want, want_panel, got, got_panel;
    /* two front sprites: the lower OAM index is drawn in front */
    scene(0);
    sprite(0, 9, 1, 0, 64); sprite(1, 9, 1, 0, 200);
    render(&want, &want_panel);
    scene(0);
    sprite(0, 9, 1, 0, 64); sprite(1, 9, 2, 0, 64);
    render(&got, &got_panel);
    CHECK("sprite 0 over sprite 1 (reference)", got, want);
    CHECK("sprite 0 over sprite 1 (panel)", got_panel, want_panel);
    /* a lower-index sprite behind an opaque background still hides a front
     * sprite of higher index: the background shows */
    scene(3);
    render(&want, &want_panel);
    scene(3);
    sprite(0, 9, 1, 0x20, 64); sprite(1, 9, 2, 0, 64);
    render(&got, &got_panel);
    CHECK("behind sprite masks a later one (reference)", got, want);
    CHECK("behind sprite masks a later one (panel)", got_panel, want_panel);
    /* over a transparent background the behind sprite shows */
    scene(0);
    sprite(0, 9, 1, 0, 64);
    render(&want, &want_panel);
    scene(0);
    sprite(0, 9, 1, 0x20, 64); sprite(1, 9, 2, 0, 64);
    render(&got, &got_panel);
    CHECK("behind sprite over backdrop (reference)", got, want);
    CHECK("behind sprite over backdrop (panel)", got_panel, want_panel);
    CHECK("renderers agree on sprite 0", machine.ppu.hit_mismatch, 0);
}

static void test_ppu_ports(void) {
    scene(0);
    vram(0x2F00, 0x5A);   /* what lies under $3F00 */
    vram(0x3F00, 0x0F);
    vram(0x3F01, 0x12);
    nes_bus_write(0x2006, 0x3F); nes_bus_write(0x2006, 0x01);
    CHECK("$2007 palette read is immediate", nes_bus_read(0x2007) & 0x3F, 0x12);
    nes_bus_write(0x2006, 0x3F); nes_bus_write(0x2006, 0x10);
    CHECK("$2007 palette mirror $3F10", nes_bus_read(0x2007) & 0x3F, 0x0F);
    nes_bus_write(0x2001, 0x01);
    nes_bus_write(0x2006, 0x3F); nes_bus_write(0x2006, 0x01);
    CHECK("$2007 palette read in greyscale", nes_bus_read(0x2007) & 0x3F, 0x10);
    nes_bus_write(0x2001, 0);
    nes_bus_write(0x2006, 0x3F); nes_bus_write(0x2006, 0x00);
    nes_bus_read(0x2007);
    nes_bus_write(0x2006, 0x20); nes_bus_write(0x2006, 0x00);
    CHECK("the buffer holds the nametable under the palette", nes_bus_read(0x2007), 0x5A);

    /* OAMADDR returns to 0 while a line is rendered */
    nes_bus_write(0x2001, 0x18);
    nes_bus_write(0x2003, 0x80);
    nes_ppu_line(&machine.ppu, 0);
    CHECK("OAMADDR after a rendered line", machine.ppu.oam_addr, 0);
}
static unsigned overflow_after(unsigned line) {
    nes_bus_write(0x2001, 0x18);
    nes_ppu_line(&machine.ppu, line);
    return machine.ppu.status & 0x20;
}
static void test_overflow(void) {
    scene(0);
    for (unsigned n = 0; n < 8; n++) sprite(n, 20, 0, 0, 0);
    CHECK("eight sprites: no overflow", overflow_after(20), 0);
    sprite(8, 20, 0, 0, 0);
    CHECK("nine sprites: overflow", overflow_after(20), 0x20);
    CHECK("$2002 bit 5", nes_bus_read(0x2002) & 0x20, 0x20);
    nes_ppu_line(&machine.ppu, 261);
    CHECK("cleared on the pre-render line", machine.ppu.status & 0x20, 0);
    /* the diagonal scan: sprite 9's tile number is read as a Y */
    scene(0);
    for (unsigned n = 0; n < 8; n++) sprite(n, 20, 0, 0, 0);
    sprite(9, 0xF0, 20, 0xF0, 0xF0);
    CHECK("diagonal false positive", overflow_after(20), 0x20);
    scene(0);
    for (unsigned n = 0; n < 8; n++) sprite(n, 20, 0, 0, 0);
    sprite(9, 20, 0xF0, 0xF0, 0xF0);
    CHECK("diagonal false negative", overflow_after(20), 0);
}
static void test_skip_render(void) {
    scene(0);
    nes_bus_write(0x2006, 0); nes_bus_write(0x2006, 0);
    nes_bus_write(0x2001, 0x18);
    nes_skip_render = 1;
    nes_ppu_line(&machine.ppu, 0);
    nes_skip_render = 0;
    CHECK("v advances when rendering is skipped", machine.ppu.v, 0x1000);
}
static void test_pad(void) {
    boot(0, 0);
    machine.input = NES_A;
    nes_bus_write(0x4016, 1); nes_bus_write(0x4016, 0);
    CHECK("$4016 open bus, pressed", nes_bus_read(0x4016), 0x41);
    CHECK("$4016 open bus, released", nes_bus_read(0x4016), 0x40);
}

/* --- APU ------------------------------------------------------------- */
#define CPU_HZ 1789773u
static nes_apu_t *const apu = &machine.apu;
static void reg(unsigned r, uint8_t v) { nes_apu_write(apu, r - 0x4000, v); }
/* n quarter frames (240 Hz), one sample each */
static void quarters(unsigned n) {
    uint8_t s;
    while (n--) nes_apu_render(apu, &s, 1, 240);
}
static unsigned lfsr_after(unsigned state, unsigned steps, unsigned tap) {
    while (steps--) state = (state >> 1) | (((state ^ (state >> tap)) & 1u) << 14);
    return state;
}
static void test_noise(void) {
    uint8_t s;
    boot(0, 0);
    reg(0x4015, 8);
    reg(0x400E, 0x05);
    reg(0x400F, 0x08);
    CHECK("$400F keeps the noise period", apu->timer[3] + 1, 96);
    for (unsigned mode = 0; mode < 2; mode++) {
        boot(0, 0);
        reg(0x4015, 8);
        reg(0x400C, 0x3F);
        reg(0x400E, (uint8_t)(mode << 7)); /* period 4 */
        reg(0x400F, 0x08);
        nes_apu_render(apu, &s, 1, CPU_HZ / 4000); /* 4000 cycles, about */
        const unsigned cycles = CPU_HZ / (CPU_HZ / 4000);
        /* a step every 4 CPU cycles, the first one cycle in */
        CHECK(mode ? "noise short mode" : "noise period 4",
              apu->lfsr, lfsr_after(1, (cycles - 1) / 4 + 1, mode ? 6 : 1));
    }
    boot(0, 0);
    reg(0x4015, 8);
    reg(0x400C, 0x20); /* halt: the length never runs out */
    reg(0x400F, 0x18); /* length 2 */
    quarters(20);
    CHECK("noise length halt", nes_apu_read(apu) & 8, 8);
}
static void test_envelope(void) {
    boot(0, 0);
    reg(0x4015, 1);
    reg(0x4000, 0x02); /* decaying, divider period 3 */
    reg(0x4002, 0xFF);
    reg(0x4003, 0x09);
    quarters(1);
    CHECK("envelope starts at 15", apu->envelope[0], 15);
    quarters(3);
    CHECK("envelope steps every V+1 quarters", apu->envelope[0], 14);
    quarters(3);
    CHECK("envelope next step", apu->envelope[0], 13);
    reg(0x4003, 0x09);
    quarters(1);
    CHECK("$4003 restarts the envelope", apu->envelope[0], 15);
    reg(0x4000, 0x10); /* constant volume: the counter still runs */
    reg(0x4003, 0x09);
    quarters(3);
    CHECK("envelope runs under constant volume", apu->envelope[0], 13);
}
static uint16_t sweep_once(unsigned channel) {
    const unsigned base = 0x4000 + 4 * channel;
    boot(0, 0);
    reg(0x4015, 3);
    reg(base + 1, 0x89); /* on, period 0, negate, shift 1 */
    reg(base + 2, 0x00);
    reg(base + 3, 0x09); /* timer $100 */
    quarters(2);         /* one half frame */
    return apu->timer[channel];
}
static int silent(void) {
    uint8_t s[64];
    int all = 1;
    for (unsigned n = 0; n < 8; n++) {
        nes_apu_render(apu, s, sizeof s, 44100);
        for (unsigned i = 0; i < sizeof s; i++) all &= s[i] == 128;
    }
    return all;
}
static void test_sweep(void) {
    CHECK("pulse 1 sweeps down by one more", sweep_once(0), 0x7F);
    CHECK("pulse 2 sweeps down", sweep_once(1), 0x80);
    boot(0, 0);
    reg(0x4015, 1);
    reg(0x4000, 0xBF);
    reg(0x4001, 0x01); /* sweep off, shift 1, adding */
    reg(0x4002, 0x00);
    reg(0x4003, 0x0E); /* timer $600: target $900 */
    CHECK("target over $7FF mutes with the sweep off", silent(), 1);
    reg(0x4001, 0x08);
    CHECK("negate flag unmutes", silent(), 0);
}
static void test_triangle(void) {
    boot(0, 0);
    reg(0x4015, 4);
    reg(0x4008, 0x80); /* control set, reload value 0 */
    reg(0x400A, 0x40);
    reg(0x400B, 0x08);
    quarters(4);
    unsigned seq = apu->seq[2];
    quarters(4);
    CHECK("$4008=$80 halts the triangle", apu->seq[2], seq);
    boot(0, 0);
    reg(0x4015, 4);
    reg(0x4008, 0x04); /* four quarter frames */
    reg(0x400A, 0x41);
    reg(0x400B, 0x08);
    quarters(10);
    seq = apu->seq[2];
    CHECK("the triangle plays while the linear counter runs", seq != 0, 1);
    quarters(5);
    CHECK("the linear counter stops the triangle", apu->seq[2], seq);
}
static unsigned peak(unsigned noise, unsigned triangle) {
    uint8_t s[2048];
    unsigned max = 0;
    boot(0, 0);
    reg(0x4015, 0x0F);
    for (unsigned base = 0x4000; base < 0x4008; base += 4) {
        reg(base, 0xBF);
        reg(base + 1, 0x08);
        reg(base + 2, 0xFE);
        reg(base + 3, 0x08);
    }
    if (noise) {
        reg(0x400C, 0x3F);
        reg(0x400E, 0x06);
        reg(0x400F, 0x08);
    }
    if (triangle) { /* held on its first step, 15 */
        reg(0x4008, 0xFF);
        reg(0x400B, 0x08);
    }
    nes_apu_render(apu, s, sizeof s, 44100);
    for (unsigned i = 0; i < sizeof s; i++)
        if (s[i] > max) max = s[i];
    return max;
}
static void test_mixer(void) {
    CHECK("noise adds to two full pulses", peak(1, 0) > peak(0, 0), 1);
    CHECK("the triangle adds on top", peak(1, 1) > peak(1, 0), 1);
}

int main(void) {
    test_brk();
    test_unofficial();
    test_priority();
    test_ppu_ports();
    test_overflow();
    test_skip_render();
    test_pad();
    test_noise();
    test_envelope();
    test_sweep();
    test_triangle();
    test_mixer();
    printf("nes_fidelity: %d failure(s)\n", failures);
    return failures != 0;
}
