/* Bus mirrors, WRAM port and 65C816 interrupt stack frames. */
#include "../targets/snes/runtime/snes.h"
#include "../targets/snes/runtime/snes_header.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
static uint8_t rom[0x10000];
static uint8_t image[256 * 224 * 3];

static void frame_step_test(void) {
    static const uint8_t program[] = {
        0xa9, 0x81,        /* LDA #$81 */
        0x8d, 0x00, 0x42,  /* STA $4200: enable NMI and joypad auto-read */
        0xe6, 0x00,        /* INC $00 */
        0x80, 0xfc,        /* BRA back to INC */
        0xe6, 0x01,        /* INC $01: count VBlank NMIs */
        0x40               /* RTI */
    };
    static snes_t initial, expected;
    static uint8_t frame_rom[0x8000];
    memcpy(frame_rom, program, sizeof program);
    frame_rom[0x7ffa] = 9;
    frame_rom[0x7ffb] = frame_rom[0x7ffd] = 0x80;
    snes_init(frame_rom, sizeof frame_rom, 0, 0, 0, 0, 0, 0);
    snes_set_joypad(0x8000);
    initial = machine;
    snes_frame();
    CHECK(machine.wram[1] == 1);
    expected = machine;
    machine = initial;
    unsigned steps = 0;
    do {
        snes_step();
        CHECK(++steps < 100000);
    } while (machine.frame_phase);
    CHECK(steps > 1 && machine.frames == 1 && machine.joy_auto == 0x8000);
    CHECK(machine.cpu.pc == expected.cpu.pc && machine.cpu.cycles == expected.cpu.cycles);
    CHECK(machine.cpu.s == expected.cpu.s && machine.cpu.p == expected.cpu.p);
    CHECK(!memcmp(machine.wram, expected.wram, sizeof machine.wram));
    CHECK(!memcmp(machine.screen, expected.screen, sizeof machine.screen));
}

static void s9x_interrupt_dispatch_test(void) {
    static uint8_t interrupt_rom[0x8000] = {
        [2] = 0xe6, /* INC $00 */
        [0x7ffa] = 2,
        [0x7ffb] = 0x80,
        [0x7ffd] = 0x80,
    };
    snes_init(interrupt_rom, sizeof interrupt_rom, 0, 0, 0, 0, 0, 0);
    machine.s9x_idle_skip = 1;
    machine.smp.halted = 1;
    machine.cpu.nmi_pending = 1;
    machine.cpu.nmi_delay = 1;
    machine.cpu.vblank_flag = 1;
    CHECK(snes_bus_read(0x4210) & 0x80);
    CHECK(machine.cpu.nmi_delay == 1 && machine.cpu.nmi_pending);
    machine.cpu.nmi_delay = 0;
    snes_run(&machine.cpu, 1);
    /* The interrupt and first handler opcode share a main loop iteration. */
    CHECK(machine.wram[0] == 1 && machine.cpu.pc == 0x8004);
}

static void dma_audio_clock_test(void) {
    static uint8_t dma_rom[0x8000];
    static const uint8_t program[] = {0xa9, 1, 0x8d, 0x0b, 0x42, 0xdb}; /* LDA, STA MDMAEN, STP */
    memcpy(dma_rom, program, sizeof program);
    dma_rom[0x7ffd] = 0x80;

    dma_rom[1] = 0;
    snes_init(dma_rom, sizeof dma_rom, 0, 0, 0, 0, 0, 0);
    snes_frame();
    snes_frame();
    const unsigned samples = machine.dsp.ring_w;
    const uint64_t remainder = machine.smp.acc;

    dma_rom[1] = 1;
    snes_init(dma_rom, sizeof dma_rom, 0, 0, 0, 0, 0, 0);
    snes_bus_write(0x4300, 8);    /* fixed source */
    snes_bus_write(0x4301, 0x22); /* CGDATA */
    snes_bus_write(0x4306, 0x80); /* 32 KiB transfer */
    snes_frame();
    CHECK(machine.dma_stolen > 40000);
    CHECK(snes_bus_read(0x2140) == 0xaa);
    snes_frame();
    CHECK(machine.dsp.ring_w == samples && machine.smp.acc == remainder);
}

static void s9x_dma_master_clock_test(void) {
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.mdma_bulk = 1;
    machine.cpu.cycles = 10;
    machine.cpu.slow = 2;
    snes_bus_write(0x4300, 8);    /* fixed source */
    snes_bus_write(0x4301, 0x22); /* CGDATA */
    snes_bus_write(0x4305, 1);
    snes_bus_write(0x4306, 0);
    snes_bus_write(0x420b, 1);
    /* One setup and one data beat add 16 master clocks to the CPU. */
    CHECK(machine.cpu.cycles == 13 && machine.cpu.slow == 0);
}

static void dma_frame_carry_test(void) {
    static uint8_t dma_rom[0x8000];
    static const uint8_t program[] = {0xa9, 1, 0x8d, 0x0b, 0x42, 0x80, 0xfe}; /* Trigger DMA and loop */
    memcpy(dma_rom, program, sizeof program);
    dma_rom[0x7ffd] = 0x80;
    snes_init(dma_rom, sizeof dma_rom, 0, 0, 0, 0, 0, 0);
    snes_bus_write(0x4300, 8);    /* fixed source */
    snes_bus_write(0x4301, 0x80); /* WMDATA */
    snes_bus_write(0x4302, 0);
    snes_bus_write(0x4303, 0x80); /* source $00:8000, the first opcode */
    snes_bus_write(0x4304, 0);
    /* A zero count transfers 64 KiB and takes about 384 scanlines. */
    snes_bus_write(0x4305, 0);
    snes_bus_write(0x4306, 0);
    snes_frame();
    CHECK(machine.mdma_left > 0 && machine.mdma_left < 65536);
    CHECK(machine.cpu.pc == 0x8006 && machine.mdma_prefetched && machine.mdma_prefetch == 0x80);
    CHECK(machine.wram[0] == 0xa9 && machine.wram[0xffff] == 0);
    CHECK(machine.wram[65536 - machine.mdma_left - 1] == 0xa9);
    CHECK(machine.wram[65536 - machine.mdma_left] == 0);
    const uint32_t blocked_at = machine.cpu.cycles;
    do {
        snes_step_to_scanline(100);
    } while (machine.scanline != 100);
    CHECK(machine.frames == 2 && machine.cpu.cycles == blocked_at);
    do {
        snes_step_to_scanline(200);
    } while (machine.scanline != 200);
    CHECK(machine.frames == 2 && machine.cpu.cycles > blocked_at);
    CHECK(!machine.mdma_mask && !machine.mdma_left);
    CHECK(machine.wram[0xffff] == 0xa9);
}

static void warm_reset_test(void) {
    snes_init(rom, sizeof rom, 0, 8192, 0, 0, 0, 0);
    machine.smp.pc = 0x1234;
    machine.smp.ports_in[1] = 1;
    machine.smp.credit = 17;
    machine.sram[42] = 0xa5;
    snes_reset();
    CHECK(machine.smp.pc == 0xffc0 && machine.smp.credit == 0);
    CHECK(machine.smp.ports_in[1] == 0 && machine.sram[42] == 0xa5);
    CHECK(snes_bus_read(0x2140) == 0 && snes_bus_read(0x2141) == 0);
    snes_apu_run(9000);
    CHECK(snes_bus_read(0x2140) == 0xaa && snes_bus_read(0x2141) == 0xbb);
    snes_bus_write(0x2141, 1);
    snes_bus_write(0x2140, 0xcc);
    CHECK(snes_bus_read(0x2140) == 0xaa);
    snes_apu_run(200);
    CHECK(snes_bus_read(0x2140) == 0xcc);

    machine.spc_clock_hz = 1000000;
    snes_reset();
    snes_apu_run(8408); /* nominal clock has reached the ready signature */
    CHECK(snes_bus_read(0x2140) == 0 && snes_bus_read(0x2141) == 0);
    snes_apu_run(300);
    CHECK(snes_bus_read(0x2140) == 0xaa && snes_bus_read(0x2141) == 0xbb);
}

/* the screen's first row is the PPU's line 1: a vertical scroll of -1 puts
 * a background's line 0 there */
static void scroll_up(unsigned bg) {
    snes_bus_write((uint32_t)(0x210e + bg * 2), 0xff);
    snes_bus_write((uint32_t)(0x210e + bg * 2), 0x03);
}

static void video_test(void) {
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    /* DMA mode 1 interleaves VMDATAL/VMDATAH and advances the word address. */
    machine.wram[0x100] = 0x80;
    machine.wram[0x101] = 0x00;
    machine.wram[0x102] = 0x33;
    machine.wram[0x103] = 0x44;
    snes_bus_write(0x2115, 0x80);
    snes_bus_write(0x2116, 0x10);
    snes_bus_write(0x2117, 0);
    snes_bus_write(0x4300, 1);
    snes_bus_write(0x4301, 0x18);
    snes_bus_write(0x4302, 0);
    snes_bus_write(0x4303, 1);
    snes_bus_write(0x4304, 0x7e);
    snes_bus_write(0x4305, 4);
    snes_bus_write(0x4306, 0);
    snes_bus_write(0x420b, 1);
    CHECK(machine.vram[32] == 0x80 && machine.vram[33] == 0);
    CHECK(machine.vram[34] == 0x33 && machine.vram[35] == 0x44);
    CHECK(machine.dma[0][2] == 4 && machine.dma[0][3] == 1);
    CHECK(machine.dma[0][5] == 0 && machine.dma[0][6] == 0);
    snes_bus_write(0x2116, 0x10);
    snes_bus_write(0x2117, 0);
    CHECK(snes_bus_read(0x2139) == 0x80);
    CHECK(snes_bus_read(0x213a) == 0);
    /* Mode 1 BG1, tile 1 at the first map entry, palette color 1 red. */
    snes_bus_write(0x2116, 0);
    snes_bus_write(0x2117, 4);
    snes_bus_write(0x2118, 1);
    snes_bus_write(0x2119, 0);
    snes_bus_write(0x2121, 1);
    snes_bus_write(0x2122, 0x1f);
    snes_bus_write(0x2122, 0);
    snes_bus_write(0x2105, 1);
    snes_bus_write(0x2107, 4);
    snes_bus_write(0x212c, 1);
    snes_bus_write(0x2100, 15);
    scroll_up(0);
    snes_render(image);
    CHECK(image[0] == 255 && image[1] == 0 && image[2] == 0);
    CHECK(image[3] == 0 && image[4] == 0 && image[5] == 0);
    snes_bus_write(0x2100, 0x8f);
    snes_render(image);
    CHECK(image[0] == 0 && image[1] == 0 && image[2] == 0);
}

static void object_test(void) {
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    for (unsigned i = 0; i < 128; i++) machine.oam[i * 4 + 1] = 224;

    /* Low OAM commits only after both writes; the high table mirrors. */
    snes_bus_write(0x2102, 0);
    snes_bus_write(0x2103, 0);
    snes_bus_write(0x2104, 7);
    CHECK(machine.oam[0] == 0);
    snes_bus_write(0x2104, 9);
    CHECK(machine.oam[0] == 7 && machine.oam[1] == 9);
    snes_bus_write(0x2102, 0x10);
    snes_bus_write(0x2103, 1);
    snes_bus_write(0x2104, 0x5a);
    CHECK(machine.oam[512] == 0x5a);
    snes_bus_write(0x2102, 0);
    snes_bus_write(0x2103, 1);
    CHECK(snes_bus_read(0x2138) == 0x5a);
    snes_bus_write(0x2102, 0);
    snes_bus_write(0x2103, 1);
    snes_bus_write(0x2104, 0); /* two small, positive-X objects */

    /* DMA two objects to OAM. Sprite 0 covers sprite 1 despite lower
     * background priority; both use a one-pixel 4bpp tile. */
    const uint8_t objects[] = {0,0,1,0x00, 0,0,1,0x32};
    for (unsigned i = 0; i < sizeof objects; i++) machine.wram[0x100 + i] = objects[i];
    snes_bus_write(0x2102, 0); snes_bus_write(0x2103, 0);
    snes_bus_write(0x4300, 0); snes_bus_write(0x4301, 4);
    snes_bus_write(0x4302, 0); snes_bus_write(0x4303, 1);
    snes_bus_write(0x4304, 0x7e); snes_bus_write(0x4305, 8); snes_bus_write(0x4306, 0);
    snes_bus_write(0x420b, 1);
    CHECK(machine.oam[0] == 0 && machine.oam[1] == 0 && machine.oam[6] == 1);
    machine.vram[32] = 0x80;
    machine.cgram[129 * 2] = 0x1f; /* red */
    machine.cgram[145 * 2] = 0xe0; machine.cgram[145 * 2 + 1] = 3; /* green */
    snes_bus_write(0x2100, 15); snes_bus_write(0x2105, 1); snes_bus_write(0x212c, 0x10);
    snes_render(image);
    CHECK(image[0] == 255 && image[1] == 0 && image[2] == 0);
    /* Rotation selects sprite 1 first. */
    snes_bus_write(0x2102, 2); snes_bus_write(0x2103, 0x80);
    snes_render(image);
    CHECK(image[0] == 0 && image[1] == 255 && image[2] == 0);
    /* Horizontal flip moves the sole pixel from x=0 to x=7. */
    machine.oam[7] |= 0x40;
    snes_render(image);
    CHECK(image[0] == 255 && image[1] == 0 && image[2] == 0);
    CHECK(image[7 * 3] == 0 && image[7 * 3 + 1] == 255);

    /* BG1 low priority hides OBJ priority 0; OBJ priority 3 hides BG1. */
    machine.oam[7] = 0x02;
    machine.oam[3] = 0;
    machine.vram[0x800] = 1;
    machine.cgram[2] = 0; machine.cgram[3] = 0x7c; /* blue */
    snes_bus_write(0x2107, 4); snes_bus_write(0x212c, 0x11); scroll_up(0);
    snes_bus_write(0x2102, 0); snes_bus_write(0x2103, 0);
    snes_render(image);
    CHECK(image[0] == 0 && image[1] == 0 && image[2] == 255);
    machine.oam[3] = 0x30;
    snes_render(image);
    CHECK(image[0] == 255 && image[1] == 0 && image[2] == 0);

    /* Signed X and large 16x16 objects use the high OAM table. */
    machine.oam[5] = 224;
    machine.oam[0] = 252; machine.oam[1] = 0; machine.oam[2] = 1;
    machine.oam[512] = 1; /* x = -4 */
    machine.vram[32] = 0x08; /* pixel 4 */
    snes_bus_write(0x212c, 0x10);
    snes_render(image);
    CHECK(image[0] == 255 && image[1] == 0 && image[2] == 0);
    machine.oam[0] = 8; machine.oam[512] = 2; /* large, x = 8 */
    machine.vram[32] = 0;
    machine.vram[18 * 32] = 0x80; /* bottom-right tile */
    snes_render(image);
    unsigned pixel = (8 * 256 + 16) * 3;
    CHECK(image[pixel] == 255 && image[pixel + 1] == 0 && image[pixel + 2] == 0);
}

/* The per-line object limits: 32 sprites, 34 tile slots, and the $213F
 * flags of the last evaluated line. */
static void object_limits_test(void) {
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.vram[32] = 0x80;       /* the one-pixel 4bpp tile */
    machine.cgram[129 * 2] = 0x1f; /* red, palette 1 */
    snes_bus_write(0x2100, 15); snes_bus_write(0x2105, 1); snes_bus_write(0x212c, 0x10);
    for (unsigned i = 0; i < 33; i++) {
        machine.oam[i * 4 + 0] = (uint8_t)i; /* X = 0..32 */
        machine.oam[i * 4 + 1] = 8;          /* Y: the line 8 */
        machine.oam[i * 4 + 2] = 1;
        machine.oam[i * 4 + 3] = 0x00;
    }
    snes_render_line(8, image); /* one row: the pixels sit at image[x * 3] */
    unsigned pixel = 32 * 3; /* the 33rd stays invisible */
    CHECK(image[pixel] == 0 && image[pixel + 1] == 0 && image[pixel + 2] == 0);
    pixel = 31 * 3; /* the 32nd is in */
    CHECK(image[pixel] == 255 && image[pixel + 1] == 0 && image[pixel + 2] == 0);
    CHECK((snes_bus_read(0x213e) & 0xc0) == 0x40); /* range over */

    /* 16-pixel objects spend two tile slots: 17 fit the 34, fetched from
     * the last sprite backwards, so the 18th's slots are the first
     * sprite's loss */
    snes_ppu_frame_start(); /* the flags last until VBlank ends */
    for (unsigned i = 18; i < 128; i++) machine.oam[i * 4 + 1] = 224;
    snes_bus_write(0x2101, 0x60); /* 16x16 objects, name base 0 */
    for (unsigned i = 0; i < 18; i++) {
        machine.oam[i * 4 + 0] = (uint8_t)(i * 8);
        machine.oam[i * 4 + 1] = 8;
        machine.oam[i * 4 + 2] = 1;
        machine.oam[i * 4 + 3] = 0x00;
    }
    snes_render_line(8, image);
    pixel = 0; /* the first sprite is out */
    CHECK(image[pixel] == 0 && image[pixel + 1] == 0 && image[pixel + 2] == 0);
    pixel = 8 * 17 * 3; /* the 18th is in */
    CHECK(image[pixel] == 255 && image[pixel + 1] == 0 && image[pixel + 2] == 0);
    CHECK((snes_bus_read(0x213e) & 0xc0) == 0x80); /* time over */
}

