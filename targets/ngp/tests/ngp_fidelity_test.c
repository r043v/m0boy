/* Neo Geo Pocket fidelity cases written from the references: the TLCS-900/H
 * book (ADC/SBC, MULA, HALT, EI), the TMP95C061 data sheet (micro-DMA,
 * timer clocks) and the K2GE notes (compat palette, SYSFONTSET). */
#include "ngp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern uint32_t ngp_irq_count, ngp_vint_count;
static unsigned failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "failed: %s (line %d)\n", #c, __LINE__); failures++; } } while (0)

static uint8_t rom[0x10000], bios[NGP_BIOS_BYTES];

static void boot(void) {
    memset(rom, 0, sizeof rom);
    rom[0x23] = 0x10;
    machine.bios = bios;
    ngp_load_rom(rom, sizeof rom);
    ngp_bios_install();
    ngp_reset();
    machine.cpu.sr &= 0x8FFF;   /* mask 0 */
}

/* the instructions at 0x4000, `count` of them run */
static void run(const uint8_t *code, unsigned n, unsigned count) {
    memcpy(machine.ram, code, n);
    machine.cpu.pc = 0x4000;
    while (count--) ngp_step();
}
#define RUN(count, ...) do { static const uint8_t c_[] = { __VA_ARGS__ }; run(c_, sizeof c_, count); } while (0)

static void carry(void) {
    boot();
    machine.cpu.sr |= 0x01;
    ngp_code_b_set(0xE0, 0xFF);                    /* A */
    RUN(1, 0xC9, 0xC9, 0xFF);                      /* ADC A,0xFF: FF+FF+1 */
    CHECK(ngp_code_b(0xE0) == 0xFF && (machine.cpu.sr & 1));
    machine.cpu.sr |= 0x01;
    ngp_code_b_set(0xE0, 0x00);
    RUN(1, 0xC9, 0xCB, 0xFF);                      /* SBC A,0xFF: 0-FF-1 */
    CHECK(ngp_code_b(0xE0) == 0x00 && (machine.cpu.sr & 1) && (machine.cpu.sr & 0x40));
    machine.cpu.sr |= 0x01;
    ngp_code_l_set(0xE0, 5);
    RUN(1, 0xE8, 0xC9, 0xFF, 0xFF, 0xFF, 0xFF);    /* ADC XWA,-1 */
    CHECK(ngp_code_l(0xE0) == 5 && (machine.cpu.sr & 1));
}

static void mula(void) {
    boot();
    ngp_code_l_set(0xE8, 0x4100);                  /* XDE */
    ngp_code_l_set(0xEC, 0x4200);                  /* XHL */
    ngp_write16(0x4100, 3);
    ngp_write16(0x4200, 5);
    ngp_code_l_set(0xE0, 100);
    machine.cpu.sr |= 0x03;                        /* N, C */
    RUN(1, 0xD8, 0x19);                            /* MULA XWA */
    CHECK(ngp_code_l(0xE0) == 115);
    CHECK(ngp_code_l(0xEC) == 0x41FE);
    CHECK((machine.cpu.sr & 0x03) == 0x03);
}

static void vector(unsigned index, uint32_t to) { ngp_write32(NGP_IRQ_TABLE + index * 4, to); }

static void halt(void) {
    boot();
    static const uint8_t code[] = { 0x05, 0x68, 0xFD };   /* HALT; JR back */
    memcpy(machine.ram, code, sizeof code);
    machine.ram[0x100] = 0x07;                             /* RETI */
    vector(NGP_INT_VBLANK, 0x4100);
    ngp_write(0x71, 0x04);
    machine.cpu.pc = 0x4000;
    ngp_vint_count = 0;
    for (int i = 0; i < 3; i++) ngp_run_frame();
    CHECK(ngp_vint_count >= 2);

    /* EI 1 accepts a level 1 request */
    boot();
    machine.cpu.sr = (uint16_t)((machine.cpu.sr & 0x8FFF) | 0x1000);
    vector(NGP_INT_VBLANK, 0x4100);
    ngp_write(0x71, 0x01);
    machine.cpu.pc = 0x4000;
    ngp_set_int(NGP_INT_VBLANK, 1);
    CHECK(machine.cpu.pc == 0x4100);
}

