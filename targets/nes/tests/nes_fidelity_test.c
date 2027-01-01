/* Behaviour checks of the NES runtime against the NESdev Wiki's description
 * of the hardware (sprite priority, BRK, unofficial opcodes, PPU ports, APU
 * units).  No ROM: every program and picture is built here.  Prints one line
 * per failed check, exits nonzero if any. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nes.h"
#include "nes_native.h" /* the bus */
#include "nes_trace.h"

static int failures;
#define CHECK(what, got, want) check(what, (unsigned long)(got), (unsigned long)(want), __LINE__)
static void check(const char *what, unsigned long got, unsigned long want, int line) {
    if (got == want) return;
    printf("FAIL line %d: %s: got %#lx, want %#lx\n", line, what, got, want);
    failures++;
}

static uint8_t prg[32768];
static uint8_t prg64[65536];

/* trace hooks used by the hardware cases below */
static unsigned rec_rd_n, rec_wr_n;
static unsigned rec_rd_a[64], rec_rd_v[64], rec_wr_a[64], rec_wr_v[64];
static int hook_irq_pc = -1, hook_hijack_nmi;
static void tr_step(void *u, unsigned pc, unsigned op) {
    (void)u; (void)op;
    if (hook_irq_pc >= 0 && pc == (unsigned)hook_irq_pc) {
        machine.cpu.irq_line = 1;
        hook_irq_pc = -1;
    }
}
static void tr_rd(void *u, unsigned a, unsigned v) {
    (void)u;
    if (rec_rd_n < 64) { rec_rd_a[rec_rd_n] = a; rec_rd_v[rec_rd_n] = v; rec_rd_n++; }
}
static void tr_wr(void *u, unsigned a, unsigned v) {
    (void)u;
    if (rec_wr_n < 64) { rec_wr_a[rec_wr_n] = a; rec_wr_v[rec_wr_n] = v; rec_wr_n++; }
}
static void tr_interrupt(void *u, unsigned vector) {
    (void)u; (void)vector;
    if (hook_hijack_nmi) { machine.cpu.nmi_edge = 1; hook_hijack_nmi = 0; }
}
static void trace_reset(void) {
    memset(&nes_trace, 0, sizeof nes_trace);
    nes_trace.step = tr_step;
    nes_trace.rd = tr_rd;
    nes_trace.wr = tr_wr;
    nes_trace.interrupt = tr_interrupt;
    rec_rd_n = rec_wr_n = 0;
    hook_irq_pc = -1;
    hook_hijack_nmi = 0;
}
static void put_code(uint16_t addr, const uint8_t *bytes, unsigned n) {
    if (addr >= 0x8000u) memcpy(prg + (addr - 0x8000u), bytes, n);
}
static void set_vec(uint16_t at, uint16_t target) {
    const unsigned off = at - 0x8000u;
    prg[off] = (uint8_t)target;
    prg[off + 1] = (uint8_t)(target >> 8);
}
static int seen_write(unsigned addr, unsigned value) {
    for (unsigned i = 0; i < rec_wr_n; i++)
        if (rec_wr_a[i] == addr && rec_wr_v[i] == value) return 1;
    return 0;
}
static int seen_read(unsigned addr, unsigned value) {
    for (unsigned i = 0; i < rec_rd_n; i++)
        if (rec_rd_a[i] == addr && rec_rd_v[i] == value) return 1;
    return 0;
}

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
/* what the CPU sees, on CPU time: no sound rendered */
static void cpu_time(unsigned cycles) {
    while (cycles) {
        const unsigned run = cycles < 113u ? cycles : 113u;
        nes_apu_line(apu, run);
        cycles -= run;
    }
}
static void test_frame_sequencer(void) {
    boot(0, 0);
    reg(0x4015, 1);
    reg(0x4003, 0x18); /* length 2 */
    cpu_time(14913);
    CHECK("one half frame", nes_apu_read(apu), 1);
    cpu_time(14916);
    CHECK("the fourth step ends it: no IRQ yet", apu->frame_irq, 1);
    CHECK("$4015 reports the IRQ and the length ran out", nes_apu_read(apu), 0x40);
    CHECK("reading acknowledges", nes_apu_read(apu), 0);
    cpu_time(29830);
    CHECK("the IRQ comes back each sequence", apu->frame_irq, 1);
    nes_bus_write(0x4017, 0x40);
    CHECK("inhibit clears the flag", apu->frame_irq, 0);
    cpu_time(60000);
    CHECK("and keeps it clear", apu->frame_irq, 0);
    reg(0x4003, 0x18);
    nes_bus_write(0x4017, 0x80);
    CHECK("five steps clock at once", apu->cpu_length[0], 1);
    CHECK("no IRQ with five steps", apu->frame_irq, 0);
    nes_bus_write(0x4017, 0x00);
    nes_frame();
    nes_frame();
    CHECK("the frame loop drives the IRQ line", machine.cpu.irq_line & NES_IRQ_APU, NES_IRQ_APU);
    nes_bus_read(0x4015);
    CHECK("and the read drops it", machine.cpu.irq_line, 0);
}
static void test_dmc(void) {
    boot(0, 0);
    nes_bus_write(0x4017, 0x40);
    nes_bus_write(0x4010, 0x80); /* IRQ, 428 cycles a bit */
    nes_bus_write(0x4011, 64);
    nes_bus_write(0x4012, 0);
    nes_bus_write(0x4013, 1);    /* 17 bytes */
    nes_bus_write(0x4015, 0x10);
    CHECK("one byte fetched at once", apu->dmc_left, 16);
    CHECK("$4015 reports bytes left", nes_apu_read(apu), 0x10);
    nes_frame();
    CHECK("still playing after a frame", apu->dmc_irq, 0);
    nes_frame();
    nes_frame();
    CHECK("the end of the sample raises the IRQ", machine.cpu.irq_line, NES_IRQ_APU);
    CHECK("the output unit moved the level", apu->dmc_level != 64, 1);
    CHECK("$4015 reports it without acknowledging", nes_apu_read(apu), 0x80);
    CHECK("still set", apu->dmc_irq, 1);
    nes_bus_write(0x4015, 0);
    CHECK("a $4015 write acknowledges", machine.cpu.irq_line, 0);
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

/* --- interrupt polling, indexed dummy reads and RMW writes ------------ */
static void boot_irq_handler(void) {
    const uint8_t inc[] = { 0xE6, 0x10, 0x40 }; /* INC $10; RTI */
    put_code(0x9000, inc, sizeof inc);
}
static void test_irq_i_timing(void) {
    const uint8_t cli_code[] = { 0x58, 0xEA, 0xEA };
    boot(cli_code, sizeof cli_code);
    boot_irq_handler();
    trace_reset();
    machine.cpu.p = NES_P_I | NES_P_U;
    machine.cpu.pc = 0x8000;
    machine.cpu.irq_line = 1;
    step();
    CHECK("CLI executes", machine.cpu.pc, 0x8001);
    CHECK("CLI does not take IRQ immediately", machine.ram[0x10], 0);
    step();
    CHECK("CLI runs one instruction before IRQ", machine.cpu.pc, 0x8002);
    CHECK("CLI IRQ still pending", machine.ram[0x10], 0);
    step();
    CHECK("CLI takes IRQ after next instruction", machine.cpu.pc, 0x9000);
    step();
    CHECK("CLI IRQ handler runs", machine.ram[0x10], 1);
    CHECK("CLI IRQ handler entered", machine.cpu.pc, 0x9002);

    const uint8_t sei_code[] = { 0x78, 0xEA, 0xEA };
    boot(sei_code, sizeof sei_code);
    boot_irq_handler();
    trace_reset();
    machine.cpu.p = NES_P_U;
    machine.cpu.pc = 0x8000;
    machine.cpu.irq_line = 0;
    hook_irq_pc = 0x8000; /* IRQ line arrives during SEI */
    step();
    CHECK("SEI executes", machine.cpu.pc, 0x8001);
    CHECK("SEI sets I", (machine.cpu.p & NES_P_I) != 0, 1);
    step();
    CHECK("SEI takes IRQ with old I clear", machine.cpu.pc, 0x9000);
    step();
    CHECK("SEI IRQ handler runs", machine.ram[0x10], 1);

    const uint8_t plp_code[] = { 0x28, 0xEA, 0xEA };
    boot(plp_code, sizeof plp_code);
    boot_irq_handler();
    trace_reset();
    machine.cpu.p = NES_P_I | NES_P_U;
    machine.cpu.s = 0xFC;
    machine.ram[0x1FD] = NES_P_U; /* PLP clears I */
    machine.cpu.pc = 0x8000;
    machine.cpu.irq_line = 1;
    step();
    CHECK("PLP executes", machine.cpu.pc, 0x8001);
    step();
    CHECK("PLP runs one instruction before IRQ", machine.cpu.pc, 0x8002);
    step();
    CHECK("PLP takes IRQ after next instruction", machine.cpu.pc, 0x9000);

    boot(plp_code, sizeof plp_code);
    boot_irq_handler();
    trace_reset();
    machine.cpu.p = NES_P_U;
    machine.cpu.s = 0xFC;
    machine.ram[0x1FD] = NES_P_I | NES_P_U; /* PLP sets I */
    machine.cpu.pc = 0x8000;
    machine.cpu.irq_line = 0;
    hook_irq_pc = 0x8000; /* line arrives during PLP while old I is clear */
    step();
    CHECK("PLP sets I", (machine.cpu.p & NES_P_I) != 0, 1);
    step();
    CHECK("PLP takes IRQ with old I clear", machine.cpu.pc, 0x9000);
}

static void test_interrupt_hijack(void) {
    const uint8_t brk_code[] = { 0x00, 0xFF };
    boot(brk_code, sizeof brk_code);
    set_vec(0xFFFA, 0x9100);
    set_vec(0xFFFE, 0x9000);
    put_code(0x9100, (const uint8_t[]){ 0x40 }, 1);
    trace_reset();
    machine.cpu.p = NES_P_U;
    machine.cpu.s = 0xFD;
    machine.cpu.pc = 0x8000;
    hook_hijack_nmi = 1;
    step();
    CHECK("NMI hijacks BRK vector", machine.cpu.pc, 0x9100);
    CHECK("BRK hijack keeps B set", machine.ram[0x1FB] & 0x30, 0x30);
    CHECK("BRK hijack consumes NMI", machine.cpu.nmi_edge, 0);
    CHECK("BRK hijack sets I", (machine.cpu.p & NES_P_I) != 0, 1);

    const uint8_t nop_code[] = { 0xEA };
    boot(nop_code, sizeof nop_code);
    set_vec(0xFFFA, 0x9100);
    set_vec(0xFFFE, 0x9000);
    put_code(0x9100, (const uint8_t[]){ 0x40 }, 1);
    trace_reset();
    machine.cpu.p = NES_P_U;
    machine.cpu.s = 0xFD;
    machine.cpu.pc = 0x8000;
    machine.cpu.irq_line = 1;
    hook_hijack_nmi = 1;
    step();
    CHECK("NMI hijacks IRQ vector", machine.cpu.pc, 0x9100);
    CHECK("IRQ hijack keeps B clear", machine.ram[0x1FB] & 0x10, 0);
    CHECK("IRQ hijack consumes NMI", machine.cpu.nmi_edge, 0);
}

static void test_dummy_indexed_reads(void) {
    /* LDA $3FFE,X with X=4: dummy read at $3F02 ($2002 mirror) then $4002 */
    const uint8_t absx[] = { 0xBD, 0xFE, 0x3F };
    boot(absx, sizeof absx);
    trace_reset();
    machine.ppu.status = 0x80;
    machine.ppu.w = 1;
    machine.ppu.open_bus = 0;
    machine.cpu.x = 4;
    machine.cpu.pc = 0x8000;
    step();
    CHECK("dummy read clears $2002 vblank", machine.ppu.status & 0x80, 0);
    CHECK("dummy read resets $2002 latch", machine.ppu.w, 0);

    boot(absx, sizeof absx);
    trace_reset();
    memset(machine.ppu.nametable, 0, 2048);
    machine.ppu.nametable[0] = 0x77;
    machine.ppu.v = 0x2000;
    machine.ppu.ctrl = 0;
    machine.ppu.buffer = 0;
    machine.cpu.x = 9; /* dummy $3F07 -> $2007 mirror, actual $4007 */
    machine.cpu.pc = 0x8000;
    step();
    CHECK("dummy read increments $2007 v", machine.ppu.v, 0x2001);
    CHECK("dummy read fills $2007 buffer", machine.ppu.buffer, 0x77);
    CHECK("actual indexed read result", machine.cpu.a, 0);

    /* STA $3FFE,X with X=4: indexed stores always dummy-read the partial address */
    const uint8_t stax[] = { 0x9D, 0xFE, 0x3F };
    boot(stax, sizeof stax);
    trace_reset();
    machine.ppu.status = 0x80;
    machine.ppu.w = 1;
    machine.cpu.x = 4;
    machine.cpu.a = 0;
    machine.cpu.pc = 0x8000;
    step();
    CHECK("store dummy read clears $2002 vblank", machine.ppu.status & 0x80, 0);
    CHECK("store dummy read resets $2002 latch", machine.ppu.w, 0);

    /* LDA ($F0),Y: pointer $40F4 + Y=$21 -> dummy $4015, actual $4115 */
    const uint8_t izy[] = { 0xB1, 0xF0 };
    boot(izy, sizeof izy);
    trace_reset();
    machine.ram[0xF0] = 0xF4;
    machine.ram[0xF1] = 0x40;
    machine.cpu.y = 0x21;
    machine.cpu.pc = 0x8000;
    machine.apu.cpu_length[0] = 1;
    step();
    CHECK("dummy read reaches $4015", seen_read(0x4015, 1), 1);
    CHECK("dummy $4015 result is discarded", machine.cpu.a, 0);
}

static void test_rmw_double_write(void) {
    /* INC $2004: OAMDATA read, write old, write new -> OAMADDR advances twice */
    const uint8_t code[] = { 0xEE, 0x04, 0x20 };
    boot(code, sizeof code);
    trace_reset();
    machine.ppu.oam_addr = 0;
    machine.oam[0] = 0x10;
    machine.oam[1] = 0x00;
    machine.cpu.pc = 0x8000;
    step();
    CHECK("RMW register old write", machine.oam[0], 0x10);
    CHECK("RMW register new write", machine.oam[1], 0x11);
    CHECK("RMW register two OAM writes", machine.ppu.oam_addr, 2);
    CHECK("RMW trace old value write", seen_write(0x2004, 0x10), 1);
    CHECK("RMW trace new value write", seen_write(0x2004, 0x11), 1);

    /* INC $8000 on a UxROM board: old then new both reach the mapper */
    memset(prg64, 0xEA, sizeof prg64);
    prg64[0x0000] = 0x02; /* bank 0 byte at $8000 */
    prg64[0xC000] = 0xEE; prg64[0xC001] = 0x00; prg64[0xC002] = 0x80;
    nes_init(prg64, sizeof prg64, 0, 0, 0);
    trace_reset();
    machine.cpu.p = NES_P_U;
    machine.cpu.pc = 0xC000;
    step();
    CHECK("RMW mapper final bank is new value", machine.cpu.bank, 3);
    CHECK("RMW mapper bank base is new value", machine.cpu.bank_base, 0xC000);
    {
        int old_seen = 0, new_seen = 0;
        for (unsigned i = 0; i < rec_wr_n; i++) {
            if (rec_wr_a[i] != 0x8000) continue;
            if (rec_wr_v[i] == 0x02) old_seen = 1;
            if (rec_wr_v[i] == 0x03) new_seen = 1;
        }
        CHECK("RMW mapper old bank write", old_seen, 1);
        CHECK("RMW mapper new bank write", new_seen, 1);
    }
}

/* NESdev CPU/PPU_rendering: a PAL frame is 312 lines of 106.5625 CPU cycles,
 * vblank from line 241 to the pre-render line 311; APU_Noise, APU_Frame_Counter:
 * the 2A07's noise periods, quarter frames every 8313 cycles */
static void test_pal(void) {
    const uint8_t code[] = { 0x4C, 0x00, 0x80 }; /* JMP $8000 */
    boot(code, sizeof code);
    nes_set_pal(1);
    const uint32_t at = machine.cpu.cycles;
    for (unsigned i = 0; i < 16; i++) nes_frame();
    const uint32_t spent = machine.cpu.cycles - at; /* 16 * 33247.5 */
    CHECK("PAL frame length", spent >= 531960 && spent < 531964, 1);
    machine.ppu.status |= 0x80;
    nes_ppu_line(&machine.ppu, 261);
    CHECK("PAL line 261 keeps vblank", machine.ppu.status & 0x80, 0x80);
    nes_ppu_line(&machine.ppu, 311);
    CHECK("PAL pre-render line clears vblank", machine.ppu.status & 0x80, 0);
    reg(0x400E, 0x02);
    CHECK("PAL noise period", apu->timer[3] + 1, 14);
    nes_set_pal(0);
    reg(0x400E, 0x02);
    CHECK("NTSC noise period", apu->timer[3] + 1, 16);
}

/* NESdev PPU_palettes, backdrop override: with rendering off and v in
 * $3F00-$3FFF the palette entry at v is drawn */
static unsigned first_pixel;
static void take_row(void *host, unsigned line, const uint16_t *pixels) {
    (void)host;
    if (line == 0) first_pixel = pixels[0];
}
static unsigned forced_blank(uint8_t low) {
    nes_bus_write(0x2006, 0x3F);
    nes_bus_write(0x2006, low);
    nes_ppu_line(&machine.ppu, 0);
    return first_pixel;
}
static void poke(uint8_t low, uint8_t v) {
    nes_bus_write(0x2006, 0x3F);
    nes_bus_write(0x2006, low);
    nes_bus_write(0x2007, v);
}
static void test_backdrop_override(void) {
    boot(0, 0);
    machine.row = take_row;
    poke(0x00, 0x0F);
    poke(0x05, 0x16);
    poke(0x04, 0x21);
    nes_bus_write(0x2006, 0x20);
    nes_bus_write(0x2006, 0x00);
    nes_ppu_line(&machine.ppu, 0);
    const unsigned backdrop = first_pixel;
    const unsigned at5 = forced_blank(0x05);
    CHECK("v at $3F05 overrides the backdrop", at5 != backdrop, 1);
    CHECK("v at $3F04 shows its unused entry", forced_blank(0x04) != backdrop, 1);
    CHECK("$3F10 mirrors $3F00", forced_blank(0x10), backdrop);
    machine.row = 0;
}

/* the bank register of a 32 KiB UxROM and of one whose bank count is not a power of two */
static void test_uxrom_sizes(void) {
    static uint8_t image[3 * 16384];
    for (unsigned banks = 2; banks <= 3; banks++) {
        for (unsigned b = 0; b < banks; b++) memset(image + b * 16384u, 0x40 + b, 16384);
        nes_mapper = 2;
        nes_init(image, banks * 16384u, 0, 0, 1);
        check("UxROM first bank at power-on", nes_bus_read(0x8000), 0x40, __LINE__);
        nes_bus_write(0x8000, 1);
        check("UxROM bank 1", nes_bus_read(0x8000), 0x41, __LINE__);
        check("UxROM last bank fixed", nes_bus_read(0xC000), 0x40 + banks - 1, __LINE__);
        nes_bus_write(0x8000, 3);   /* past the end: 1 of 2 banks, 0 of 3 */
        check("UxROM bank out of range", nes_bus_read(0x8000), banks == 2 ? 0x41 : 0x40, __LINE__);
    }
    nes_mapper = 0;
}

int main(void) {
    test_pal();
    test_backdrop_override();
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
    test_irq_i_timing();
    test_interrupt_hijack();
    test_dummy_indexed_reads();
    test_rmw_double_write();
    test_uxrom_sizes();
    test_frame_sequencer();
    test_dmc();
    printf("nes_fidelity: %d failure(s)\n", failures);
    return failures != 0;
}