/* The windows ($2123-$212F) mask the layers, the color math ($2130-$2132)
 * adds or subtracts the subscreen or the fixed color, the mosaic
 * quantifies the BGs: mode 1's pixels against the model. */
static void window_math_test(void) {
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    /* mode 1, BG1: map at $0400, entry 0 = tile 1 whose row 0 is eight
     * red pixels; entries 1-2 = an empty tile (the backdrop shows) */
    snes_bus_write(0x2105, 1);
    snes_bus_write(0x2107, 4);
    snes_bus_write(0x2121, 1);
    snes_bus_write(0x2122, 0x1f);
    snes_bus_write(0x2122, 0x00); /* CGRAM color 1 = red */
    snes_bus_write(0x212c, 1);    /* TM: BG1 */
    snes_bus_write(0x2100, 15);
    machine.vram[0x20] = 0xff;    /* tile 1, row 0, plane 0 */
    for (unsigned i = 0; i < 64; i += 2) { /* the row's map: tile 1 */
        machine.vram[0x800 + i] = 0x01;
        machine.vram[0x801 + i] = 0x00;
    }
    machine.vram[0x802] = 0x02;   /* entries 1-2 = tile 2, empty */
    machine.vram[0x804] = 0x02;
    scroll_up(0);
    snes_render(image);
    CHECK(image[0] == 255 && image[1] == 0 && image[2] == 0);
    CHECK(image[8 * 3] == 0 && image[16 * 3] == 0);

    /* window 1 [100,200] on BG1: TMW hides the layer inside the area;
     * selector bit 1 enables a window, bit 0 inverts it */
    snes_bus_write(0x2126, 100);
    snes_bus_write(0x2127, 200);
    snes_bus_write(0x2123, 0x02);
    snes_bus_write(0x212e, 0x01);
    snes_render(image);
    CHECK(image[99 * 3] == 255 && image[100 * 3] == 0 && image[200 * 3] == 0 && image[201 * 3] == 255);
    snes_bus_write(0x2123, 0x03); /* inverted: the area is outside */
    snes_render(image);
    CHECK(image[50 * 3] == 0 && image[150 * 3] == 255);
    snes_bus_write(0x2123, 0x0a); /* window 2 [0,150] as well */
    snes_bus_write(0x2128, 0);
    snes_bus_write(0x2129, 150);
    snes_bus_write(0x212a, 0x01); /* AND: [100,150] */
    snes_render(image);
    CHECK(image[50 * 3] == 255 && image[120 * 3] == 0 && image[180 * 3] == 255);
    snes_bus_write(0x212a, 0x02); /* XOR: [0,99] and [151,200] */
    snes_render(image);
    CHECK(image[50 * 3] == 0 && image[120 * 3] == 255 && image[180 * 3] == 0);
    snes_bus_write(0x212a, 0);
    snes_bus_write(0x2123, 0);

    /* color math: BG1's red plus or minus the fixed color */
    snes_bus_write(0x2130, 0x00); /* the addend is the fixed color */
    snes_bus_write(0x2132, 0x9f); /* fixed = blue 31 (bits 7-5 pick B, G, R) */
    snes_bus_write(0x2131, 0x01); /* BG1, add */
    snes_render(image);
    CHECK(image[0] == 255 && image[1] == 0 && image[2] == 255);
    snes_bus_write(0x2131, 0x81); /* subtract */
    snes_render(image);
    CHECK(image[0] == 255 && image[1] == 0 && image[2] == 0);
    snes_bus_write(0x2131, 0x41); /* add, half: +15 blue */
    snes_render(image);
    CHECK(image[2] == (15 * 255u * 15u + 232u) / (31u * 15u));
    snes_bus_write(0x2131, 0x20); /* only the backdrop joins the math */
    snes_render(image);
    CHECK(image[0] == 255 && image[1] == 0 && image[2] == 0);
    CHECK(image[8 * 3] == 0 && image[8 * 3 + 1] == 0 && image[8 * 3 + 2] == 255);
    snes_bus_write(0x2131, 0x60); /* the fixed color is no transparent addend: halved */
    snes_render(image);
    CHECK(image[8 * 3] == 0 && image[8 * 3 + 2] == (15 * 255u * 15u + 232u) / (31u * 15u));
    machine.s9x_idle_skip = 1; /* snes9x adds it whole on the backdrop */
    snes_render(image);
    CHECK(image[8 * 3 + 2] == 255);
    machine.s9x_idle_skip = 0;
    snes_bus_write(0x2131, 0x01);
    snes_bus_write(0x2130, 0x02); /* the addend is the subscreen: where
                                   * it shows its backdrop, the fixed
                                   * color stands, and nothing is halved */
    snes_bus_write(0x2131, 0x41);
    snes_render(image);
    CHECK(image[0] == 255 && image[1] == 0 && image[2] == 255 * 15 / 15);
    snes_bus_write(0x2131, 0);
    snes_bus_write(0x2130, 0);

    /* mosaic 16x16 on BG1: x=8-15 sample x=0, the red tile */
    snes_bus_write(0x2106, 0xf1);
    snes_render(image);
    CHECK(image[8 * 3] == 255 && image[16 * 3] == 0);
    snes_bus_write(0x2106, 0);
}

/* Modes 3 (direct color), 2 (offset-per-tile), 7 (the identity matrix
 * fetches the map and tileset bytes) and 5 (the hires pair). */
static void modes_test(void) {
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    /* Mode 3, BG1 8bpp: direct color turns the $FF index into BBGGGRRR.
     * The tileset sits at NBA 1 so the map at 0 stays empty; every plane's
     * bit 7 set gives the index $FF. */
    memset(machine.vram + 0x2000, 0x80, 64);
    machine.cgram[0xff * 2] = 0x1f; /* the CGRAM path shows red */
    snes_bus_write(0x2105, 3); snes_bus_write(0x210b, 1); snes_bus_write(0x212c, 1); snes_bus_write(0x2100, 15);
    scroll_up(0);
    snes_render_line(0, image);
    CHECK(image[0] == 255 && image[1] == 0 && image[2] == 0); /* CGRAM path: red */
    snes_bus_write(0x2130, 1); /* CGWSEL direct color: R and G 28, B 24 */
    snes_render_line(0, image);
    CHECK(image[0] == 230 && image[1] == 230 && image[2] == 197);

    /* Mode 2: the offset-per-tile entry above column 1 (BG3's map at word
     * $0400) shifts it by one more tile; column 0 never moves. */
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.vram[32] = 0x80;      /* tile 1: one pixel at (0,0) */
    machine.vram[4] = 0x01;       /* map word 2 = tile 1: x = 16 */
    machine.cgram[2] = 0x1f;
    snes_bus_write(0x2105, 2); snes_bus_write(0x2109, 4); snes_bus_write(0x212c, 1);
    snes_bus_write(0x2100, 15);
    scroll_up(0);
    snes_render_line(0, image);
    CHECK(image[16 * 3] == 255 && image[8 * 3] == 0);
    machine.vram[0x800] = 8; machine.vram[0x801] = 0x20; /* column 1: +8, BG1 */
    snes_render_line(0, image);
    CHECK(image[8 * 3] == 255 && image[16 * 3] == 255 && image[0] == 0);

    /* Mode 7 with the identity matrix: the map's low byte at (0,0) picks
     * tile 1, whose (0,0) pixel sits in the high byte of word $40. */
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.vram[0] = 1;                 /* map (0,0) = tile 1 */
    machine.vram[0x81] = 5;              /* tile 1's (0,0) = index 5 */
    machine.cgram[10] = 0x00; machine.cgram[11] = 0x7c; /* blue */
    snes_bus_write(0x2105, 7); snes_bus_write(0x212c, 1); snes_bus_write(0x2100, 15);
    snes_bus_write(0x211b, 0x00); snes_bus_write(0x211b, 0x01); /* M7A = 1.0 */
    snes_bus_write(0x211e, 0x00); snes_bus_write(0x211e, 0x01); /* M7D = 1.0 */
    snes_bus_write(0x210e, 0xff); snes_bus_write(0x210e, 0x1f); /* M7VOFS = -1 */
    snes_render_line(0, image);
    CHECK(image[0] == 0 && image[1] == 0 && image[2] == 255);
    CHECK(image[8 * 3] == 0 && image[8 * 3 + 2] == 0); /* map (1,0) is empty */
    snes_bus_write(0x211c, 1); /* MPY: A times B's last byte */
    CHECK(snes_bus_read(0x2134) == 0 && snes_bus_read(0x2135) == 1); /* 256 * 1 */

    /* Mode 5: the tiles are 16 hires pixels, the main screen takes the odd
     * ones, the sub screen the even ones; the pair is averaged. */
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.vram[32] = 0x40;      /* tile 1: the pixel x = 1 */
    machine.vram[0x800] = 1;
    machine.cgram[2] = 0x1f;
    snes_bus_write(0x2105, 5); snes_bus_write(0x2107, 4); snes_bus_write(0x212c, 1);
    snes_bus_write(0x212d, 1); snes_bus_write(0x2100, 15);
    scroll_up(0);
    snes_render_line(0, image);
    CHECK(image[0] == 127 && image[1] == 0 && image[3] == 0);
}

/* The APU: the boot handshake uploads a program and starts it, the
 * program keys a voice whose BRR block reaches the ring, the timers tick
 * at their documented rates. */
/* the SPC700 itself: a program in A-RAM leaves its results in the direct page */
static void spc_core_test(void) {
    static const uint8_t program[] = {
        0x60,                   /* CLRC */
        0x8F, 0x5A, 0x20,       /* MOV $20,#$5A */
        0xFA, 0x20, 0x21,       /* MOV $21,$20 */
        0x98, 0x01, 0x21,       /* ADC $21,#1 */
        0xCD, 0x02,             /* MOV X,#2 */
        0xE8, 0x77,             /* MOV A,#$77 */
        0xC7, 0x30,             /* MOV [$30+X],A */
        0x8D, 0x00,             /* MOV Y,#0: sets Z */
        0xF0, 0x03,             /* BEQ over the next store */
        0x8F, 0xEE, 0x22,       /* MOV $22,#$EE */
        0xCD, 0x45,             /* MOV X,#$45 */
        0xE8, 0x34,             /* MOV A,#$34 */
        0x8D, 0x12,             /* MOV Y,#$12 */
        0x9E,                   /* DIV YA,X */
        0xC4, 0x23,             /* MOV $23,A */
        0xCB, 0x24,             /* MOV $24,Y */
        0x01,                   /* TCALL 0 */
        0x40,                   /* SETP */
        0xCD, 0x10,             /* MOV X,#$10 */
        0xAF,                   /* MOV (X)+,A: the direct page at $0100 */
        0x20,                   /* CLRP */
        0x8F, 0x01, 0xFA,       /* timer 0 target 1 */
        0x8F, 0x01, 0xF1,       /* run it, RAM under the IPL region */
        0xEB, 0xFD,             /* MOV Y,$FD */
        0xF0, 0xFC,             /* BEQ: wait for a tick */
        0x8F, 0x99, 0x26,       /* MOV $26,#$99 */
        0xFF,                   /* STOP */
    };
    static const uint8_t handler[] = { 0x8F, 0x42, 0x25, 0x6F };
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    uint8_t *ram = machine.smp.ram;
    memcpy(ram + 0x0200, program, sizeof program);
    memcpy(ram + 0x0300, handler, sizeof handler);
    ram[0x32] = 0x40; ram[0x33] = 0x03;
    ram[0xFFDE] = 0x00; ram[0xFFDF] = 0x03;
    machine.smp.control = 0; /* TCALL's vector comes from the RAM */
    machine.smp.pc = 0x0200;
    snes_apu_run(20000);
    CHECK(machine.smp.halted == 2);
    CHECK(ram[0x20] == 0x5A && ram[0x21] == 0x5B && ram[0x22] == 0);
    CHECK(ram[0x340] == 0x77);
    CHECK(ram[0x23] == 0x43 && ram[0x24] == 0x25);
    CHECK(ram[0x25] == 0x42);
    CHECK(ram[0x110] == 0x43);
    CHECK(ram[0x26] == 0x99);
}

/* $F0: RAM write enable, timer stop and timer enable, written with P clear only */
static void spc_test_register_test(void) {
    static const uint8_t program[] = {
        0x8F, 0x01, 0xFA,       /* timer 0 target 1 */
        0x8F, 0x01, 0xF1,       /* run it */
        0x8F, 0x08, 0xF0,       /* TEST: RAM read-only, timers on */
        0x8F, 0x11, 0x20,       /* MOV $20,#$11: lost */
        0x8F, 0x0B, 0xF0,       /* timers stopped, RAM writable */
        0xE4, 0xFD,             /* read and clear the counter */
        0xCD, 0x00,             /* MOV X,#0 */
        0x1D, 0xD0, 0xFD,       /* DEC X / BNE: let time pass */
        0x1D, 0xD0, 0xFD,
        0xE4, 0xFD,
        0xC4, 0x21,             /* MOV $21,A: 0 */
        0x8F, 0x02, 0xF0,       /* timers disabled by bit 3 */
        0x1D, 0xD0, 0xFD,
        0xE4, 0xFD,
        0xC4, 0x22,             /* 0 */
        0x8F, 0x0A, 0xF0,       /* reset value */
        0x1D, 0xD0, 0xFD,
        0xE4, 0xFD,
        0xC4, 0x23,             /* not 0 */
        0x40,                   /* SETP */
        0xE8, 0x00,             /* MOV A,#0 */
        0xC5, 0xF0, 0x00,       /* MOV !$00F0,A: ignored with P set */
        0x20,                   /* CLRP */
        0x8F, 0x33, 0x24,       /* RAM still writable */
        0xFF,
    };
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    uint8_t *ram = machine.smp.ram;
    memcpy(ram + 0x0200, program, sizeof program);
    ram[0x21] = ram[0x22] = 0xAA;
    machine.smp.control = 0;
    machine.smp.pc = 0x0200;
    snes_apu_run(200000);
    CHECK(machine.smp.halted == 2);
    CHECK(ram[0x20] == 0 && ram[0x21] == 0 && ram[0x22] == 0 && ram[0x23] != 0);
    CHECK(ram[0x24] == 0x33 && machine.smp.test_xor == 0);
}

/* the GSU's RAM is 32 KiB mirrored, 64 KiB when the extended header says so */
static void fx_ram_size_test(void) {
    static uint8_t fx_rom[0x8000];
    for (int big = 0; big < 2; big++) {
        fx_rom[0x7FDA] = big ? 0x33 : 0;
        fx_rom[0x7FBD] = 6;
        snes_init(fx_rom, sizeof fx_rom, 0, 0, 0, 0, 1, 0);
        snes_bus_write(0x700000, 0x12);
        snes_bus_write(0x708000, 0x34);
        CHECK(snes_bus_read(0x700000) == (big ? 0x12 : 0x34));
        CHECK(snes_bus_read(0x710000) == snes_bus_read(0x700000));
        CHECK(snes_bus_read(0x006000) == snes_bus_read(0x700000));
    }
}

static void spc_ipl_store_test(void) {
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.spc_clock_hz = 3579545u; /* one SPC cycle per test step */
    machine.smp.pc = 0xfff1;
    machine.smp.a = 0x40;
    machine.smp.y = 0x04;
    machine.smp.ram[0xfff1] = 0; /* opcode fetch comes from IPL ROM */
    /* bsnes starts an instruction whenever the SMP clock is behind and
     * lets it cross zero: a 5-cycle DA executes with 4 cycles of budget. */
    snes_apu_run(4);
    CHECK(machine.smp.pc == 0xfff3);
    CHECK(machine.smp.ram[0] == 0x40 && machine.smp.ram[1] == 0x04);
    snes_apu_run(1);
    CHECK(machine.smp.pc == 0xfff3);
}

/* The Snes9x compatibility step runs the IPL with its own instruction
 * cycle counts; MOVW YA,dp (BA) takes 5 cycles and MOVW dp,YA (DA) 4,
 * as in the SPC700 table (Star Ocean polls the boot port and a short
 * count shifts the command handshake by a cycle). */