static void swi(void) {
    boot();
    vector(0, 0x4100);                             /* SWI3 */
    const uint16_t sr = machine.cpu.sr;
    RUN(1, 0xFB);
    CHECK(machine.cpu.pc == 0x4100 && machine.cpu.sr == sr && machine.cpu.gpr[3] == 0x6C00 - 6);
}

static void micro_dma(void) {
    boot();
    /* LDC DMAC1,WA and LDC DMAM1,A: the odd channels */
    ngp_code_w_set(0xE0, 0x1234);
    RUN(1, 0xD8, 0x2E, 0x24);
    CHECK(machine.dma_c[1] == 0x1234);
    ngp_code_b_set(0xE0, 0x08);
    RUN(1, 0xC9, 0x2E, 0x26);
    CHECK(machine.dma_m[1] == 0x08);
    /* a count of 0 is 65536 */
    machine.hdma_vector[0] = 0x10;
    machine.dma_c[0] = 0; machine.dma_m[0] = 0x08; /* source increments */
    machine.dma_s[0] = 0x4100; machine.dma_d[0] = 0x4200;
    machine.ram[0x100] = 0x5A;
    ngp_test_int_hdma(NGP_INT_TIMER0, 0x10);
    CHECK(machine.ram[0x200] == 0x5A && machine.dma_c[0] == 0xFFFF);
    CHECK(machine.dma_stall == 16);                 /* 8 states */
    machine.dma_s[0] = 0x200000; machine.dma_d[0] = 0x4201; machine.dma_m[0] = 0x09; /* a word, cartridge to odd RAM */
    machine.dma_stall = 0;
    ngp_test_int_hdma(NGP_INT_TIMER0, 0x10);
    CHECK(machine.dma_stall == 24);
    const uint64_t before = machine.cyc;
    ngp_tick(2);
    CHECK(machine.cyc - before == 26 && !machine.dma_stall);
    /* under DI (mask 7) the request is held, and EI grants one transfer */
    boot();
    machine.hdma_vector[0] = 0x10;
    machine.dma_c[0] = 5; machine.dma_m[0] = 0x14;
    machine.cpu.sr |= 0x7000;
    ngp_test_int_hdma(NGP_INT_TIMER0, 0x10);
    ngp_test_int_hdma(NGP_INT_TIMER0, 0x10);
    CHECK(machine.dma_c[0] == 5 && ngp_read(0x7C) == 0x10);
    RUN(1, 0x06, 0x00);                            /* EI 0 */
    CHECK(machine.dma_c[0] == 4 && machine.dma_s[0] == 1 && !machine.int_pending[NGP_INT_TIMER0]);
    /* the end interrupt obeys INTETC01 and the mask */
    boot();
    vector(NGP_INT_DMA0, 0x4100);
    machine.hdma_vector[0] = 0x10;
    machine.dma_c[0] = 1; machine.dma_m[0] = 0x14; /* count only */
    machine.cpu.sr |= 0x6000;                      /* mask 6: micro-DMA only */
    ngp_write(0x79, 0x03);
    machine.cpu.pc = 0x4000;
    ngp_test_int_hdma(NGP_INT_TIMER0, 0x10);
    CHECK(machine.cpu.pc == 0x4000 && machine.int_pending[NGP_INT_DMA0]);
    machine.cpu.sr &= 0x8FFF;
    ngp_check_pending();
    CHECK(machine.cpu.pc == 0x4100 && ((machine.cpu.sr >> 12) & 7) == 4);
}