static void spc_ipl_compat_cycles_test(void) {
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.s9x_idle_skip = 1;
    machine.s9x_apu_onecycle = 15;
    long next = 0;                        /* compat clock starts at 0 */

    machine.smp.pc = 0xFFEF; machine.smp.ports_in[2] = 0x34; machine.smp.ports_in[3] = 0x12;
    snes_apu_compat_run(next - 1, 0);
    CHECK(machine.smp.pc == 0xFFEF);      /* not yet due */
    snes_apu_compat_run(next, 0);         /* BA: 5 cycles */
    CHECK(machine.smp.pc == 0xFFF1 && machine.smp.a == 0x34 && machine.smp.y == 0x12);
    next += 5 * 15;

    machine.smp.pc = 0xFFF1; machine.smp.a = 0x40; machine.smp.y = 0x04;
    snes_apu_compat_run(next - 1, 0);
    CHECK(machine.smp.pc == 0xFFF1 && machine.smp.ram[0] == 0);
    snes_apu_compat_run(next, 0);         /* DA: 4 cycles */
    CHECK(machine.smp.pc == 0xFFF3 && machine.smp.ram[0] == 0x40 && machine.smp.ram[1] == 0x04);
    next += 4 * 15;

    machine.smp.pc = 0xFFF3; machine.smp.ports_in[0] = 0x77; machine.smp.ports_in[1] = 0x88;
    snes_apu_compat_run(next - 1, 0);
    CHECK(machine.smp.pc == 0xFFF3);
    snes_apu_compat_run(next, 0);         /* BA: 5 cycles */
    CHECK(machine.smp.pc == 0xFFF5 && machine.smp.a == 0x77 && machine.smp.y == 0x88);
    next += 5 * 15;

    /* Writing $F1 with bits 4/5 clears the port latches, including the
     * A-RAM image Snes9x keeps at $F4-$F7 (apu.cpp S9xSetAPUControl). */
    machine.smp.control = 0;
    machine.smp.ports_in[0] = machine.smp.ports_in[1] = 0x11;
    machine.smp.ports_in[2] = machine.smp.ports_in[3] = 0x22;
    machine.smp.ram[0xF4] = 0x11; machine.smp.ram[0xF5] = 0x12;
    machine.smp.ram[0xF6] = 0x21; machine.smp.ram[0xF7] = 0x22;
    machine.smp.ram[0x0200] = 0x8F; machine.smp.ram[0x0201] = 0x10; machine.smp.ram[0x0202] = 0xF1;
    machine.smp.ram[0x0203] = 0x2F; machine.smp.ram[0x0204] = 0xFE; /* BRA self */
    machine.smp.pc = 0x0200;
    snes_apu_compat_run(next, 0);
    CHECK(machine.smp.ports_in[0] == 0 && machine.smp.ports_in[1] == 0);
    CHECK(machine.smp.ports_in[2] == 0x22 && machine.smp.ports_in[3] == 0x22);
    CHECK(machine.smp.ram[0xF4] == 0 && machine.smp.ram[0xF5] == 0);
    CHECK(machine.smp.ram[0xF6] == 0x21 && machine.smp.ram[0xF7] == 0x22);
    /* A DSP data write at $F3 drives the DSP but leaves A-RAM[$F3] as is. */
    machine.smp.ram[0xF3] = 0xEE;
    machine.smp.ram[0x0205] = 0x8F; machine.smp.ram[0x0206] = 0x55; machine.smp.ram[0x0207] = 0xF3;
    machine.smp.pc = 0x0205;
    snes_apu_compat_run(next, 0);
    CHECK(machine.smp.ram[0xF3] == 0xEE);
}

static void apu_test(void) {
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    /* the boot: the IPL's ready signature, the $CC command with the
     * block's page, the bytes with their counter on port 0, the go */
    CHECK(machine.smp.pc == 0xffc0 && machine.smp.ram[0xf4] == 0);
    snes_apu_run(8386); /* 2398 SPC cycles, one short of the first store */
    CHECK(machine.smp.ports_out[0] == 0 && machine.smp.ports_out[1] == 0);
    snes_apu_run(4);
    CHECK(machine.smp.ports_out[0] == 0xaa && machine.smp.ports_out[1] == 0);
    snes_apu_run(18);
    CHECK(machine.smp.ports_out[1] == 0xbb);
    /* the SPC700's port writes reach the RAM below; the S-CPU's do not */
    CHECK(machine.smp.ram[0xf4] == 0xaa && machine.smp.ram[0xf5] == 0xbb);
    snes_bus_write(0x2141, 0x01); snes_bus_write(0x2142, 0x00); snes_bus_write(0x2143, 0x02);
    snes_bus_write(0x2140, 0xcc); /* the upload command, the block at $0200 */
    CHECK(machine.smp.ports_in[0] == 0xcc && machine.smp.ram[0xf4] == 0xaa);
    machine.s9x_idle_skip = 1;
    snes_bus_write(0x2141, 0x01);
    CHECK(machine.smp.ram[0xf5] == 0x01);
    machine.s9x_idle_skip = 0;
    CHECK(machine.smp.ports_out[0] == 0xaa && machine.smp.ram[1] == 0);
    snes_apu_run(200);
    CHECK(machine.smp.ports_out[0] == 0xcc && machine.smp.ram[1] == 2);
    static const uint8_t prog[] = {
        0xe8, 0x4c,             /* MOV A,#$4C */
        0xc4, 0xf2,             /* MOV $F2,A */
        0xe8, 0x01,             /* MOV A,#$01 */
        0xc4, 0xf3,             /* MOV $F3,A: KON = voice 0 */
        0x8f, 0x12, 0xf4,       /* MOV $F4,#$12: port and underlying RAM */
        0x2f, 0xfe,             /* BRA $FE */
    };
    for (unsigned i = 0; i < sizeof prog; i++) {
        snes_bus_write(0x2141, prog[i]);      /* present data before the counter */
        snes_bus_write(0x2140, (uint8_t)i);
        CHECK(machine.smp.ram[0x200 + i] == 0);
        if (i == 0) {
            for (unsigned t = 0; t < 160 && machine.smp.ports_out[0] == 0xcc; t++)
                snes_apu_run(1);
            CHECK(machine.smp.ports_out[0] == 0);
        }
        snes_apu_run(160);
        CHECK(machine.smp.ports_out[0] == i); /* the counter echoed */
    }
    CHECK(machine.smp.ram[0x200] == prog[0] && machine.smp.ram[0x208] == prog[8]);
    snes_bus_write(0x2142, 0x00); snes_bus_write(0x2143, 0x02);
    snes_bus_write(0x2141, 0x00);
    snes_bus_write(0x2140, sizeof prog + 1); /* next command, port 1 = 0: jump */
    CHECK(machine.smp.pc >= 0xffc0);
    for (unsigned i = 0; i < 200 && machine.smp.pc >= 0xffc0; i++)
        snes_apu_run(1);
    CHECK(machine.smp.pc == 0x0200);

    /* the voice's sample source: the directory at $0300, the BRR block at
     * $0400 (byte addresses), one block of two $7 samples at shift 12,
     * then an end-and-loop block */
    machine.smp.ram[0x300] = 0x00; machine.smp.ram[0x301] = 0x04; /* start $0400 */
    machine.smp.ram[0x302] = 0x00; machine.smp.ram[0x303] = 0x04; /* loop $0400 */
    machine.smp.ram[0x400] = 0xc0; /* shift 12, filter 0 */
    for (unsigned i = 1; i < 9; i++) machine.smp.ram[0x400 + i] = 0x77;
    machine.smp.ram[0x409] = 0x03; /* the next block: end + loop */
    for (unsigned i = 0x40a; i <= 0x411; i++)
        machine.smp.ram[i] = 0x77; /* the loop block sounds the same */
    machine.dsp.regs[0x6c] = 0x00; /* Leave reset, unmute and enable echo writes. */
    machine.dsp.regs[0x5d] = 0x03; /* DIR */
    machine.dsp.regs[0x02] = 0x00; machine.dsp.regs[0x03] = 0x10; /* pitch 1.0 */
    machine.dsp.regs[0x00] = machine.dsp.regs[0x01] = 0x7f;       /* volumes */
    machine.dsp.regs[0x04] = 0x00;                                /* SRCN 0 */
    machine.dsp.regs[0x07] = 0x7f;                                /* GAIN direct */
    machine.dsp.regs[0x0c] = machine.dsp.regs[0x1c] = 0x7f;       /* main volume */
    snes_apu_run(100); /* let the uploaded program key the voice */
    snes_frame();
    CHECK(machine.dsp.regs[0x4c] == 0x01); /* the program keyed the voice */
    CHECK(machine.dsp.voice[0].level > 0); /* the direct gain */

    /* steady $7 << 12 through env $7F0 and the volumes (the last sample) */
    const int s0 = machine.dsp.ring[(machine.dsp.ring_w - 2) & 8191];
    const int expected = (7 * 4096) * 0x7f0 / 2048 * 0x7f / 128 * 0x7f / 128;
    CHECK(s0 > expected - 500 && s0 < expected + 500);

    /* the echo: EON hears voice 0, the FIR's first tap only, no feedback,
     * the buffer at page $05 with EDL 1; its writes stop with ECEN */
    machine.dsp.regs[0x4d] = 0x01;  /* EON */
    machine.dsp.regs[0x6d] = 0x05;  /* ESA: the buffer at $0500 */
    machine.dsp.regs[0x7d] = 0x01;  /* EDL: 512 stereo samples */
    machine.dsp.regs[0x0f] = 0x7f;  /* FIR C0 */
    machine.dsp.regs[0x2c] = machine.dsp.regs[0x3c] = 0x7f; /* EVOL */
    memset(machine.smp.ram + 0x500, 0, 0x800);
    snes_frame();
    CHECK(machine.smp.ram[0x500] || machine.smp.ram[0x501] ||
          machine.smp.ram[0x502] || machine.smp.ram[0x503]);
    machine.dsp.regs[0x6c] = 0x20;  /* ECEN off: the writes stop */
    memset(machine.smp.ram + 0x500, 0, 0x800);
    snes_frame();
    CHECK(!machine.smp.ram[0x500] && !machine.smp.ram[0x502]);
    machine.dsp.regs[0x6c] = 0x00;
    machine.dsp.regs[0x4d] = 0;

    /* the noise: voice 1 keyed on nothing, NON on, the ring carries the
     * LFSR's two-level output */
    machine.dsp.regs[0x3d] = 0x02;  /* NON voice 1 */
    machine.dsp.regs[0x10] = machine.dsp.regs[0x11] = 0x7f;
    machine.dsp.regs[0x12] = 0x00; machine.dsp.regs[0x13] = 0x10;
    machine.dsp.regs[0x14] = 0x00;
    machine.dsp.regs[0x17] = 0x7f;  /* GAIN direct */
    machine.dsp.regs[0x6c] = 0x1f;  /* the noise's fastest rate */
    snes_dsp_write(0x4C, 0x02);     /* KON voice 1 */
    snes_frame();
    CHECK(machine.dsp.noise != 0x4000);
    {
        int nonzero = 0, negative = 0, positive = 0;
        /* the ring is circular: the frame's samples end at ring_w */
        for (unsigned k = 0; k < 15; k++) { /* ~17 samples a frame */
            const int v = machine.dsp.ring[(machine.dsp.ring_w - 2 - 2 * k) & 8191];
            if (v) nonzero++;
            if (v < 0) negative++;
            if (v > 0) positive++;
        }
        CHECK(nonzero > 10 && negative > 1 && positive > 1);
    }
    machine.dsp.regs[0x3d] = 0;
    machine.dsp.regs[0x6c] = 0;

    /* the timers: the period is the target (0 = 256): T0 at 8000/8 = 1000 Hz, T2 at 64000/8 */
    CHECK(machine.smp.ports_out[0] == 0x12);
    /* on the console the SPC700's writes to $F0-$FF reach the RAM below as
     * well (the snes9x profile, which drops the ports, turns the flag off) */
    CHECK(machine.smp.ram[0xf4] == 0x12);
    CHECK(machine.smp.ram[0xf2] == 0x4c && machine.smp.ram[0xf3] == 1);
    machine.smp.control = 0x07;
    machine.smp.ram[0xfa] = 8; machine.smp.ram[0xfc] = 8;
    const uint8_t t0 = machine.smp.timer_out[0], t2 = machine.smp.timer_out[2];
    snes_frame();
    const uint8_t d0 = (uint8_t)(machine.smp.timer_out[0] - t0);
    const uint8_t d2 = (uint8_t)(machine.smp.timer_out[2] - t2);
    CHECK(d0 >= 14 && d0 <= 19);   /* ~1000 Hz over one frame */
    CHECK(d2 >= 128 && d2 <= 138); /* ~8000 Hz over one frame */
    machine.smp.control = 0;

    /* the timer outputs answer at $FD-$FF (the $FF index once ran off the
     * three-entry array into the IPL's state byte): a three-instruction
     * SPC program copies T2OUT into A-RAM $00 through the port itself */
    machine.smp.timer_out[0] = 0x11; machine.smp.timer_out[1] = 0x22;
    machine.smp.timer_out[2] = 0x33;
    machine.smp.ram[0x300] = 0xe5; machine.smp.ram[0x301] = 0xff;
    machine.smp.ram[0x302] = 0x00;                                /* mov a,$00ff */
    machine.smp.ram[0x303] = 0xc5; machine.smp.ram[0x304] = 0x00;
    machine.smp.ram[0x305] = 0x00;                                /* mov $0000,a */
    machine.smp.ram[0x306] = 0x2f; machine.smp.ram[0x307] = 0xfb; /* bra self */
    machine.smp.pc = 0x0300;
    machine.smp.halted = 0;
    snes_frame();
    CHECK(machine.smp.ram[0x00] == 0x03); /* the outputs are 4 bits wide */
}

static void interrupt_test(int emulation, int interpreter) {
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.cpu.e = emulation;
    machine.cpu.k = 0x81;
    machine.cpu.pc = 0x9234;
    machine.cpu.s = emulation ? 0x01ff : 0x1fff;
    machine.cpu.p = SNES_P_X | SNES_P_D;
    if (interpreter) {
        machine.cpu.nmi_pending = 1;
        snes_run(&machine.cpu, emulation ? 7 : 8);
    } else snes_take_interrupt(&machine.cpu, emulation ? 0xfffa : 0xffea);
    CHECK(machine.cpu.k == 0);
    CHECK(machine.cpu.pc == 0x8000);
    CHECK(machine.cpu.s == (emulation ? 0x01fc : 0x1ffb));
    CHECK(machine.wram[emulation ? 0x01ff : 0x1ffe] == 0x92);
    CHECK(machine.wram[emulation ? 0x01fe : 0x1ffd] == 0x34);
    CHECK(machine.wram[emulation ? 0x01fd : 0x1ffc] == (emulation ? 0x28 : 0x18));
    if (!emulation) CHECK(machine.wram[0x1fff] == 0x81);
    CHECK((machine.cpu.p & (SNES_P_I | SNES_P_D)) == SNES_P_I);
}

static void cpu_flow_test(void) {
    /* Fetch all JML operands from the original bank before switching. */
    rom[0] = 0x5c; rom[1] = 0x34; rom[2] = 0x92; rom[3] = 0x81;
    rom[0x8001] = 0x78; rom[0x8002] = 0x56;
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    snes_run(&machine.cpu, 4);
    CHECK(machine.cpu.k == 0x81 && machine.cpu.pc == 0x9234);
    /* JSL from bank 00 into its 80 mirror, then RTL returns to bank 00. */
    rom[0] = 0x22; rom[1] = 0x10; rom[2] = 0x80; rom[3] = 0x80;
    rom[0x10] = 0x6b;
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    snes_run(&machine.cpu, 8);
    CHECK(machine.cpu.k == 0x80 && machine.cpu.pc == 0x8010);
    CHECK(machine.cpu.s == 0x1fc);
    CHECK(machine.wram[0x1ff] == 0 && machine.wram[0x1fe] == 0x80 && machine.wram[0x1fd] == 3);
    snes_run(&machine.cpu, 14);
    CHECK(machine.cpu.k == 0 && machine.cpu.pc == 0x8004 && machine.cpu.s == 0x1ff);

    /* WAI remains asleep across slices and resumes after NMI at the next byte. */
    rom[0] = 0xcb; rom[1] = 0xea;
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    snes_run(&machine.cpu, 20);
    CHECK(machine.cpu.waiting && machine.cpu.pc == 0x8001);
    snes_run(&machine.cpu, 40);
    CHECK(machine.cpu.waiting && machine.cpu.pc == 0x8001);
    machine.cpu.nmi_pending = 1;
    snes_run(&machine.cpu, 47);
    CHECK(!machine.cpu.waiting && machine.cpu.pc == 0x8000);
    CHECK(machine.wram[0x1ff] == 0x80 && machine.wram[0x1fe] == 1);
}

static void cpu_indirect_bank_test(void) {
    /* JMP (abs) and JMP [abs] read their pointer from bank 0, not PBR;
     * JMP (abs,X) reads it from the program bank. */
    static uint8_t ind_rom[0x10000];
    memset(ind_rom, 0, sizeof ind_rom);
    ind_rom[0] = 0x6c; ind_rom[1] = 0x1e; ind_rom[2] = 0x00;
    snes_init(ind_rom, sizeof ind_rom, 0, 0, 0, 0, 0, 0);
    machine.cpu.k = 0xc0; machine.cpu.pc = 0x8000;
    machine.wram[0x1e] = 0x34; machine.wram[0x1f] = 0x92;
    snes_run(&machine.cpu, 5);
    CHECK(machine.cpu.k == 0xc0 && machine.cpu.pc == 0x9234);

    memset(ind_rom, 0, sizeof ind_rom);
    ind_rom[0] = 0xdc; ind_rom[1] = 0x1e; ind_rom[2] = 0x00;
    snes_init(ind_rom, sizeof ind_rom, 0, 0, 0, 0, 0, 0);
    machine.cpu.k = 0xc0; machine.cpu.pc = 0x8000;
    machine.wram[0x1e] = 0x34; machine.wram[0x1f] = 0x92; machine.wram[0x20] = 0x81;
    snes_run(&machine.cpu, 6);
    CHECK(machine.cpu.k == 0x81 && machine.cpu.pc == 0x9234);

    memset(ind_rom, 0, sizeof ind_rom);
    ind_rom[0] = 0x7c; ind_rom[1] = 0x00; ind_rom[2] = 0x10;
    ind_rom[0x1000] = 0x34; ind_rom[0x1001] = 0x92;
    snes_init(ind_rom, sizeof ind_rom, 0, 0, 0, 0, 0, 0);
    machine.cpu.k = 0xc0; machine.cpu.pc = 0x8000; machine.cpu.x = 0;
    machine.wram[0x1000] = 0x56; machine.wram[0x1001] = 0x78;
    snes_run(&machine.cpu, 6);
    CHECK(machine.cpu.k == 0xc0 && machine.cpu.pc == 0x9234);
}

static void joypad_test(void) {
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    snes_set_joypad(0x8940); /* B, up, right and X */
    snes_bus_write(0x4016, 1);
    CHECK((snes_bus_read(0x4016) & 1) == 1);
    CHECK((snes_bus_read(0x4016) & 1) == 1); /* strobe holds B */
    snes_bus_write(0x4016, 0);
    for (unsigned i = 0; i < 16; i++)
        CHECK((snes_bus_read(0x4016) & 1) == ((0x8940u >> (15 - i)) & 1));
    CHECK((snes_bus_read(0x4016) & 1) == 1);
    CHECK((snes_bus_read(0x4017) & 3) == 0);
    CHECK(snes_bus_read(0x4218) == 0 && snes_bus_read(0x4219) == 0);
    machine.cpu.halted = 1;
    snes_bus_write(0x4200, 1);
    snes_frame();
    CHECK(snes_bus_read(0x4218) == 0x40 && snes_bus_read(0x4219) == 0x89);
    CHECK((snes_bus_read(0x4212) & 1) == 0);
    snes_set_joypad(0x1000);
    CHECK(snes_bus_read(0x4219) == 0x89); /* auto result stays latched */
    snes_frame();
    CHECK(snes_bus_read(0x4218) == 0 && snes_bus_read(0x4219) == 0x10);
    /* Enabling NMI while the VBlank flag is set raises its edge. */
    snes_bus_write(0x4200, 0x81);
    CHECK(machine.cpu.nmi_pending);
}

/* the second port: absent it reads data 0, plugged it shifts like the
 * first and latches into $421A/B */
static void joypad2_test(void) {
    snes_bus_write(0x4016, 1);
    snes_bus_write(0x4016, 0);
    CHECK((snes_bus_read(0x4017) & 0x1f) == 0x1c);
    snes_set_joypad2(0x9000); /* B and Start */
    snes_bus_write(0x4016, 1);
    snes_bus_write(0x4016, 0);
    unsigned got = 0;
    for (unsigned i = 0; i < 16; i++) got = got << 1 | (snes_bus_read(0x4017) & 1);
    CHECK(got == 0x9000);
    CHECK((snes_bus_read(0x4017) & 1) == 1);
    snes_bus_write(0x4200, 0x01);
    snes_frame();
    CHECK(snes_bus_read(0x421a) == 0x00 && snes_bus_read(0x421b) == 0x90);
    snes_bus_write(0x4200, 0x00);
    machine.joy2_present = 0;
}

static void cpu_index_test(void) {
    rom[0] = 0x9b; rom[1] = 0xbb; /* TXY, TYX */
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.cpu.e = 0; machine.cpu.p = 0;
    machine.cpu.x = 0x8001; machine.cpu.y = 0x1234;
    snes_run(&machine.cpu, 2);
    CHECK(machine.cpu.x == 0x8001 && machine.cpu.y == 0x8001 && (machine.cpu.p & SNES_P_N));
    machine.cpu.y = 0;
    snes_run(&machine.cpu, 4);
    CHECK(machine.cpu.x == 0 && machine.cpu.y == 0 && (machine.cpu.p & SNES_P_Z));

    /* TAX, TAY take the index width: 16 bits move B even with M set. */
    rom[0] = 0xaa; rom[1] = 0xa8;
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.cpu.e = 0; machine.cpu.p = SNES_P_M;
    machine.cpu.a = 0x8432;
    snes_run(&machine.cpu, 4);
    CHECK(machine.cpu.x == 0x8432 && machine.cpu.y == 0x8432 && (machine.cpu.p & SNES_P_N));
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.cpu.e = 0; machine.cpu.p = SNES_P_X;
    machine.cpu.a = 0x8432;
    snes_run(&machine.cpu, 4);
    CHECK(machine.cpu.x == 0x32 && machine.cpu.y == 0x32 && !(machine.cpu.p & SNES_P_N));

    rom[0] = 0xb5; rom[1] = 0xf0; /* LDA $f0,X */
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.cpu.e = 0; machine.cpu.p = SNES_P_M | SNES_P_X;
    machine.cpu.x = 0x30; machine.cpu.d = 0;
    machine.wram[0x20] = 0x11; machine.wram[0x120] = 0x22;
    snes_run(&machine.cpu, 4);
    CHECK((machine.cpu.a & 0xff) == 0x22); /* native crosses the page */
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.cpu.x = 0x30;
    machine.wram[0x20] = 0x11; machine.wram[0x120] = 0x22;
    snes_run(&machine.cpu, 4);
    CHECK((machine.cpu.a & 0xff) == 0x11); /* emulation with aligned D wraps */
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.cpu.x = 0x30; machine.cpu.d = 1;
    machine.wram[0x21] = 0x11; machine.wram[0x121] = 0x22;
    snes_run(&machine.cpu, 5);
    CHECK((machine.cpu.a & 0xff) == 0x22); /* unaligned D crosses */

    /* Absolute indexing and the high byte of a word both carry into
     * the next data bank. */
    rom[0] = 0xb9; rom[1] = 0; rom[2] = 0;       /* LDA $0000,Y */
    rom[3] = 0x9d; rom[4] = 0xff; rom[5] = 0xff; /* STA $ffff,X */
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.cpu.e = 0; machine.cpu.p = 0;
    machine.cpu.dbr = 0x7e; machine.cpu.y = 0xffff; machine.cpu.x = 1;
    machine.wram[0xffff] = 0x34; machine.wram[0x10000] = 0x12;
    snes_run(&machine.cpu, 1);
    CHECK(machine.cpu.a == 0x1234);
    snes_run(&machine.cpu, machine.cpu.cycles + 1);
    CHECK(machine.wram[0x10000] == 0x34 && machine.wram[0x10001] == 0x12);

    /* Wide read-modify-write must address the requested word. */
    rom[0] = 0x46; rom[1] = 0x18; rom[2] = 0x06; rom[3] = 0x1c;
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.cpu.e = 0; machine.cpu.p = 0;
    machine.wram[0x18] = 4; machine.wram[0x19] = 1; /* $0104 */
    machine.wram[0x1c] = 0x80; machine.wram[0x1d] = 1; /* $0180 */
    snes_run(&machine.cpu, 6);
    CHECK(machine.wram[0x18] == 0x82 && machine.wram[0x19] == 0);
    snes_run(&machine.cpu, 12);
    CHECK(machine.wram[0x1c] == 0 && machine.wram[0x1d] == 3);

    rom[0] = 0x04; rom[1] = 0x10; /* TSB: Z from A & old memory */
    rom[2] = 0x14; rom[3] = 0x10; /* TRB: same test before clearing */
    rom[4] = 0x89; rom[5] = 0;    /* BIT immediate leaves N and V */
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.cpu.a = 1; machine.cpu.p |= SNES_P_N | SNES_P_V;
    machine.wram[0x10] = 2;
    snes_run(&machine.cpu, 5);
    CHECK(machine.wram[0x10] == 3 && (machine.cpu.p & SNES_P_Z));
    snes_run(&machine.cpu, 10);
    CHECK(machine.wram[0x10] == 2 && !(machine.cpu.p & SNES_P_Z));
    snes_run(&machine.cpu, 13); /* the slow buses have stretched the two */
    CHECK((machine.cpu.p & (SNES_P_N | SNES_P_V | SNES_P_Z)) == (SNES_P_N | SNES_P_V | SNES_P_Z));

    rom[0] = 0x54; rom[1] = 0x7e; rom[2] = 0; /* MVN destination, source */
    rom[0x10] = 0x61; rom[0x11] = 0x72;
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.cpu.e = 0; machine.cpu.p = 0;
    machine.cpu.a = 1; machine.cpu.x = 0x8010; machine.cpu.y = 0x234;
    snes_run(&machine.cpu, 1);
    CHECK(machine.wram[0x234] == 0x61 && machine.wram[0x235] == 0);
    CHECK(machine.cpu.a == 0 && machine.cpu.pc == 0x8000);
    snes_run(&machine.cpu, machine.cpu.cycles + 1);
    CHECK(machine.wram[0x234] == 0x61 && machine.wram[0x235] == 0x72);
    CHECK(machine.cpu.dbr == 0x7e && machine.cpu.a == 0xffff);
    CHECK(machine.cpu.x == 0x8012 && machine.cpu.y == 0x236 && machine.cpu.pc == 0x8003);
}

static void s9x_index_wait_mark_test(void) {
    static const uint8_t ops[] = {0xe8, 0xca, 0xc8, 0x88}; /* INX, DEX, INY, DEY */
    memcpy(rom, ops, sizeof ops);
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.s9x_idle_skip = 1;
    machine.smp.halted = 1;
    for (unsigned i = 0; i < sizeof ops; ++i) {
        machine.cpu_wait_addr = 0x8000;
        snes_run(&machine.cpu, machine.cpu.cycles + 1);
        CHECK(machine.cpu_wait_addr == 0);
        CHECK(machine.cpu.pc == 0x8001 + i);
    }
}

/* The HDMA feeds one unit per line: a direct-mode table paints three red
 * colors then one blue into CGRAM, the repeat entry carrying three units. */
static void hdma_test(void) {
    static const uint8_t table[] = {
        0x83, 0x1f, 0x00, 0x1f, 0x00, 0x1f, 0x00, /* repeat, 3 lines of red */
        0x01, 0x00, 0x7c,                          /* one line of blue */
        0x00,                                      /* end */
    };
    memcpy(rom + 0x100, table, sizeof table);
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    uint8_t *d = machine.dma[0];
    d[0] = 0x02;              /* mode 2: two bytes to one register, A to B */
    d[1] = 0x22;              /* CGDATA */
    d[2] = 0x00; d[3] = 0x81; /* the table at $008100 */
    d[4] = 0x00;
    snes_bus_write(0x2121, 0); /* CGADD = 0 */
    snes_bus_write(0x420c, 1); /* channel 0 on */
    while (machine.scanline < 10) snes_step();
    CHECK(machine.hdma_completed[0] && !machine.hdma_do_transfer[0]);
    CHECK(d[8] == 0x0b && d[9] == 0x81); /* the table pointer ran through */
    CHECK(machine.cgram[0] == 0x1f && machine.cgram[1] == 0x00);
    CHECK(machine.cgram[2] == 0x1f && machine.cgram[3] == 0x00);
    CHECK(machine.cgram[4] == 0x1f && machine.cgram[5] == 0x00);
    CHECK(machine.cgram[6] == 0x00 && machine.cgram[7] == 0x7c);
    CHECK(machine.cgram[8] == 0 && machine.cgram[9] == 0);
    snes_bus_write(0x420c, 0);
}

/* The H/V timer IRQs: an H-IRQ on every line, a V-IRQ on one line, the
 * handler counts in WRAM and clears $4211. */
static void irq_test(void) {
    rom[0] = 0x80; rom[1] = 0xfe; /* the reset code idles at $8000 */
    /* the handler at $008100: PHA, read $4211, INC $30, PLA, RTI */
    const uint8_t handler[] = {0x48, 0xad, 0x11, 0x42, 0xee, 0x30, 0x00, 0x68, 0x40};
    memcpy(rom + 0x100, handler, sizeof handler);
    rom[0x7fee] = rom[0x7ffe] = 0x00; /* IRQ and BRK vectors -> $008100 */
    rom[0x7fef] = rom[0x7fff] = 0x81;
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.cpu.e = 0;
    machine.cpu.p &= (uint8_t)~SNES_P_I;
    snes_bus_write(0x4207, 100); /* HTIME = 100: low byte, then bit 8 */
    snes_bus_write(0x4208, 0);
    snes_bus_write(0x4200, 0x10); /* H-IRQ enabled */
    snes_frame();
    CHECK(machine.wram[0x30] == 262u % 256u); /* one match per line, 8-bit INC */
    CHECK(machine.timeup == 0);       /* the last handler read cleared it */

    machine.wram[0x30] = 0;
    snes_bus_write(0x4200, 0x00);
    snes_bus_write(0x4207, 44); /* HTIME = 300: past the visible cut, the
                                 * match waits for the HDMA boundary */
    snes_bus_write(0x4208, 1);
    snes_bus_write(0x4200, 0x10);
    snes_frame();
    CHECK(machine.wram[0x30] == 262u % 256u);
    snes_bus_write(0x4200, 0x00);
    snes_bus_write(0x4209, 100); /* VTIME = 100 */
    snes_bus_write(0x420a, 0);
    snes_bus_write(0x4200, 0x20); /* V-IRQ enabled */
    machine.wram[0x30] = 0;
    snes_frame();
    CHECK(machine.wram[0x30] == 1);
    machine.wram[0x30] = 0;
    snes_bus_write(0x4200, 0x00);
    /* without the $4211 read the level stays asserted: the handler loops
     * until the line's budget is spent */
    rom[0x100] = 0x40; /* the handler is just RTI */
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.cpu.e = 0;
    machine.cpu.p &= (uint8_t)~SNES_P_I;
    snes_bus_write(0x4207, 100);
    snes_bus_write(0x4208, 0);
    snes_bus_write(0x4200, 0x10);
    snes_frame();
    CHECK(machine.timeup == 1 && machine.cpu.irq_line == 1);
    snes_bus_write(0x4200, 0x00); /* both timers off: the flag drops */
    CHECK(machine.timeup == 0 && machine.cpu.irq_line == 0);
    snes_bus_write(0x4209, 7); /* the low byte alone leaves bit 8 */
    CHECK(machine.vtime == 0x107);
}

/* The bus time of DMA and HDMA comes off the CPU's slices: the transfers
 * book into dma_stolen (18 master clocks of start-up, 8 a channel, 8 a
 * byte, six to the CPU cycle), and a
 * frame of idle loops spends the frame's cycles less what the HDMA took. */
static void timing_test(void) {
    rom[0] = 0x80; rom[1] = 0xfe;
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    /* one channel, 256 bytes, mode 0 to the WRAM port, A fixed on the
     * ROM's first byte ($00:0000 is the WRAM mirror, $00:8000 is ROM) */
    snes_bus_write(0x4300, 0x08);
    snes_bus_write(0x4301, 0x80); /* B = $2180 */
    snes_bus_write(0x4302, 0x00);
    snes_bus_write(0x4303, 0x80); /* A = $00:8000 */
    snes_bus_write(0x4304, 0x00);
    snes_bus_write(0x4305, 0x00);
    snes_bus_write(0x4306, 0x01); /* 256 bytes */
    snes_bus_write(0x420b, 0x01);
    CHECK(machine.dma_stolen == (18 + 8 + 8u * 256) / 6);
    CHECK(machine.wram[0] == 0x80); /* the transfer happened */
    /* one HDMA channel, mode 0, direct: a one-unit table at $00:8100 */
    snes_bus_write(0x4300, 0x00);
    snes_bus_write(0x4301, 0x80);
    snes_bus_write(0x4304, 0x00); /* the table's bank */
    snes_bus_write(0x4302, 0x00);
    snes_bus_write(0x4303, 0x81);
    memset(rom + 0x100, 0, 0x10); /* the earlier tests left tables there */
    rom[0x100] = 0x01; /* one unit */
    rom[0x101] = 0x00; /* then done */
    snes_bus_write(0x420c, 0x01);
    const uint32_t before = machine.cpu.cycles;
    snes_frame();
    /* the frame's full cycles, less what the HDMA took (a table read and
     * one unit): the frame's CPU spend and the stolen time add up */
    const uint32_t spent = machine.cpu.cycles - before;
    /* the bsnes HDMA state machine's aligned init and one-unit run,
     * with the 4 clocks the general DMA left over: 58 master clocks */
    CHECK(machine.dma_stolen == 9 && machine.dma_frac == 4);
    /* to the instruction boundary: the loop is one three-cycle branch, four
     * with the slow ROM's fetch */
    CHECK(spent - (SNES_FRAME_CYCLES - machine.dma_stolen) < 5);
    snes_bus_write(0x420c, 0x00);

    /* a PAL machine runs 312 lines: a longer frame, and the V timer
     * reaches the lines NTSC does not have */
    machine.pal = 1;
    snes_bus_write(0x4209, (uint8_t)300);
    snes_bus_write(0x420a, 300 >> 8);
    snes_bus_write(0x4200, 0x20);
    snes_frame();
    CHECK(machine.cpu.cycles + machine.dma_stolen - machine.frame_start - SNES_PAL_FRAME_CYCLES < 5);
    CHECK(machine.timeup == 1 && machine.vline == 311);
    snes_bus_write(0x4200, 0x00);
    machine.pal = 0;
}

/* The hardware multiply/divide unit: unsigned 8x8 -> $4216/7 (the
 * multiplier left in $4214), unsigned 16/8 -> quotient $4214/5 and remainder
 * $4216/7, /0 = $FFFF and the dividend. */
/* the 6/8/12 master-clock buses: the budget counts 6-clock cycles and the
 * accesses add what a slower region holds the CPU beyond that */