/* matches of timer `t` over a second, counted by a micro-DMA channel */
static uint32_t matches(unsigned t, uint8_t mode, uint8_t threshold) {
    boot();
    machine.cpu.sr |= 0x6000;   /* the micro-DMA still runs */
    ngp_write(0x22 + (t < 2 ? t : t + 2), threshold);
    ngp_write(t < 2 ? 0x24 : 0x28, (uint8_t)(mode << ((t & 1) * 2)));
    ngp_write(0x20, (uint8_t)(0x80 | (1u << t)));
    machine.hdma_vector[0] = (uint8_t)(0x10 + t);
    machine.dma_m[0] = 0x14;
    machine.dma_c[0] = 0;
    const uint64_t start = machine.cyc;     /* the transfers' own time counts too */
    while (machine.cyc - start < 6144000) {
        machine.v_int = 0;
        ngp_tick(8);
    }
    return machine.dma_s[0];
}

/* one match of slack: the ticks of a frame's last step are not counted */
#define NEAR(a, b) ((a) + 1 >= (b) && (a) <= (b))
static void timers(void) {
    CHECK(NEAR(matches(3, 1, 0x62), 6144000 / (128 * 0x62)));   /* T1: the sound tick, ~490/s */
    CHECK(NEAR(matches(0, 1, 100), 6144000 / (128 * 100)));
    CHECK(NEAR(matches(0, 2, 100), 6144000 / (512 * 100)));     /* T4 */
    CHECK(NEAR(matches(1, 3, 1), 6144000 / 32768));             /* T256 */
    CHECK(NEAR(matches(2, 1, 100), 6144000 / (128 * 100)));
    CHECK(NEAR(matches(0, 1, 0), 6144000 / (128 * 256)));       /* TREG=0 is 256 */
}

/* matches of interrupt INTTn over a second, the pair's mode and clock in `mod` */
static uint32_t pair_matches(unsigned n, unsigned mod, uint8_t low, uint8_t high) {
    boot();
    machine.cpu.sr |= 0x6000;
    const unsigned pair = n / 2;
    ngp_write(pair ? 0x26 : 0x22, low);
    ngp_write(pair ? 0x27 : 0x23, high);
    ngp_write(pair ? 0x28 : 0x24, (uint8_t)mod);
    ngp_write(0x20, (uint8_t)(0x80 | 3u << (2 * pair)));
    machine.hdma_vector[0] = (uint8_t)(0x10 + n);
    machine.dma_m[0] = 0x14;
    machine.dma_c[0] = 0;
    const uint64_t start = machine.cyc;
    while (machine.cyc - start < 6144000) {
        machine.v_int = 0;
        ngp_tick(8);
    }
    return machine.dma_s[0];
}

static void timer_modes(void) {
    CHECK(NEAR(pair_matches(1, 0x41, 0x34, 0x02), 6144000 / (128 * 0x234)));  /* 16 bits: INTT1 at TREG1:TREG0 */
    CHECK(pair_matches(0, 0x41, 0x34, 0x02) == 0);                           /* and no INTT0 */
    CHECK(NEAR(pair_matches(3, 0x41, 0x00, 0x01), 6144000 / (128 * 256)));
    CHECK(NEAR(pair_matches(1, 0x81, 10, 40), 6144000 / (128 * 40)));        /* PPG: period TREG1 */
    CHECK(NEAR(pair_matches(0, 0x81, 10, 40), 6144000 / (128 * 40)));        /* duty TREG0, once a period */
    CHECK(NEAR(pair_matches(2, 0xD1, 10, 40), (6144000 / 128 + 62) / 63));     /* PWM: wraps at 2^6 - 1 */
}

/* the raster line on which the first V-INT of a frame arrives with a window ending at `bottom` */
static unsigned vint_line(uint8_t top, uint8_t height) {
    boot();
    machine.cpu.sr |= 0x6000;
    ngp_write(0x8000, 0x80);
    ngp_write(0x8003, top);
    ngp_write(0x8005, height);
    machine.hdma_vector[0] = 0x0B;
    machine.dma_m[0] = 0x14;
    machine.dma_c[0] = 0;
    while (!machine.dma_s[0]) {
        machine.v_int = 0;
        ngp_tick(8);
    }
    return machine.gfx.raster_line;
}