static void speed_test(void) {
    static uint8_t nops[0x10000];
    memset(nops, 0xea, sizeof nops);
    nops[0x7ffc] = 0; nops[0x7ffd] = 0x80;
    snes_init(nops, sizeof nops, 0, 0, 0, 0, 0, 0);
    machine.dram_done = 1; /* isolate the bus-speed budget from the line's refresh */
    CHECK(snes_speed_extra(0x7e0000) == 2 && snes_speed_extra(0x000000) == 2);
    CHECK(snes_speed_extra(0x002100) == 0 && snes_speed_extra(0x004200) == 0);
    CHECK(snes_speed_extra(0x004016) == 6 && snes_speed_extra(0x006000) == 2);
    CHECK(snes_speed_extra(0x008000) == 2 && snes_speed_extra(0x808000) == 2);

    snes_run(&machine.cpu, 700); /* 300 NOPs of 14 clocks */
    CHECK(machine.cpu.pc - 0x8000 == 300 && machine.cpu.cycles == 700);

    snes_init(nops, sizeof nops, 0, 0, 0, 0, 0, 0);
    machine.dram_done = 1;
    snes_bus_write(0x00420d, 1); /* MEMSEL: banks $80 up turn fast */
    CHECK(snes_speed_extra(0x808000) == 0 && snes_speed_extra(0xc00000) == 0);
    CHECK(snes_speed_extra(0x008000) == 2 && snes_speed_extra(0x400000) == 2);
    machine.cpu.k = 0x80;
    snes_run(&machine.cpu, 600); /* 300 NOPs of 12 clocks */
    CHECK(machine.cpu.pc - 0x8000 == 300 && machine.cpu.cycles == 600);
    snes_init(nops, sizeof nops, 0, 0, 0, 0, 0, 0);
    CHECK(!machine.memsel);
}

static void direct_page_cycles_test(void) {
    static uint8_t image[0x8000];
    image[1] = 0x10;
    image[0x7ffd] = 0x80;
    static const uint8_t ops[] = {0x05, 0x24, 0x64, 0x85, 0xa5, 0xa6, 0xe4};
    for (unsigned i = 0; i < sizeof ops; i++) {
        image[0] = ops[i];
        snes_init(image, sizeof image, 0, 0, 0, 0, 0, 0);
        snes_run(&machine.cpu, 1);
        CHECK(machine.cpu.pc == 0x8002);
        CHECK(machine.cpu.cycles * 6 + machine.cpu.slow == 24);
    }
    image[0] = 0xa5; /* Native mode, 16-bit accumulator, unaligned direct page. */
    snes_init(image, sizeof image, 0, 0, 0, 0, 0, 0);
    machine.cpu.e = 0;
    machine.cpu.p &= (uint8_t)~SNES_P_M;
    machine.cpu.d = 1;
    snes_run(&machine.cpu, 1);
    CHECK(machine.cpu.pc == 0x8002);
    CHECK(machine.cpu.cycles * 6 + machine.cpu.slow == 38);

    image[0] = 0xb5; /* The indexed form still owes its internal cycle. */
    snes_init(image, sizeof image, 0, 0, 0, 0, 0, 0);
    snes_run(&machine.cpu, 1);
    CHECK(machine.cpu.cycles * 6 + machine.cpu.slow == 30);

    image[0] = 0xe6; /* INC direct page, two reads and two writes. */
    snes_init(image, sizeof image, 0, 0, 0, 0, 0, 0);
    machine.cpu.e = 0;
    machine.cpu.p &= (uint8_t)~SNES_P_M;
    machine.wram[0x10] = 0xff;
    snes_run(&machine.cpu, 1);
    CHECK(machine.cpu.pc == 0x8002);
    CHECK(machine.wram[0x10] == 0 && machine.wram[0x11] == 1);
    CHECK(machine.cpu.cycles * 6 + machine.cpu.slow == 54);

    image[0] = 0x0a; /* ASL A takes two cycles even with a 16-bit accumulator. */
    snes_init(image, sizeof image, 0, 0, 0, 0, 0, 0);
    machine.cpu.e = 0;
    machine.cpu.p &= (uint8_t)~SNES_P_M;
    machine.cpu.a = 0x0100;
    snes_run(&machine.cpu, 1);
    CHECK(machine.cpu.a == 0x0200 && machine.cpu.pc == 0x8001);
    CHECK(machine.cpu.cycles * 6 + machine.cpu.slow == 14);
}

static void muldiv_test(void) {
    snes_bus_write(0x4202, 15);
    snes_bus_write(0x4203, 17); machine.cpu.cycles += 16;
    CHECK(snes_bus_read(0x4216) == 255 && snes_bus_read(0x4217) == 0);
    CHECK(snes_bus_read(0x4214) == 17 && snes_bus_read(0x4215) == 0);
    snes_bus_write(0x4202, 0xFF); /* 255 times 243 = $F20D */
    snes_bus_write(0x4203, 0xF3); machine.cpu.cycles += 16;
    CHECK(snes_bus_read(0x4216) == 0x0D && snes_bus_read(0x4217) == 0xF2);
    snes_bus_write(0x4204, 0x39); snes_bus_write(0x4205, 0x05); /* $0539 = 1337 */
    snes_bus_write(0x4206, 42); machine.cpu.cycles += 16;
    const unsigned quot = snes_bus_read(0x4214) | snes_bus_read(0x4215) << 8;
    CHECK(quot == 1337 / 42 && snes_bus_read(0x4216) == 1337 % 42);
    CHECK(snes_bus_read(0x4217) == 0);
    snes_bus_write(0x4204, 0x34); snes_bus_write(0x4205, 0x12);
    snes_bus_write(0x4206, 0); machine.cpu.cycles += 16;
    CHECK(snes_bus_read(0x4214) == 0xFF && snes_bus_read(0x4215) == 0xFF);
    CHECK(snes_bus_read(0x4216) == 0x34 && snes_bus_read(0x4217) == 0x12);
}

/* fullsnes, multiply/divide: the result is ready 8 (16) CPU cycles after the
 * start, before that the registers hold intermediate values; RDDIV takes the
 * multiplier */
static __attribute__((unused)) void alu_delay_test(void) {
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    snes_bus_write(0x4202, 0xFF);
    snes_bus_write(0x4203, 0xF3);
    machine.cpu.cycles += 4;
    CHECK((snes_bus_read(0x4216) | snes_bus_read(0x4217) << 8) != 0xF20D);
    machine.cpu.cycles += 4;
    CHECK((snes_bus_read(0x4216) | snes_bus_read(0x4217) << 8) == 0xF20D);
    CHECK(snes_bus_read(0x4214) == 0xF3 && snes_bus_read(0x4215) == 0);
    snes_bus_write(0x4204, 0x39); snes_bus_write(0x4205, 0x05);
    snes_bus_write(0x4206, 42);
    machine.cpu.cycles += 8;
    CHECK((snes_bus_read(0x4214) | snes_bus_read(0x4215) << 8) != 1337 / 42);
    machine.cpu.cycles += 8;
    CHECK((snes_bus_read(0x4214) | snes_bus_read(0x4215) << 8) == 1337 / 42);
    CHECK(snes_bus_read(0x4216) == 1337 % 42);
}

/* fullsnes, auto joypad read: it starts in the first vblank line and ends
 * 4224 master clocks later, until then the registers are not the pads */
static __attribute__((unused)) void joypad_busy_test(void) {
    rom[0] = 0x80; rom[1] = 0xfe;
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    snes_set_joypad(0x8940);
    snes_bus_write(0x4200, 1);
    while (machine.scanline != 225) snes_step();
    while (!(snes_bus_read(0x4212) & 1)) snes_step();
    CHECK((snes_bus_read(0x4218) | snes_bus_read(0x4219) << 8) != 0x8940);
    while (machine.scanline != 229) snes_step();
    CHECK(!(snes_bus_read(0x4212) & 1));
    CHECK((snes_bus_read(0x4218) | snes_bus_read(0x4219) << 8) == 0x8940);
}

/* fullsnes, timing list: a V-only IRQ comes at H=2.5, not at the line's start */
static void virq_position_test(void) {
    rom[0] = 0x80; rom[1] = 0xfe;
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    snes_bus_write(0x4209, 100);
    snes_bus_write(0x420a, 0);
    snes_bus_write(0x4200, 0x20);
    while (!machine.timeup) snes_step();
    CHECK(machine.scanline == 100);
    const int64_t into = (int64_t)machine.irq_arm_master - 6 * (int64_t)machine.line_start;
    CHECK(into >= 8 && into <= 20);
}

/* disabling both timers also drops the match armed for the current line */
static void irq_disable_test(void) {
    rom[0] = 0x80; rom[1] = 0xfe;
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    snes_bus_write(0x4200, 0x10);
    machine.h_match = 1; /* armed by the line in progress */
    snes_bus_write(0x4200, 0);
    CHECK(!machine.h_match);
}

/* fullsnes, $2106: the running vertical block ends before a new size applies */
static void mosaic_block_test(void) {
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    snes_bus_write(0x2106, 0xF1);
    snes_render_line(0, image);
    snes_render_line(1, image);
    snes_bus_write(0x2106, 0x31);
    snes_render_line(5, image);
    CHECK(machine.mosaic_top == 0);
    snes_render_line(16, image);
    CHECK(machine.mosaic_top == 16);
    snes_render_line(19, image);
    CHECK(machine.mosaic_top == 16);
    snes_render_line(20, image);
    CHECK(machine.mosaic_top == 20);
    /* overscan: the next frame starts at line 7, never at line 0 */
    snes_render_line(210, image);
    snes_render_line(7, image);
    CHECK(machine.mosaic_top == 4);
}

/* fullsnes, SRAM mapping: HiROM stacks 8 KiB per bank from $30, LoROM 32 KiB
 * per bank from $70; a few carts hold more than 32 KiB */
static void large_sram_test(void) {
    CHECK(snes_header_sram_size(7) == 131072u);
    snes_init(rom, sizeof rom, 1, 131072, 0, 0, 0, 0);
    snes_bus_write(0x306000, 0x11);
    snes_bus_write(0x316000, 0x22);
    CHECK(snes_bus_read(0x306000) == 0x11 && snes_bus_read(0x316000) == 0x22);
    snes_init(rom, sizeof rom, 0, 131072, 0, 0, 0, 0);
    snes_bus_write(0x700000, 0x33);
    snes_bus_write(0x710000, 0x44);
    CHECK(snes_bus_read(0x700000) == 0x33 && snes_bus_read(0x710000) == 0x44);
}

/* the DSP-1: one command through the bus window (LoROM bank $30, DR below
 * $C000, SR above), then the answers read back low byte first.
 * The math follows the published reverse-engineering; the checks here are
 * the exact ones (multiply, triangle, radius) and two structural ones
 * (the chip-detection command, the target of the screen centre). */
static void dsp1_cmd(uint8_t command, const uint16_t *in, unsigned n, uint16_t *out, unsigned m) {
    snes_bus_write(0x308000, command);
    for (unsigned i = 0; i < n; i++) {
        snes_bus_write(0x308000, (uint8_t)in[i]);
        snes_bus_write(0x308000, (uint8_t)(in[i] >> 8));
    }
    for (unsigned i = 0; i < m; i++) {
        out[i] = snes_bus_read(0x308000);
        out[i] |= (uint16_t)snes_bus_read(0x308000) << 8;
    }
}

static void dsp1_test(void) {
    uint16_t out[4], in[7];
    snes_init(rom, sizeof rom, 0, 0, 1, 0, 0, 0);

    in[0] = 0x1000; in[1] = 0x4000; /* 0.125 * 0.5 */
    dsp1_cmd(0x00, in, 2, out, 1);
    CHECK(out[0] == 0x0800);

    in[0] = 0x4000; in[1] = 0x4000; /* 90 degrees, radius 0.5 */
    dsp1_cmd(0x04, in, 2, out, 2);
    CHECK(out[0] == 0x3fff && out[1] == 0);

    in[0] = 3; in[1] = 4; in[2] = 0;
    dsp1_cmd(0x08, in, 3, out, 2); /* 3² + 4², doubled */
    CHECK(out[0] == 50 && out[1] == 0);

    in[0] = 0x0100;
    dsp1_cmd(0x0f, in, 1, out, 1); /* the chip-detection command */
    CHECK(out[0] == 0);

    /* the projection framework: the target of the screen's centre (H=0,
     * V=0) is the (Cx, Cy) the parameter command answered */
    in[0] = 0; in[1] = 0; in[2] = 0x2000; in[3] = 0x0800; in[4] = 0x1000;
    in[5] = 0; in[6] = 0x2000; /* azimuth east, zenith 45 degrees */
    dsp1_cmd(0x02, in, 7, out, 4);
    const uint16_t cx = out[2], cy = out[3];
    CHECK(cx != 0 || cy != 0); /* the centre slid off the base point */
    in[0] = 0; in[1] = 0;
    dsp1_cmd(0x0e, in, 2, out, 2);
    CHECK(out[0] == cx && out[1] == cy);

    /* the projection of the screen's centre point lands on (0,0) */
    in[0] = 0; in[1] = 0; in[2] = 0x2000; in[3] = 0x0800; in[4] = 0x1000;
    in[5] = 0; in[6] = 0x2000;
    dsp1_cmd(0x02, in, 7, out, 4);
    in[0] = (uint16_t)machine.dsp1.gx; in[1] = machine.dsp1.gy; in[2] = machine.dsp1.gz;
    dsp1_cmd(0x06, in, 3, out, 3);
    CHECK(out[0] == 0 && out[1] == 0 && out[2] != 0);

    /* from $C000 the window is the status register (DRC | RQM, the command
     * done and the chip asking), and a write there is ignored */
    CHECK(snes_bus_read(0x30C000) == 0x84);
    snes_bus_write(0x30C000, 0xff);

    /* a LoROM board with RAM decodes the chip from bank $20 (Fullsnes,
     * "DSP Mapping"); without RAM, banks $20-$2F stay cartridge ROM */
    CHECK(snes_bus_read(0x20C000) != 0x84);
    snes_init(rom, sizeof rom, 0, 8192, 1, 0, 0, 0);
    CHECK(snes_bus_read(0x20C000) == 0x84 && snes_bus_read(0xA0C000) == 0x84);
    CHECK(snes_rom_index(0x20C000) < 0);
}

/* the SuperFX: a small GSU program through the register window — IWT,
 * FROM, MULT, COLOR, PLOT into the GSU's RAM, then STOP (the CPU's IRQ
 * line rises and the go flag clears) */
static void fx_test(void) {
    static const uint8_t prog[] = {
        0xf1, 0x12, 0x00,             /* iwt r1,#$0012 */
        0xf2, 0x04, 0x00,             /* iwt r2,#$0004 */
        0xb1,                         /* from r1 */
        0x82,                         /* mult r2: r0 = 18*4 */
        0xf3, 0x0f, 0x00,             /* iwt r3,#$000f */
        0xb3,                         /* from r3 */
        0x4e,                         /* color: colr = 0x0f */
        0xf1, 0x03, 0x00,             /* iwt r1,#$0003 (x) */
        0xf2, 0x02, 0x00,             /* iwt r2,#$0002 (y) */
        0x4c,                         /* plot (3,2), r1++ */
        0xf2, 0x03, 0x00,             /* iwt r2,#$0003 */
        0x4c,                         /* plot (4,3) */
        0xf1, 0x05, 0x00,             /* iwt r1,#$0005 */
        0xf2, 0x04, 0x00,             /* iwt r2,#$0004 */
        0x4c,                         /* plot (5,4): flushes the y=2 line */
        0x00,                         /* stop */
    };
    memcpy(rom, prog, sizeof prog);
    memset(rom + sizeof prog, 0xea, 64); /* the rest: JMP (self-ish filler) */
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 1, 0);
    memset(machine.fx_ram, 0, sizeof machine.fx_ram); /* it powers up as 0xff */
    snes_bus_write(0x303a, 0x18);      /* scmr: ron, ran, mode 0 (2bpp) */
    snes_bus_write(0x3034, 0x00);      /* pbr = 0, the cache flushed */
    snes_bus_write(0x301e, 0x00);      /* r15 low */
    snes_bus_write(0x301f, 0x00);      /* r15 high: the go flag */
    for (unsigned i = 0; i < 4; i++) snes_frame();
    CHECK(!(machine.fx.sfr & 0x20));   /* the program stopped itself */
    CHECK(machine.fx_irq);             /* and raised the CPU's IRQ line */
    CHECK(snes_bus_read(0x3000) == 0x48 && snes_bus_read(0x3001) == 0);
    /* the plot at (3,2), 2bpp, screen base 0: bytes 4 and 5 of the GSU RAM,
     * bit 4 set in both planes */
    CHECK(machine.fx_ram[4] == 0x10 && machine.fx_ram[5] == 0x10);
    /* the $3031 read clears the request */
    CHECK(snes_bus_read(0x3031) & 0x80);
    CHECK(!machine.fx_irq && !machine.cpu.irq_line);
    
    rom[0] = 0x42;                     /* restore the bus test's byte */
}

static void sa1_write_address(unsigned reg, unsigned address) {
    for (unsigned byte = 0; byte < 3; ++byte)
        snes_sa1_bus_write(reg + byte, (uint8_t)(address >> (8 * byte)));
}

static void sa1_dma_test(void) {
    snes_init(rom, sizeof rom, 0, 0, 0, 1, 0, 0);
    rom[0x5000] = 0x19;
    rom[0x5001] = 0xB7;
    snes_sa1_bus_write(0x2230, 0x80);
    snes_sa1_bus_write(0x2238, 2);
    sa1_write_address(0x2232, 0x00D000);
    snes_bus_write(0x2235, 0xFF);
    CHECK((snes_sa1_bus_read(0x2301) & 0x20) == 0);
    snes_bus_write(0x2236, 7);
    CHECK(snes_bus_read(0x37FF) == 0x19 && snes_bus_read(0x3000) == 0xB7);
    CHECK((snes_sa1_bus_read(0x2301) & 0x20) && !machine.sa1.cpu.irq_line);
    CHECK(!(snes_bus_read(0x2300) & 0x20));
    snes_sa1_bus_write(0x220A, 0x20);
    CHECK(machine.sa1.cpu.irq_line);
    snes_bus_write(0x2202, 0x20);
    CHECK(machine.sa1.cpu.irq_line);
    snes_sa1_bus_write(0x220B, 0x20);
    CHECK(!machine.sa1.cpu.irq_line);

    /* Source and destination wrap independently in the physical RAMs. */
    snes_sa1_bus_write(0x2230, 0x86);
    snes_sa1_bus_write(0x2238, 2);
    sa1_write_address(0x2232, 0x0007FF);
    snes_sa1_bus_write(0x2235, 0xFF);
    snes_sa1_bus_write(0x2236, 0xFF);
    CHECK(!machine.sa1.cpu.irq_line);
    snes_sa1_bus_write(0x2237, 0x43);
    CHECK(snes_bus_read(0x43FFFF) == 0x19 && snes_bus_read(0x440000) == 0xB7);
    CHECK(machine.sa1.cpu.irq_line);

    snes_sa1_bus_write(0x2230, 0x81);
    snes_sa1_bus_write(0x2238, 2);
    sa1_write_address(0x2232, 0x43FFFF);
    sa1_write_address(0x2235, 0x000100);
    CHECK(snes_bus_read(0x3100) == 0x19 && snes_bus_read(0x3101) == 0xB7);

    snes_sa1_bus_write(0x2230, 0x84);
    snes_sa1_bus_write(0x2238, 2);
    sa1_write_address(0x2232, 0xC05000);
    sa1_write_address(0x2235, 0x400100);
    CHECK(snes_bus_read(0x400100) == 0x19 && snes_bus_read(0x400101) == 0xB7);
}

static void sa1_bitmap_test(void) {
    snes_init(rom, sizeof rom, 0, 0, 0, 1, 0, 0);
    snes_sa1_bus_write(0x600000, 0xFF);
    CHECK(snes_bus_read(0x400000) == 0);
    snes_sa1_bus_write(0x2227, 0x80);
    snes_sa1_bus_write(0x600000, 0xFA);
    snes_sa1_bus_write(0x600001, 0xF5);
    CHECK(snes_bus_read(0x400000) == 0x5A);
    CHECK(snes_sa1_bus_read(0x600001) == 5);

    snes_sa1_bus_write(0x2225, 0xA1); /* bitmap window, page 33 */
    snes_sa1_bus_write(0x223F, 0x80); /* 2bpp */
    snes_bus_write(0x410800, 0xE4);
    CHECK(snes_sa1_bus_read(0x846002) == 2);
    snes_sa1_bus_write(0x846002, 0xFF);
    CHECK(snes_bus_read(0x410800) == 0xF4);
    CHECK(snes_sa1_bus_read(0x642003) == 3);
}

static void sa1_conversion_test(void) {
    snes_init(rom, sizeof rom, 0, 0, 0, 1, 0, 0);
    snes_bus_write(0x2226, 0x80);
    snes_bus_write(0x400020, 0xE4); /* tile 2, row 0, pixels 0, 1, 2, 3 */
    snes_bus_write(0x400025, 0xFF); /* tile 2, row 1, right half */
    snes_sa1_bus_write(0x2230, 0xB0);
    snes_bus_write(0x2231, 6); /* 2bpp, two tiles per row */
    sa1_write_address(0x2232, 0x400000);
    snes_bus_write(0x2235, 0xFF);
    snes_bus_write(0x2236, 7);
    CHECK((snes_bus_read(0x2300) & 0x20) && !machine.sa1_cpu_irq);
    CHECK(!(snes_sa1_bus_read(0x2301) & 0x20));
    snes_bus_write(0x2201, 0x20);
    CHECK(machine.sa1_cpu_irq && machine.cpu.irq_line);
    snes_sa1_bus_write(0x220B, 0x20);
    CHECK(machine.sa1_cpu_irq);

    /* The S-CPU's general DMA reads the converted tile from BW-RAM. */
    snes_bus_write(0x2115, 0x80);
    snes_bus_write(0x2116, 0);
    snes_bus_write(0x2117, 0);
    snes_bus_write(0x4300, 1);
    snes_bus_write(0x4301, 0x18);
    snes_bus_write(0x4302, 0x20);
    snes_bus_write(0x4303, 0x60);
    snes_bus_write(0x4304, 0);
    snes_bus_write(0x4305, 16);
    snes_bus_write(0x4306, 0);
    snes_bus_write(0x420B, 1);
    CHECK(snes_bus_read(0x37FF) == 0x50 && snes_bus_read(0x3000) == 0x30);
    CHECK(snes_bus_read(0x400022) == 0x0F && snes_bus_read(0x400023) == 0x0F);
    snes_bus_write(0x2116, 0);
    snes_bus_write(0x2117, 0);
    CHECK(snes_bus_read(0x2139) == 0x50 && snes_bus_read(0x213A) == 0x30);
    snes_bus_write(0x2202, 0x20);
    CHECK(!machine.sa1_cpu_irq && !(snes_bus_read(0x2300) & 0x20));
    snes_bus_write(0x2231, 0x86);
    CHECK(snes_bus_read(0x400020) == 0xE4);

    /* Type 2 alternates register halves and fills two aligned tiles. */
    snes_sa1_bus_write(0x2230, 0xA0);
    snes_sa1_bus_write(0x2231, 0); /* 8bpp */
    sa1_write_address(0x2235, 0x0307FF);
    for (unsigned line = 0; line < 16; ++line) {
        const unsigned reg = 0x2240 + (line & 1) * 8;
        for (unsigned x = 0; x < 8; ++x)
            snes_sa1_bus_write(reg + x, x == (line & 7) ? 0x81 : 0);
    }
    CHECK(snes_bus_read(0x3780) == 0x80 && snes_bus_read(0x37B1) == 0x80);
    CHECK(snes_bus_read(0x3781) == 0 && snes_bus_read(0x37FF) == 1);
    CHECK(!(snes_sa1_bus_read(0x2301) & 0x20));
    CHECK(!(snes_bus_read(0x2300) & 0x20));

    snes_sa1_bus_write(0x2230, 0);
    snes_sa1_bus_write(0x2230, 0xA0);
    snes_sa1_bus_write(0x2231, 1); /* 4bpp */
    sa1_write_address(0x2235, 0x000100);
    for (unsigned x = 0; x < 8; ++x)
        snes_sa1_bus_write(0x2240 + x, x == 0 ? 0xFA : 0);
    CHECK(snes_bus_read(0x3100) == 0 && snes_bus_read(0x3101) == 0x80);
    CHECK(snes_bus_read(0x3110) == 0 && snes_bus_read(0x3111) == 0x80);
}

static unsigned sa1_accesses[4][3], sa1_transfers[3], sa1_steps;

static void count_sa1_access(void *ctx, snes_sa1_space_t space, uint32_t address,
                             snes_sa1_access_t access, uint8_t value) {
    (void)ctx; (void)address; (void)value;
    ++sa1_accesses[space][access];
}

static void count_sa1_transfer(void *ctx, snes_sa1_transfer_t kind,
                               snes_sa1_space_t source, uint32_t from,
                               snes_sa1_space_t target, uint32_t to,
                               unsigned bytes, unsigned bpp) {
    (void)ctx; (void)from; (void)to; (void)bytes;
    CHECK((kind == SNES_SA1_DMA) == (bpp == 0));
    CHECK(kind != SNES_SA1_CHAR1 || (source == SNES_SA1_BWRAM && target == SNES_SA1_IRAM));
    CHECK(kind != SNES_SA1_CHAR2 || (source == SNES_SA1_REG && target == SNES_SA1_IRAM));
    ++sa1_transfers[kind];
}

static void count_sa1_step(void *ctx, uint32_t pc, uint64_t cpu_context) {
    (void)ctx;
    CHECK(pc == 0xD000 && cpu_context == 0);
    ++sa1_steps;
}

static void sa1_coverage_test(void) {
    snes_sa1_sinks.access = count_sa1_access;
    snes_sa1_sinks.transfer = count_sa1_transfer;
    sa1_dma_test();
    sa1_bitmap_test();
    sa1_conversion_test();
    CHECK(sa1_transfers[SNES_SA1_DMA] == 4);
    CHECK(sa1_transfers[SNES_SA1_CHAR1] == 1);
    CHECK(sa1_transfers[SNES_SA1_CHAR2] == 17);
    CHECK(sa1_accesses[SNES_SA1_ROM][SNES_SA1_READ] == 4);
    CHECK(sa1_accesses[SNES_SA1_IRAM][SNES_SA1_WRITE] > 0);
    CHECK(sa1_accesses[SNES_SA1_BWRAM][SNES_SA1_READ] > 0);
    CHECK(sa1_accesses[SNES_SA1_BWRAM][SNES_SA1_WRITE] > 0);
    CHECK(sa1_accesses[SNES_SA1_REG][SNES_SA1_WRITE] > 0);

    const uint8_t reset_lo = rom[0x7FFC], reset_hi = rom[0x7FFD];
    rom[0x7FFC] = 0x23;
    rom[0x7FFD] = 0x81;
    snes_init(rom, sizeof rom, 0, 0, 0, 1, 0, 0);
    CHECK(machine.cpu.pc == 0x8123);
    rom[0x7FFC] = reset_lo;
    rom[0x7FFD] = reset_hi;
    rom[0x5000] = 0xDB; /* STP */
    snes_sa1_sinks.step = count_sa1_step;
    snes_bus_write(0x2204, 0xD0);
    snes_bus_write(0x2200, 0);
    snes_sa1_run(4);
    CHECK(sa1_steps == 1 && sa1_accesses[SNES_SA1_ROM][SNES_SA1_FETCH] == 1);
    memset(&snes_sa1_sinks, 0, sizeof snes_sa1_sinks);
}

static void sa1_test(void) {
    snes_init(rom, sizeof rom, 0, 0, 0, 1, 0, 0);

    /* the arithmetic unit: the operands latch on the MBH write like the
     * S-CPU's own unit latches on its B write */
    snes_sa1_bus_write(0x2250, 0); /* multiply */
    snes_sa1_bus_write(0x2251, 0xfd); snes_sa1_bus_write(0x2252, 0xff); /* -3 */
    snes_sa1_bus_write(0x2253, 0x07); snes_sa1_bus_write(0x2254, 0x00);
    CHECK(snes_sa1_bus_read(0x2306) == 0xeb && snes_sa1_bus_read(0x2307) == 0xff);

    snes_sa1_bus_write(0x2250, 1); /* divide */
    snes_sa1_bus_write(0x2251, 100); snes_sa1_bus_write(0x2252, 0);
    snes_sa1_bus_write(0x2253, 7); snes_sa1_bus_write(0x2254, 0);
    CHECK(snes_sa1_bus_read(0x2306) == 0x0e && snes_sa1_bus_read(0x2307) == 0x00 &&
          snes_sa1_bus_read(0x2308) == 0x02); /* quotient 14, remainder 2 */
    snes_sa1_bus_write(0x2253, 0); snes_sa1_bus_write(0x2254, 0); /* divide by zero */
    CHECK(snes_sa1_bus_read(0x2306) == 0 && snes_sa1_bus_read(0x2307) == 0);

    snes_sa1_bus_write(0x2250, 2); /* the sigma accumulates and clears MB */
    snes_sa1_bus_write(0x2251, 100); snes_sa1_bus_write(0x2252, 0);
    snes_sa1_bus_write(0x2253, 2); snes_sa1_bus_write(0x2254, 0);
    snes_sa1_bus_write(0x2251, 200); snes_sa1_bus_write(0x2252, 0);
    snes_sa1_bus_write(0x2253, 3); snes_sa1_bus_write(0x2254, 0);
    CHECK(snes_sa1_bus_read(0x2306) == 0x20 && snes_sa1_bus_read(0x2307) == 0x03); /* 800 */

    /* the S-CPU cannot reach the unit, and the SA-1 reads the ROM bit by bit */
    snes_bus_write(0x2250, 0); snes_bus_write(0x2251, 9); snes_bus_write(0x2254, 0);
    CHECK(snes_sa1_bus_read(0x2306) == 0x20 && snes_sa1_bus_read(0x2307) == 0x03);
    snes_sa1_bus_write(0x3000, 0x34); snes_sa1_bus_write(0x3001, 0x12); snes_sa1_bus_write(0x3002, 0xab);
    snes_sa1_bus_write(0x2258, 0x84); /* auto mode, 4 bits a read */
    snes_sa1_bus_write(0x2259, 0x00); snes_sa1_bus_write(0x225a, 0x30); snes_sa1_bus_write(0x225b, 0x00);
    CHECK(snes_sa1_bus_read(0x230c) == 0x34 && snes_sa1_bus_read(0x230d) == 0x12);
    CHECK(snes_sa1_bus_read(0x230c) == 0x23 && snes_sa1_bus_read(0x230d) == 0xb1);

    /* the SA-1 answers the message: an I-RAM program reads the S-CPU's
     * nibble at $2200, adds one and hands it back with the IRQ bit */
    static const uint8_t prog[] = {
        0xe2, 0x30,             /* sep #$30 */
        0xad, 0x00, 0x22,       /* lda $2200 */
        0x29, 0x0f,             /* and #$0f */
        0x1a,                   /* inc a */
        0x09, 0x80,             /* ora #$80 */
        0x8d, 0x09, 0x22,       /* sta $2209: the answer and the IRQ */
        0xa9, 0x34,             /* lda #$34 */
        0x8d, 0x0e, 0x22,       /* sta $220e: SIV low */
        0xa9, 0x12,             /* lda #$12 */
        0x8d, 0x0f, 0x22,       /* sta $220f: SIV high */
        0xa9, 0xc6,             /* lda #$c6: irq + ivsw, message 6 */
        0x8d, 0x09, 0x22,       /* sta $2209 again */
        0x80, 0xfe,             /* bra self */
    };
    memcpy(machine.sa1.iram, prog, sizeof prog);
    snes_bus_write(0x2203, 0x00); snes_bus_write(0x2204, 0x30); /* CRV $3000 */
    snes_bus_write(0x2201, 0x80); /* SIE: the SA-1's request reaches the line */
    snes_bus_write(0x2200, 0x05); /* the message, and out of reset */
    snes_frame();
    snes_frame();
    CHECK(machine.sa1.cmeg == 6);
    CHECK(machine.sa1_cpu_irq == 1 && machine.cpu.irq_line);
    CHECK((snes_bus_read(0x2300) & 0x80) != 0 && (snes_bus_read(0x2300) & 0x0f) == 6);
    snes_bus_write(0x2202, 0x80); /* SIC: the request falls */
    CHECK(machine.sa1_cpu_irq == 0);

    /* the memories: the CPU's BW-RAM window lands where the SA-1 reads */
    snes_bus_write(0x2226, 0x80); /* SWEN */
    snes_bus_write(0x006000, 0xab);
    CHECK(snes_sa1_bus_read(0x400000) == 0xab); /* the linear bank $40 */
    CHECK(snes_sa1_bus_read(0x006000) == 0xab); /* the SA-1's window, cbm 0 */
    /* the I-RAM: the S-CPU wrote the program, the SA-1 ran it from $3000 */
    CHECK(machine.sa1.cpu.pc == 0x301c || machine.sa1.cpu.pc == 0x301e);
    /* the SA-1's vector hand: the S-CPU's IRQ vector reads SIV */
    CHECK(snes_bus_read(0x00ffee) == 0x34 && snes_bus_read(0x00ffef) == 0x12);

    /* the SA-1 can point the S-CPU's own IRQ vector */
    snes_bus_write(0x220e, 0x34); snes_bus_write(0x220f, 0x12);
}

static void header_test(void) {
    static const uint32_t sram_sizes[] = {0, 2048, 4096, 8192, 16384, 32768, 65536, 131072, 0};
    for (unsigned i = 0; i < sizeof sram_sizes / sizeof *sram_sizes; i++)
        CHECK(snes_header_sram_size(i) == sram_sizes[i]);
    static const struct { uint8_t map, type; int dsp, fx, sa1; } k[] = {
        {0x31, 0x02, 0, 0, 0}, {0x30, 0x00, 0, 0, 0}, {0x31, 0x05, 1, 0, 0},
        {0x30, 0x03, 1, 0, 0}, {0x20, 0x13, 0, 1, 0}, {0x20, 0x15, 0, 1, 0},
        {0x23, 0x35, 0, 0, 1}, {0x23, 0x33, 0, 0, 1},
    };
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++) {
        rom[0x7fd5] = k[i].map;
        rom[0x7fd6] = k[i].type;
        CHECK(snes_header_dsp1(rom, sizeof rom, 0) == k[i].dsp);
        CHECK(snes_header_fx(rom, sizeof rom, 0) == k[i].fx);
        CHECK(snes_header_sa1(rom, sizeof rom, 0) == k[i].sa1);
    }
    rom[0x7fd5] = rom[0x7fd6] = 0;
}

/* The observation sinks: what each ROM byte was read for, the cartridge RAM,
 * the registers and the transfers */