/* the clock after `n` seconds, in steps the 32-bit cycle counter can hold */
static void pass_seconds(uint32_t n) {
    while (n) {
        const uint32_t step = n < 600 ? n : 600;
        machine.cyc += step * 6144000u;
        ngp_rtc_sync();
        n -= step;
    }
}

static void vint_window_and_rtc(void) {
    CHECK(vint_line(0, 0xFF) == 152);
    CHECK(vint_line(10, 90) == 100);

    boot();
    CHECK(ngp_read(0x95) == 0x00 && ngp_read(0x96) == 0x00);
    pass_seconds(61);
    CHECK(ngp_read(0x95) == 0x01 && ngp_read(0x96) == 0x01);
    pass_seconds(31 * 86400 - 61);                                     /* into February */
    CHECK(ngp_read(0x92) == 0x02 && ngp_read(0x93) == 0x01 && ngp_read(0x94) == 0x00);
    CHECK(ngp_read(0x97) == 0x00);                                     /* 2026-02-01 is a Sunday */
}

static void compat_palette(void) {
    boot();
    ngp_gfx_t *g = &machine.gfx;
    g->k2ge_mode = 0x80;
    g->scrp1plt[0] = 2; g->scrp1plt[3] = 2;
    g->character_ram[16] = 0x55; g->character_ram[17] = 0x55;   /* tile 1: colour 1 */
    for (unsigned i = 0; i < 32; i++) { g->scroll_vram[i * 2] = 1; g->scroll_vram[i * 2 + 1] = i ? 0x20 : 0; }
    ngp_write16(0x83A0 + 2 * 2, 0x00F);                         /* P.C 0, level 2: red */
    ngp_write16(0x83A0 + 2 * 10, 0x0F0);                        /* P.C 1, level 2: green */
    g->raster_line = 0;
    ngp_gfx_line();
    CHECK(ngp_frame()[0] == 0xF800);
    CHECK(ngp_frame()[8] == 0x07E0);
}

static void font(void) {
    boot();
    memset(machine.gfx.character_ram, 0xEE, sizeof machine.gfx.character_ram);
    ngp_code_b_set(0x30, 0x30);                  /* RA3: set pixels 3, clear 0 */
    machine.cpu.pc = 0xFF8D8A;
    ngp_step();
    const uint8_t *c = machine.gfx.character_ram;
    unsigned lit = 0, i;
    for (i = 0; i < 16; i++) { CHECK(c[0x20 * 16 + i] == 0); lit |= c['A' * 16 + i]; }
    CHECK(lit != 0);
    for (i = 0; i < 16; i++) CHECK(c['A' * 16 + 14 + (i & 1)] == 0);   /* the glyph's blank last row */
    for (i = 0x1000; i < 0x2000; i++) if (c[i] != 0xEE) break;
    CHECK(i == 0x2000);
}

static uint8_t saved[0x10000];
static unsigned at;
static void put(void *x, const void *d, uint32_t n) { (void)x; memcpy(saved + at, d, n); at += n; }
static int get(void *x, void *d, uint32_t n) { (void)x; memcpy(d, saved + at, n); at += n; return 1; }

static void flash(void) {
    boot();
    machine.flash_dirty[0] = 1u << 2;
    rom[2 * NGP_FLASH_BLOCK] = 0x42;
    at = 0;
    ngp_flash_io(NULL, put, NULL);
    const uint32_t bytes = at;
    memset(machine.flash_dirty, 0, sizeof machine.flash_dirty);   /* a fresh start */
    rom[2 * NGP_FLASH_BLOCK] = 0;
    CHECK(ngp_flash_size_ok(bytes));
    CHECK(!ngp_flash_size_ok(bytes - 1));
    at = 0;
    ngp_flash_io(NULL, NULL, get);
    CHECK(rom[2 * NGP_FLASH_BLOCK] == 0x42);
}

/* a flash command on the chip at `base` */
static void command(uint32_t base, uint8_t op) {
    ngp_write(base + 0x5555, 0xAA);
    ngp_write(base + 0x2AAA, 0x55);
    ngp_write(base + 0x5555, op);
}