void snes_trace_step(const snes_cpu_t *cpu, uint32_t pc24, uint64_t ctx) { (void)cpu; (void)pc24; (void)ctx; }
void snes_trace_dyn(const snes_cpu_t *cpu, uint32_t pc24) { (void)cpu; (void)pc24; }
static unsigned seen_rom[SNES_ROM_VRAM + 1], seen_cart[2], seen_io[2], seen_dma, seen_hdma, seen_offset;
static void sink_rom(void *ctx, uint32_t offset, unsigned kind) { (void)ctx; seen_rom[kind]++; seen_offset = offset; }
static void sink_cart(void *ctx, uint32_t offset, unsigned write) { (void)ctx; (void)offset; seen_cart[write]++; }
static void sink_io(void *ctx, uint16_t address, uint8_t value, int write) {
    (void)ctx; (void)address; (void)value; seen_io[write]++;
}
static void sink_dma(void *ctx, unsigned channel, uint32_t abus, uint8_t bbus, uint32_t bytes, unsigned mode) {
    (void)ctx; (void)channel; (void)abus; (void)bbus;
    if (mode & 0x100) seen_hdma += bytes; else seen_dma += bytes;
}

static void sinks_test(void) {
    snes_init(rom, sizeof rom, 0, 8192, 0, 0, 0, 0);
    snes_sinks.rom = sink_rom;
    snes_sinks.cart = sink_cart;
    snes_sinks.io = sink_io;
    snes_sinks.dma = sink_dma;
    (void)snes_bus_read(0x808123);
    CHECK(seen_rom[SNES_ROM_DATA] == 1 && seen_offset == 0x123);
    snes_bus_write(0x700001, 1);
    (void)snes_bus_read(0x700001);
    CHECK(seen_cart[1] == 1 && seen_cart[0] == 1);
    uint8_t *d = machine.dma[0];
    d[0] = 0; d[1] = 0x22; d[2] = 0; d[3] = 0x80; d[4] = 0x80; d[5] = 4; d[6] = 0;
    snes_bus_write(0x420b, 1); /* four ROM bytes to CGDATA */
    CHECK(seen_dma == 4 && seen_rom[SNES_ROM_DMA] == 4 && seen_io[1] >= 5);
    d[1] = 0x18; d[5] = 4;
    snes_bus_write(0x420b, 1); /* four ROM bytes to VMDATAL */
    CHECK(seen_dma == 8 && seen_rom[SNES_ROM_VRAM] == 4);
    CHECK(seen_rom[SNES_ROM_DMA] == 4);
    CHECK(seen_rom[SNES_ROM_DATA] == 1); /* the kind does not outlive its read */
    memset(&snes_sinks, 0, sizeof snes_sinks);
    (void)snes_bus_read(0x808000);
    CHECK(seen_rom[SNES_ROM_DATA] == 1);
}

/* A scanline scheduler may round events to CPU ticks, but that rounding
 * and the final instruction's overrun must not lengthen the next frame. */
static void rdnmi_crossing_test(void) {
    static uint8_t test_rom[0x8000] = {
        0xdb,                    /* STP until the last visible scanline. */
        0xaf, 0x10, 0x42, 0x80, /* LDA $804210 */
        0xdb,
        [0x7ffd] = 0x80,
    };
    for (unsigned crossing = 0; crossing <= 1; ++crossing) {
        snes_init(test_rom, sizeof test_rom, 0, 0, 0, 0, 0, 0);
        snes_run_to_scanline(224, 0);
        snes_cpu_t *cpu = &machine.cpu;
        const uint32_t clock = 225u * 1364u - (crossing ? 24u : 36u);
        cpu->cycles = machine.frame_start + clock / 6u;
        cpu->slow = clock % 6u;
        cpu->pc = 0x8001;
        cpu->halted = 0;
        snes_run(cpu, cpu->cycles + 1);
        CHECK((cpu->a & 0xff) == (crossing ? 0x82 : 0x02));
        snes_run_to_scanline(226, 0);
        /* bits 6-4 are open bus, as on bsnes */
        CHECK((snes_bus_read(0x4210) & 0x8f) == (crossing ? 0x02 : 0x82));
    }
}

static void video_clock_test(void) {
    rom[0] = 0x80; rom[1] = 0xfe; /* BRA with non-dividing instruction cost */
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    uint32_t elapsed = 0;
    for (unsigned field = 0; field < 6; ++field) {
        snes_frame();
        CHECK(6 * machine.frame_start + machine.video_fraction == elapsed);
        CHECK((snes_bus_read(0x213f) >> 7) == (field & 1u));
        elapsed += 262u * 1364u - (field & 1u) * 4u;
    }
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    snes_bus_write(0x2133, 1);
    snes_frame();
    CHECK(machine.scanline == 263);
    snes_frame();
    CHECK(machine.scanline == 262);
}

static void sdd1_test(void) {
    static uint8_t probe[0x8000];
    probe[0x7fd6] = 0x45;
    CHECK(snes_header_sdd1(probe, sizeof probe, 0));
    probe[0x7fd6] = 0x35;
    CHECK(!snes_header_sdd1(probe, sizeof probe, 0));

    uint8_t *cart = calloc(1, 0x400000);
    CHECK(cart);
    cart[0x7ffc] = 0x00; cart[0x7ffd] = 0x80;
    cart[0x008123] = 0x10; /* 1 MiB bank 0, C0:8123 */
    cart[0x000123] = 0x10; /* bank $00:8123, 32 KiB LoROM stride */
    cart[0x100123] = 0x11; /* bank $20:8123 */
    cart[0x018123] = 0x14;
    cart[0x108123] = 0x11; /* 1 MiB bank 1, D0:8123 */
    cart[0x208123] = 0x12; /* 1 MiB bank 2 */
    cart[0x308123] = 0x13; /* 1 MiB bank 3 */
    snes_init(cart, 0x400000, 0, 0, 0, 0, 0, 1);
    /* power-on MMC: C0-CF -> bank 0, D0-DF -> 1, E0-EF -> 2, F0-FF -> 3 */
    CHECK(snes_bus_read(0xc08123) == 0x10);
    CHECK(snes_bus_read(0xc18123) == 0x14);
    CHECK(snes_bus_read(0xd08123) == 0x11);
    CHECK(snes_bus_read(0xe08123) == 0x12);
    CHECK(snes_bus_read(0xf08123) == 0x13);
    /* the LoROM window mirrors $00-$3F into $80-$BF, and the MMC's bank
     * registers remap the $C0-$FF windows */
    CHECK(snes_bus_read(0x208123) == 0x11);
    CHECK(snes_bus_read(0xa08123) == 0x11);
    snes_bus_write(0x4806, 0x01);
    CHECK(snes_bus_read(0x4806) == 0x01);
    CHECK(snes_bus_read(0xe08123) == 0x11);
    snes_bus_write(0x4805, 0xff);
    CHECK(snes_bus_read(0x4805) == 0x8f);
    CHECK(snes_bus_read(0x208123) == 0x10); /* bit 7 redirects $20-$3F */
    snes_reset();
    CHECK(snes_bus_read(0x4806) == 0x02 && snes_bus_read(0xe08123) == 0x12);
    free(cart);
}


/* fullsnes' worked example: the same 64 bytes compressed in the three modes */
static void spc7110_stream_test(uint8_t *cart) {
    static const char text[] = "Test123.ABCDABCDAAAAAAAAaaaabbbbccccdddd7654321076543210.Test123";
    static const uint8_t packed[3][60] = {
       {0x68, 0x91, 0x36, 0x15, 0xf8, 0xbf, 0x42, 0x35, 0x2f, 0x67, 0x3d, 0xb7, 0xaa, 0x05, 0xb4, 0xf7,
        0x70, 0x7a, 0x26, 0x20, 0xea, 0x58, 0x2c, 0x09, 0x61, 0x00, 0xc5, 0x00, 0x8c, 0x6f, 0xff, 0xd1,
        0x42, 0x9d, 0xee, 0x7f, 0x72, 0x87, 0xdf, 0xd6, 0x5f, 0x92, 0x65, 0x00, 0x00},
       {0x4b, 0xf6, 0x80, 0x1e, 0x3a, 0x4c, 0x42, 0x6c, 0xda, 0x16, 0x0f, 0xc6, 0x44, 0xed, 0x64, 0x10,
        0x77, 0xaf, 0x50, 0x00, 0x05, 0xc0, 0x01, 0x27, 0x22, 0xb0, 0x83, 0x51, 0x05, 0x32, 0x4a, 0x1e,
        0x74, 0x93, 0x08, 0x76, 0x07, 0xe5, 0x32, 0x12, 0xb4, 0x99, 0x9e, 0x55, 0xa3, 0xf8, 0x00},
       {0x13, 0xb3, 0x27, 0xa6, 0xf4, 0x5c, 0xd8, 0xed, 0x6c, 0x6d, 0xf8, 0x76, 0x80, 0xa7, 0x87, 0x20,
        0x39, 0x4b, 0x37, 0x1a, 0xcc, 0x3f, 0xe4, 0x3d, 0xbe, 0x65, 0x2d, 0x89, 0x7e, 0x0b, 0x0a, 0xd3,
        0x46, 0xd5, 0x0c, 0x1f, 0xd3, 0x81, 0xf3, 0xad, 0xdd, 0xe8, 0x5c, 0xc0, 0xbd, 0x62, 0xaa, 0xcb,
        0xf8, 0xb5, 0x38, 0x00}};
    for (unsigned mode = 0; mode < 3; ++mode) {
        memset(cart + 0x100000, 0, 0x200);
        const uint8_t entry[4] = {(uint8_t)mode, 0x00, 0x01, 0x00}; /* the stream at $000100 */
        memcpy(cart + 0x100000 + 5 * 4, entry, 4);
        memcpy(cart + 0x100100, packed[mode], sizeof packed[mode]);
        for (unsigned at = 0x4801; at <= 0x4803; ++at) snes_bus_write(at, 0);
        snes_bus_write(0x4804, 5);
        snes_bus_write(0x4809, 64); snes_bus_write(0x480a, 0);
        snes_bus_write(0x4805, 0); snes_bus_write(0x4806, 0);
        CHECK(snes_bus_read(0x480c) & 0x80);
        unsigned wrong = 0;
        for (unsigned i = 0; i < 64; ++i)
            wrong += snes_bus_read(i & 1 ? 0x500000 : 0x4800) != (uint8_t)text[i];
        if (wrong) fprintf(stderr, "SPC7110 mode %u: %u wrong bytes\n", mode, wrong);
        CHECK(!wrong);
        CHECK(snes_bus_read(0x4809) == 0 && snes_bus_read(0x480a) == 0);
        /* a start offset, in rows: 1, 2 or 4 bytes each */
        snes_bus_write(0x480b, 2); snes_bus_write(0x4805, 8); snes_bus_write(0x4806, 0);
        CHECK(snes_bus_read(0x4800) == (uint8_t)text[8 << mode]);
        snes_bus_write(0x480b, 0);
    }
}

/* Cx4: a program of ours in the cartridge, r2 = r0 * r1 */
static void cx4_test(uint8_t *cart) {
    memset(cart, 0, 0x200000);
    memcpy(cart + 0x7fc0, "MEGAMAN X", 9);
    cart[0x7fd5] = 0x20; cart[0x7fd6] = 0xf3;
    static const uint16_t program[5] = {0x6060, 0x9861, 0x6002, 0xe062, 0xfc00};
    for (unsigned i = 0; i < 5; ++i) {
        cart[0x8000 + i * 2] = (uint8_t)program[i];
        cart[0x8001 + i * 2] = (uint8_t)(program[i] >> 8);
    }
    snes_init(cart, 0x200000, 0, 0, 0, 0, 0, 0);
    CHECK(machine.cx4_attached);
    static const uint8_t factors[2][3] = {{3, 0, 0}, {0xfd, 0xff, 0xff}}; /* 3, then -3 */
    static const uint8_t products[2][3] = {{12, 0, 0}, {0xf4, 0xff, 0xff}};
    for (unsigned run = 0; run < 2; ++run) {
        for (unsigned i = 0; i < 3; ++i) {
            snes_bus_write(0x7f80 + i, factors[run][i]);
            snes_bus_write(0x7f83 + i, i ? 0 : 4);
        }
        snes_bus_write(0x7f49, 0x00); snes_bus_write(0x7f4a, 0x80); snes_bus_write(0x7f4b, 0x01);
        snes_bus_write(0x7f4d, 0); snes_bus_write(0x7f4e, 0);
        snes_bus_write(0x7f4f, 0);
        CHECK(machine.cx4.running);
        machine.cpu.cycles += 100;
        CHECK(!(snes_bus_read(0x7f5e) & 0x40));
        for (unsigned i = 0; i < 3; ++i) CHECK(snes_bus_read(0x7f86 + i) == products[run][i]);
    }
    /* the DMA from the cartridge to its RAM */
    snes_bus_write(0x7f40, 0x00); snes_bus_write(0x7f41, 0x80); snes_bus_write(0x7f42, 0x01);
    snes_bus_write(0x7f43, 4); snes_bus_write(0x7f44, 0);
    snes_bus_write(0x7f45, 0x10); snes_bus_write(0x7f46, 0x60);
    snes_bus_write(0x7f47, 0);
    CHECK(snes_bus_read(0x6010) == 0x60 && snes_bus_read(0x6013) == 0x98 && !snes_bus_read(0x6014));
}

static uint8_t upd_read(uint32_t at) { machine.cpu.cycles += 200; return snes_bus_read(at); }
static void upd_write(uint32_t at, uint8_t v) { machine.cpu.cycles += 200; snes_bus_write(at, v); }

/* The NEC chips run a program of ours: the real ones are the user's files.
 * r = k * l * 2, through DR on the 77C25, through the shared RAM on the 96050. */
static void upd_test(uint8_t *cart) {
    static uint8_t firmware[53248];
    static const uint32_t dsp[9] = {
        0x000080,             /* raise RQM */
        0x97c004,             /* wait for a word */
        0x00008a,             /* K = DR, raise RQM */
        0x97c00c,
        0x00009d,             /* L = DR */
        0x310000,             /* A |= the product's low word */
        0x000016,             /* DR = A, raise RQM */
        0x97c01c,
        0xa00020};            /* rest */
    memset(firmware, 0, sizeof firmware);
    for (unsigned i = 0; i < 9; ++i)
        for (unsigned b = 0; b < 3; ++b) firmware[i * 3 + b] = (uint8_t)(dsp[i] >> (16 - 8 * b));
    static const struct { const char *title; uint32_t data, status; uint8_t kind; } boards[2] = {
        {"DUNGEON MASTER", 0x208000, 0x20c000, SNES_UPD_DSP2}, {"TOP GEAR 3000", 0x308000, 0x30c000, SNES_UPD_DSP4}};
    for (unsigned b = 0; b < 2; ++b) {
        memset(cart, 0, 0x200000);
        memcpy(cart + 0x7fc0, boards[b].title, strlen(boards[b].title));
        cart[0x7fd5] = 0x20; cart[0x7fd6] = 0x03;
        snes_init(cart, 0x200000, 0, 0, 0, 0, 0, 0);
        CHECK(machine.upd_attached == boards[b].kind && !machine.dsp1_attached);
        if (!b) {
            CHECK(!snes_upd_ready() && !(upd_read(boards[b].status) & 0x80)); /* no program: silent */
            CHECK(!snes_upd_firmware(firmware, 8191) && snes_upd_firmware(firmware, 8192) == 1);
        }
        CHECK(snes_upd_ready() && (upd_read(boards[b].status) & 0x80));
        static const uint8_t words[4] = {3, 0, 4, 0};
        for (unsigned i = 0; i < 4; ++i) upd_write(boards[b].data, words[i]);
        CHECK(upd_read(boards[b].status) & 0x80);
        CHECK(upd_read(boards[b].data) == 24 && upd_read(boards[b].data) == 0);
        CHECK(!(upd_read(boards[b].status) & 0x80));
    }
    /* a dump that carries the program after the cartridge */
    {
        static uint8_t dump[0x10000 + 8192];
        memcpy(dump, cart, 0x10000);
        memcpy(dump + 0x10000, firmware, 8192);
        CHECK(snes_upd_firmware(firmware, sizeof firmware) == 2); /* another chip's: replaced */
        snes_init(dump, sizeof dump, 0, 0, 0, 0, 0, 0);
        CHECK(snes_upd_ready() && machine.cpu.rom_bytes == 0x10000);
    }
    static const uint32_t st[8] = {
        0x97c000,             /* falls through: no request */
        0xc00004,             /* DP = 0 */
        0x0020fa,             /* K = RAM, DP + 1 */
        0x0000fd,             /* L = RAM */
        0x310000,
        0xc00404,             /* DP = 16 */
        0x00001f,             /* RAM = A */
        0xa0001c};
    memset(cart, 0, 0x200000);
    cart[0x7fd5] = 0x20; cart[0x7fd6] = 0xf6;
    memset(firmware, 0, sizeof firmware);
    for (unsigned i = 0; i < 8; ++i)
        for (unsigned b = 0; b < 3; ++b) firmware[i * 3 + b] = (uint8_t)(st[i] >> (16 - 8 * b));
    snes_init(cart, 0x200000, 0, 0, 0, 0, 0, 0);
    CHECK(machine.upd_attached == SNES_UPD_ST010 && machine.sram_bytes == 4096 && !snes_upd_ready());
    machine.sram[0] = 3; machine.sram[2] = 4;
    CHECK(snes_upd_firmware(firmware, sizeof firmware) == 2);
    snes_upd_reset();
    CHECK(upd_read(0x680020) == 24 && upd_read(0x680021) == 0);
    upd_write(0x680abc, 0x5a);
    CHECK(upd_read(0x680abc) == 0x5a && machine.sram_dirty);
}

/* the header-driven coprocessors added after the initial SNES core */
static void extra_mappers_test(void) {
    static uint8_t cart[0x200000];
    memset(cart, 0, sizeof cart);
    /* OBC1: the 8 KiB window at $6000-$7FFF and the base pointer/nibble registers */
    cart[0] = 0xea;
    cart[0x7fd5] = 0x20; cart[0x7fd6] = 0x25; /* LoROM, OBC1 */
    cart[0x7ffd] = 0x80;
    snes_init(cart, sizeof cart, 0, 0, 0, 0, 0, 0);
    CHECK(machine.obc1_attached);
    snes_bus_write(0x006010, 0x5a);
    CHECK(snes_bus_read(0x006010) == 0x5a && machine.sram[0x10] == 0x5a);
    snes_bus_write(0x007c00, 0x11);
    snes_bus_write(0x007c01, 0x22);
    snes_bus_write(0x007c02, 0x33);
    snes_bus_write(0x007c03, 0x44);
    snes_bus_write(0x007ff5, 0); /* base $1c00 */
    snes_bus_write(0x007ff6, 0);
    CHECK(snes_bus_read(0x007ff0) == 0x11 && snes_bus_read(0x007ff3) == 0x44);
    snes_bus_write(0x007ff4, 0x01);
    CHECK((machine.sram[0x1c00 + 0x200] & 3) == 1);
    snes_bus_write(0x007ff6, 2); /* object 2: its own four bytes, bits 4-5 of the shared one */
    snes_bus_write(0x007ff1, 0x66);
    snes_bus_write(0x007ff4, 0x02);
    CHECK(machine.sram[0x1c09] == 0x66 && machine.sram[0x1e00] == 0x21);
    snes_bus_write(0x007ff5, 1); /* the second list */
    snes_bus_write(0x007ff1, 0x77);
    CHECK(machine.sram[0x1809] == 0x77);
    CHECK(snes_peek(0x007ff1) == 0x77 && snes_peek(0x007ff6) == 2);

    /* S-RTC: set and read back the calendar nibbles */
    memset(cart, 0, sizeof cart);
    cart[0xffd5] = 0x21; cart[0xffd6] = 0x55; /* HiROM, Sharp RTC */
    cart[0xfffd] = 0x80;
    snes_init(cart, sizeof cart, 1, 0, 0, 0, 0, 0);
    CHECK(machine.srtc_attached);
    snes_bus_write(0x002801, 0x0e); /* command */
    snes_bus_write(0x002801, 0x00); /* write */
    const uint8_t vals[12] = {1,2,3,4,5,6,7,8,9,0,2,0};
    for (unsigned i = 0; i < 12; i++) snes_bus_write(0x002801, vals[i]);
    snes_bus_write(0x002801, 0x0d); /* read */
    CHECK(snes_bus_read(0x002800) == 15);
    for (unsigned i = 0; i < 12; i++) CHECK((snes_bus_read(0x002800) & 15) == vals[i]);
    /* the clock itself: 23:59:59 on 28 February 2000, a leap year's Monday */
    static const uint8_t eve[12] = {9,5,9,5,3,2,8,2,2,0,0,10}, leap[13] = {0,0,0,0,0,0,9,2,2,0,0,10,2};
    snes_bus_write(0x002801, 0x0e); snes_bus_write(0x002801, 0x00);
    for (unsigned i = 0; i < 12; i++) snes_bus_write(0x002801, eve[i]);
    snes_rtc_tick(21477272u + 21477272u / 32u);
    snes_bus_write(0x002801, 0x0d);
    CHECK(snes_bus_read(0x002800) == 15);
    for (unsigned i = 0; i < 13; i++) CHECK(snes_bus_read(0x002800) == leap[i]);

    /* SPC7110: ALU, data port and write-protected save RAM */
    memset(cart, 0, sizeof cart);
    cart[0xffd5] = 0x2a; cart[0xffd6] = 0xf5; cart[0xffd8] = 3;
    cart[0xfffc] = 0x00; cart[0xfffd] = 0x80;
    cart[0x100010] = 0x77;
    snes_init(cart, sizeof cart, 1, 8192, 0, 0, 0, 0);
    CHECK(machine.spc7110_attached && !machine.spc7110_rtc_attached);
    snes_bus_write(0x004820, 0x03); snes_bus_write(0x004821, 0x00);
    snes_bus_write(0x004824, 0x04); snes_bus_write(0x004825, 0x00);
    CHECK(snes_bus_read(0x004828) == 12 && snes_bus_read(0x004829) == 0);
    snes_bus_write(0x004811, 0x10); snes_bus_write(0x004812, 0);
    snes_bus_write(0x004813, 0x10); /* the pointer runs over the 1 MiB data ROM, mirrored */
    CHECK(snes_bus_read(0x004810) == 0x77);
    snes_bus_write(0x004830, 0x00);
    snes_bus_write(0x006000, 0x55);
    CHECK(machine.sram[0] == 0); /* closed: the write is lost */
    snes_bus_write(0x004830, 0x80);
    snes_bus_write(0x006000, 0x55);
    CHECK(snes_bus_read(0x006000) == 0x55);

    spc7110_stream_test(cart);
    cx4_test(cart);
    upd_test(cart);
    memset(cart, 0, sizeof cart);
}

/* Cases written from the hardware notes (Fullsnes, SNESdev wiki):
 * LoROM bank decoding above 2 MiB, the $6000-$7FFF expansion area, the
 * WRIO reset value, the DSP-1 data/status windows and SBC's V flag in
 * decimal mode. */
static uint8_t big_rom[0x300000];

static uint8_t exhi_rom[0x600000];

/* ExHiROM: $80-$BF and $C0-$FF see the first 4 MiB, $00-$7D what follows */
static void exhirom_test(void) {
    exhi_rom[0x008000] = 0x21;
    exhi_rom[0x408000] = 0x42;
    snes_init(exhi_rom, sizeof exhi_rom, 2, 0, 0, 0, 0, 0);
    CHECK(snes_bus_read(0x808000) == 0x21 && snes_bus_read(0xc08000) == 0x21);
    CHECK(snes_bus_read(0x008000) == 0x42 && snes_bus_read(0x408000) == 0x42);
}

static void dma_mirror_test(void) {
    snes_init(big_rom, sizeof big_rom, 0, 0, 0, 0, 0, 0);
    snes_bus_write(0x00430F, 0x5A);
    CHECK(snes_bus_read(0x00430B) == 0x5A && snes_bus_read(0x00430F) == 0x5A);
    snes_bus_write(0x00430C, 0x33);
    CHECK(snes_bus_read(0x00430B) == 0x5A);
}

static void sa1_timer_test(void) {
    snes_init(rom, sizeof rom, 0, 0, 0, 1, 0, 0);
    snes_sa1_bus_write(0x3000, 0x80); snes_sa1_bus_write(0x3001, 0xfe); /* bra itself */
    snes_bus_write(0x2203, 0x00); snes_bus_write(0x2204, 0x30);
    snes_bus_write(0x2200, 0x00); /* out of reset */
    snes_sa1_bus_write(0x2212, 10); snes_sa1_bus_write(0x2214, 2);
    snes_sa1_bus_write(0x2210, 0x03); /* H and V: dot 10 of line 2 = cycle 1384 */
    snes_sa1_bus_write(0x2211, 0);
    snes_sa1_run(400); /* 1200 SA-1 cycles */
    CHECK(!(snes_sa1_bus_read(0x2301) & 0x40));
    snes_sa1_run(500);
    CHECK(snes_sa1_bus_read(0x2301) & 0x40);
    (void)snes_sa1_bus_read(0x2302); /* latches both counters */
    CHECK(snes_sa1_bus_read(0x2304) == 2 && snes_sa1_bus_read(0x2305) == 0);
    snes_sa1_bus_write(0x220b, 0x40);
    CHECK(!(snes_sa1_bus_read(0x2301) & 0x40));
    snes_sa1_run(1000); /* the same frame: no second match */
    CHECK(!(snes_sa1_bus_read(0x2301) & 0x40));
}

static void fidelity_test(void) {
    /* LoROM drops only A23: bank $40 starts at 2 MiB, $C0 mirrors $40;
     * a 3 MiB image repeats its last megabyte at 3 MiB (bank $60) */
    big_rom[0x000000] = 0x11;
    big_rom[0x200000] = 0x22;
    big_rom[0x280000] = 0x33;
    big_rom[0x008000] = 0x44;
    snes_init(big_rom, sizeof big_rom, 0, 0, 0, 0, 0, 0);
    CHECK(snes_bus_read(0x008000) == 0x11 && snes_bus_read(0x818000) == 0x44);
    CHECK(snes_bus_read(0x408000) == 0x22);
    CHECK(snes_bus_read(0xC08000) == 0x22);
    CHECK(snes_bus_read(0x400000) == 0x22); /* lower half: the same 32 KiB */
    CHECK(snes_bus_read(0x508000) == 0x33 && snes_bus_read(0x708000) == 0x33);
    CHECK(snes_rom_index(0x408000) == 0x200000 && snes_rom_index(0xC08000) == 0x200000);
    CHECK(snes_peek(0x408000) == 0x22);
    /* a small image still repeats through the upper banks */
    snes_init(big_rom, 0x100000, 0, 0, 0, 0, 0, 0);
    CHECK(snes_bus_read(0x408000) == 0x11 && snes_bus_read(0xC18000) == 0x44);

    /* LoROM leaves $6000-$7FFF to the expansion port: open bus, no SRAM
     * and no ROM; HiROM without SRAM is open there too */
    for (unsigned hirom = 0; hirom < 2; hirom++) {
        snes_init(big_rom, sizeof big_rom, (int)hirom, hirom ? 0 : 8192, 0, 0, 0, 0);
        machine.cpu.mdr = 0x5a;
        CHECK(snes_bus_read(0x206000) == 0x5a);
        snes_bus_write(0x206000, 0x99);
        CHECK(machine.sram[0] == 0);
    }

    /* the programmable I/O port leaves reset at $FF: reading $2137
     * latches the counters without the program touching $4201 */
    snes_init(big_rom, sizeof big_rom, 0, 0, 0, 0, 0, 0);
    CHECK(snes_bus_read(0x004213) == 0xff);

    /* DSP-1: LoROM data below $C000 and status above it, both bytes of a
     * region alike; HiROM data at $6000-$6FFF, status at $7000-$7FFF in
     * banks $00-$1F; the status read is the register's upper byte */
    snes_init(big_rom, 0x100000, 0, 0, 1, 0, 0, 0);
    CHECK(snes_bus_read(0x30C000) == 0x84 && snes_bus_read(0x30C000) == 0x84);
    CHECK(snes_bus_read(0x3FFFFF) == 0x84);
    snes_bus_write(0x308001, 0x0f); /* an odd data address is still data */
    CHECK(snes_bus_read(0x30C000) == 0x80); /* a command is open */
    snes_init(big_rom, 0x100000, 1, 0, 1, 0, 0, 0);
    CHECK(snes_bus_read(0x007000) == 0x84 && snes_bus_read(0x1F7FFF) == 0x84);
    CHECK(snes_bus_read(0x9F7000) == 0x84);
    snes_bus_write(0x106001, 0x0f);
    CHECK(snes_bus_read(0x007001) == 0x80);

    /* SBC in decimal mode sets V as the binary subtraction does */
    static const uint8_t sbc_v[] = {0xf8, 0x38, 0xe9, 0x01, 0x38, 0xe9, 0x01};
    memcpy(rom, sbc_v, sizeof sbc_v);
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    machine.cpu.a = 0x80;
    snes_run(&machine.cpu, 6);
    CHECK((machine.cpu.a & 0xff) == 0x79 && (machine.cpu.p & SNES_P_V));
    machine.cpu.a = 0x10;
    snes_run(&machine.cpu, 10);
    CHECK((machine.cpu.a & 0xff) == 0x09 && !(machine.cpu.p & SNES_P_V));

    /* reset leaves the DMA registers at $FF; a general DMA cannot reach
     * the I/O pages through its A address, so reading $4210 that way
     * acknowledges nothing and writing $2180 from there is left alone */
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    CHECK(snes_bus_read(0x004300) == 0xff && snes_bus_read(0x00437b) == 0xff);
    machine.cpu.vblank_flag = 1;
    machine.wram[0] = 0x12;
    static const uint8_t ch[7] = {0x00, 0x80, 0x10, 0x42, 0x00, 0x01, 0x00};
    for (unsigned i = 0; i < 7; i++) snes_bus_write(0x004300 + i, ch[i]);
    snes_bus_write(0x00420b, 1); /* one byte from $00:4210 to $2180 */
    CHECK(machine.cpu.vblank_flag == 1);
}

int main(void) {
    sinks_test();
    header_test();
    rom[0] = 0x42;
    rom[0x7ffa] = rom[0x7fea] = rom[0x7ffc] = 0;
    rom[0x7ffb] = rom[0x7feb] = rom[0x7ffd] = 0x80;
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    CHECK(snes_bus_read(0x808000) == 0x42);
    /* LoROM mirrors: banks $40-$7D and $C0+ read the ROM like $00-$3D
     * (Yoshi's Island fetches its data through bank $42) */
    CHECK(snes_bus_read(0x428000) == 0x42 && snes_bus_read(0xc08000) == 0x42);
    hdma_test();
    dma_audio_clock_test();
    s9x_dma_master_clock_test();
    dma_frame_carry_test();
    speed_test();
    spc_test_register_test();
    fx_ram_size_test();
    direct_page_cycles_test();
    muldiv_test();
    irq_test();
    timing_test();
    video_clock_test();
    rdnmi_crossing_test();
    object_limits_test();
    window_math_test();
    modes_test();
    spc_core_test();
    spc_ipl_store_test();
    spc_ipl_compat_cycles_test();
    apu_test();
    /* the LoROM SRAM: banks $70-$7D/$F0-$FF, mirrored on the declared
     * size */
    snes_init(rom, sizeof rom, 0, 8192, 0, 0, 0, 0);
    CHECK(snes_bus_read(0x7f7000) == 0);
    snes_bus_write(0x702001, 0x5a);
    CHECK(machine.sram[1] == 0x5a && machine.sram_dirty);
    CHECK(snes_bus_read(0xf00001) == 0x5a); /* the mirror of bank $F0 */
    machine.sram_dirty = 0;
    snes_bus_write(0x7e6001, 0x99); /* bank $7E is WRAM, never the SRAM */
    CHECK(!machine.sram_dirty && machine.wram[0x6001] == 0x99);
    snes_init(rom, sizeof rom, 0, 2048, 0, 0, 0, 0);
    snes_bus_write(0x700801, 0x77);
    CHECK(machine.sram[1] == 0x77);
    CHECK(snes_bus_read(0x700001) == 0x77); /* the 2 KiB window mirrors */
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    snes_bus_write(0x700001, 0x44);
    CHECK(!machine.sram_dirty && machine.sram[1] == 0);
    /* HiROM: the SRAM at banks $20-$3F and their $A0-$BF mirrors */
    snes_init(rom, sizeof rom, 1, 8192, 0, 0, 0, 0);
    snes_bus_write(0xb06002, 0x31);
    CHECK(machine.sram[2] == 0x31 && snes_bus_read(0x306002) == 0x31);
    machine.sram_dirty = 0;
    snes_bus_write(0x106002, 0x32); /* banks $00-$1F: no SRAM */
    CHECK(!machine.sram_dirty);
    /* LoROM: banks $70-$7D/$F0-$FF below $8000 */
    snes_init(rom, sizeof rom, 0, 8192, 0, 0, 0, 0);
    snes_bus_write(0x700003, 0x41);
    CHECK(machine.sram[3] == 0x41 && snes_bus_read(0xf02003) == 0x41);
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    snes_bus_write(0x800123, 0x56);
    CHECK(snes_bus_read(0x000123) == 0x56);
    snes_bus_write(0x7f0123, 0x78);
    CHECK(snes_bus_read(0x7f0123) == 0x78);
    CHECK(snes_bus_read(0x000123) == 0x56);
    snes_bus_write(0x2181, 0xff);
    snes_bus_write(0x2182, 0xff);
    snes_bus_write(0x2183, 1);
    snes_bus_write(0x2180, 0xa5);
    snes_bus_write(0x2180, 0x5a);
    CHECK(machine.wram[0x1ffff] == 0xa5 && machine.wram[0] == 0x5a);
    CHECK(machine.cpu.wram_addr == 1);
    interrupt_test(0, 0);
    interrupt_test(1, 0);
    interrupt_test(0, 1);
    interrupt_test(1, 1);
    cpu_flow_test();
    cpu_indirect_bank_test();
    video_test();
    object_test();
    joypad_test();
    joypad2_test();
#ifdef SNES_PORT
    /* the port counts no cycles: the product is there at once */
    snes_init(rom, sizeof rom, 0, 0, 0, 0, 0, 0);
    snes_bus_write(0x4202, 0xFF);
    snes_bus_write(0x4203, 0xF3);
    CHECK((snes_bus_read(0x4216) | snes_bus_read(0x4217) << 8) == 0xF20D);
#else
    alu_delay_test();
    joypad_busy_test();
#endif
    virq_position_test();
    irq_disable_test();
    mosaic_block_test();
    large_sram_test();
    cpu_index_test();
    s9x_index_wait_mark_test();
    dsp1_test();
    fx_test();
    sa1_test();
    sa1_coverage_test();
    sdd1_test();
    extra_mappers_test();
    frame_step_test();
    s9x_interrupt_dispatch_test();
    warm_reset_test();
    fidelity_test();
    exhirom_test();
    dma_mirror_test();
    sa1_timer_test();
    return 0;
}