static void erase(uint32_t base, uint32_t at) {
    command(base, 0x80);
    ngp_write(base + 0x5555, 0xAA);
    ngp_write(base + 0x2AAA, 0x55);
    ngp_write(at, 0x30);
}

/* the blocks of the chip: 64 KiB, then 32 + 8 + 8 + 16 at its top */
static void flash_blocks(void) {
    static uint8_t cart[0x100000];
    boot();
    machine.rom = cart;
    machine.rom_size = sizeof cart;                /* 8 Mbit */
    memset(cart, 0x0F, sizeof cart);
    erase(0x200000, 0x212345);
    CHECK(cart[0x10000] == 0xFF && cart[0x1FFFF] == 0xFF && cart[0x0FFFF] == 0x0F && cart[0x20000] == 0x0F);
    erase(0x200000, 0x2F1234);
    CHECK(cart[0xF0000] == 0xFF && cart[0xF7FFF] == 0xFF && cart[0xF8000] == 0x0F);
    CHECK(ngp_flash_erase_block(0, 17));           /* the second 8 KiB */
    CHECK(cart[0xF9FFF] == 0x0F && cart[0xFA000] == 0xFF && cart[0xFBFFF] == 0xFF && cart[0xFC000] == 0x0F);
    CHECK(!ngp_flash_erase_block(0, 19) && !ngp_flash_erase_block(1, 0));
    command(0x200000, 0xA0);
    ngp_write(0x220000, 0x35);                     /* programming clears bits only */
    CHECK(cart[0x20000] == 0x05);
    command(0x200000, 0x90);                       /* identification: Toshiba, 8 Mbit */
    CHECK(ngp_read(0x200000) == 0x98 && ngp_read(0x200001) == 0x2C && ngp_read(0x200002) == 0);
    CHECK(ngp_peek(0x200000) == 0x0F);
    ngp_write(0x200000, 0xF0);
    CHECK(ngp_read(0x200000) == 0x0F && !machine.flash_status);
    command(0x200000, 0x80);                       /* the whole chip */
    command(0x200000, 0x10);
    CHECK(cart[0] == 0xFF && cart[0x20000] == 0xFF && cart[sizeof cart - 1] == 0xFF);
}

/* a 440 Hz square on the left only, one second */
static void sound(void) {
    boot();
    static int16_t out[800 * 2];
    ngp_audio(out, 736, 44100);
    const unsigned n = 3072000 / (32 * 440);
    ngp_psg_write_left((uint8_t)(0x80 | (n & 15)));
    ngp_psg_write_left((uint8_t)(n >> 4));
    ngp_psg_write_left(0x90);
    ngp_psg_write_right(0x9F);
    for (unsigned ch = 1; ch < 4; ch++) {
        ngp_psg_write_left((uint8_t)(0x9F + ch * 0x20));
        ngp_psg_write_right((uint8_t)(0x9F + ch * 0x20));
    }
    ngp_dac_write_left(128);
    ngp_dac_write_right(128);
    ngp_audio(out, 800, 44100);                        /* drop what the earlier cases left */
    ngp_audio(out, 800, 44100);
    ngp_audio(out, 800, 44100);
    unsigned edges = 0, right = 0;
    int last = 0;
    for (unsigned frame = 0; frame < 60; frame++) {
        machine.psg_runtime += 102400;                 /* a sixtieth of a second */
        ngp_audio(out, 735, 44100);
        for (unsigned i = 0; i < 735; i++) {
            const int up = out[2 * i] > 0;
            if (up != last) edges++;
            last = up;
            if (out[2 * i + 1]) right++;
        }
    }
    CHECK(edges > 860 && edges < 900);
    CHECK(!right);
}

int main(void) {
    carry(); mula(); halt(); swi(); micro_dma(); timers(); timer_modes(); vint_window_and_rtc(); compat_palette(); font(); flash(); flash_blocks(); sound();
    if (failures) { fprintf(stderr, "%u failures\n", failures); return 1; }
    puts("ngp fidelity: ok");
    return 0;
}
