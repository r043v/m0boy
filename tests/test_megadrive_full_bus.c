/* The full Mega Drive machine's VDP ports, DMA, PSG levels and RAM mirrors
 * (md_full_bus.c) against the VDP notes of Charles MacDonald (genvdp) and the
 * hardware overview (gen-hw): no ROM of a game, synthetic CPU wake test. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "md_full.h"

static uint8_t rom[512];
const uint8_t *md_rom = rom;
uint32_t md_rom_size = sizeof rom;

static int failures;
#define CHECK(what, got, want) check(what, (unsigned long)(got), (unsigned long)(want), __LINE__)
static void check(const char *what, unsigned long got, unsigned long want, int line) {
    if (got == want) return;
    printf("FAIL line %d: %s: got %#lx, want %#lx\n", line, what, got, want);
    failures++;
}

static MdFull md;
static void control(uint16_t v) { md_full_write16(&md, 0xc00004u, v); }
static void data(uint16_t v) { md_full_write16(&md, 0xc00000u, v); }
static void reg(unsigned r, unsigned v) { control((uint16_t)(0x8000u | r << 8 | v)); }
/* code: 0x01 VRAM write, 0x05 VSRAM write; dma adds CD5 (and CD4 for a copy) */
static void command(unsigned code, unsigned address) {
    control((uint16_t)((code & 3u) << 14 | (address & 0x3fffu)));
    control((uint16_t)(((code >> 2) & 0xfu) << 4 | address >> 14));
}
static void boot(void) {
    memset(&md, 0, sizeof md);
    md_full_reset(&md);
    reg(1, 0x14); /* DMA enabled, mode 5 */
    reg(15, 2);
}

static void test_dma_fill(void) {
    boot();
    memset(md.vram, 0xee, sizeof md.vram);
    reg(15, 2);
    reg(19, 4); reg(20, 0); reg(23, 0x80);
    command(0x21, 0x100);
    data(0x1234);
    /* the low byte at the address, then `length` high bytes at address ^ 1 */
    CHECK("fill low byte", md.vram[0x100], 0x34);
    for (unsigned i = 0; i < 4; i++) CHECK("fill high byte", md.vram[0x101 + 2 * i], 0x12);
    CHECK("fill leaves the gaps", md.vram[0x102], 0xee);
    CHECK("fill writes length bytes", md.vram[0x109], 0xee);
    CHECK("fill address", md.vdp_addr, 0x108);
}
static void test_dma_copy(void) {
    boot();
    for (unsigned i = 0; i < 4; i++) md.vram[0x200 + i] = (uint8_t)(0xa0 + i);
    memset(md.vram + 0x300, 0, 16);
    reg(15, 4);
    reg(19, 4); reg(20, 0); reg(21, 0x00); reg(22, 0x02); reg(23, 0xc0);
    command(0x30, 0x300);
    for (unsigned i = 0; i < 4; i++) CHECK("copy steps by reg 15", md.vram[0x300 + 4 * i], 0xa0 + i);
    CHECK("copy leaves the gaps", md.vram[0x301], 0);
}
static void test_ports(void) {
    boot();
    command(0x00, 0x400); /* a VRAM read set up */
    md.vram[0x400] = 0x55;
    data(0x1234);
    CHECK("write after a read command is ignored (fault)", md.fault, 0);
    CHECK("write after a read command is ignored (VRAM)", md.vram[0x400], 0x55);

    boot();
    command(0x01, 0x400);
    reg(2, 0x30); /* a register write clears the code */
    data(0x1234);
    CHECK("register write clears the code (fault)", md.fault, 0);
    CHECK("register write clears the code (VRAM)", md.vram[0x400], 0);

    boot();
    command(0x01, 0x400);
    control(0x4000); /* first half of a command */
    data(0x1111);    /* the data port drops it */
    reg(15, 6);
    CHECK("data port write clears the pending half", md.vdp_reg[15], 6);
    CHECK("data port write clears the pending flag", md.vdp_pending, 0);

    boot();
    command(0x01, 0x501); /* odd address: the word is byte swapped */
    data(0x1234);
    CHECK("odd VRAM write, odd byte", md.vram[0x501], 0x12);
    CHECK("odd VRAM write, even byte", md.vram[0x500], 0x34);

    boot();
    command(0x05, 0x00);
    data(0x0123);
    command(0x05, 0x50); /* past the 40 words */
    data(0x0456);
    CHECK("VSRAM past $4F is not stored", md.vsram[0] << 8 | md.vsram[1], 0x0123);
    CHECK("VSRAM past $4F is no fault", md.fault, 0);
}
static void test_ram_mirror(void) {
    boot();
    md_full_write16(&md, 0xe00010u, 0xbeef);
    CHECK("work RAM mirrored below $FF0000", md.ram[0x10] << 8 | md.ram[0x11], 0xbeef);
    CHECK("mirror read", md_full_read16(&md, 0xfe0010u), 0xbeef);
    md_full_write8(&md, 0xe10020u, 0x5a);
    CHECK("mirror byte write", md_full_read8(&md, 0xff0020u), 0x5a);
    CHECK("no fault", md.fault, 0);
}
/* one frame with every PSG channel at attenuation 15, channel 0's period given */
static unsigned psg_frame(uint16_t period, int16_t *s) {
    boot();
    md_full_write8(&md, 0xc00011u, (uint8_t)(0x80 | (period & 15)));
    md_full_write8(&md, 0xc00011u, (uint8_t)(period >> 4));
    for (unsigned ch = 0; ch < 4; ch++) md_full_write8(&md, 0xc00011u, (uint8_t)(0x9f | ch << 5));
    md.frames = 1;
    md_full_sound_frame(&md);
    return md_full_audio_read(&md, s, 768);
}
/* whatever the tone, nothing of it reaches the output */
static void test_psg_silence(void) {
    static int16_t still[2 * 768], tone[2 * 768];
    const unsigned n = psg_frame(0, still);
    CHECK("sound rendered", n > 0 && psg_frame(0x80, tone) == n, 1);
    CHECK("attenuation 15 is silent", memcmp(still, tone, n * 4u) != 0, 0);
}

/* ---- Picture modes: the expected colours follow the Genesis Technical Overview (11: priority and
 * shadow/highlight, interlace mode) and genvdp (13, 16, 17). */
#define RED 0x000eu
#define GREEN 0x00e0u
static uint32_t row[320];
static void vram16(unsigned a, unsigned v) { md.vram[a] = (uint8_t)(v >> 8); md.vram[a + 1] = (uint8_t)v; }
static void cram(unsigned i, unsigned v) { command(0x03, i * 2); data((uint16_t)v); }
static void solid(unsigned tile, unsigned colour, unsigned rows) {
    for (unsigned i = 0; i < rows * 4u; i++) md.vram[tile * 32u + i] = (uint8_t)(colour * 0x11u);
}
/* plane A at $C000, B at $E000, window at $B000, sprites at $D800, H scroll at $DC00; H40, 64x32 */
static void picture(void) {
    boot();
    reg(1, 0x54); reg(2, 0x30); reg(3, 0x2c); reg(4, 0x07); reg(5, 0x6c); reg(12, 0x81); reg(13, 0x37);
    reg(16, 0x01); reg(7, 0);
    cram(0, 0x0eee);                      /* backdrop: white */
    cram(1, RED);
    cram(14, GREEN);                      /* colour 14 of palette 0 */
    cram(62, GREEN); cram(63, GREEN);
    solid(1, 1, 8); solid(2, 14, 8); solid(3, 15, 8); solid(4, 1, 8);
}
static void sprite(unsigned n, int x, int y, unsigned tile_word, unsigned link) {
    vram16(0xd800 + n * 8, (unsigned)(y + 128)); vram16(0xd800 + n * 8 + 2, link);
    vram16(0xd800 + n * 8 + 4, tile_word); vram16(0xd800 + n * 8 + 6, (unsigned)(x + 128));
}
static uint32_t pixel(unsigned x, unsigned y) { md_full_render_line(&md, y, row); return row[x]; }

static void test_shadow_highlight(void) {
    const uint32_t white = 0xffffffffu, red = 0xffff0000u, dim_white = 0xff7f7f7fu, dim_red = 0xff7f0000u,
                   lit_white = 0xffffffffu, lit_red = 0xffff8080u, green = 0xff00ff00u;
    picture();
    CHECK("S/H off: backdrop", pixel(0, 0), white);
    reg(12, 0x89);
    CHECK("S/H: backdrop at half intensity", pixel(0, 0), dim_white);
    vram16(0xe000, 1);                    /* plane B, low priority */
    CHECK("S/H: low priority plane shadowed", pixel(0, 0), dim_red);
    vram16(0xc000, 0x8000);               /* a transparent high priority tile of A lights the area */
    CHECK("S/H: priority tile lights what is below", pixel(0, 0), red);
    /* sprites: low priority over a shadowed area, then high priority */
    vram16(0xc000, 0); vram16(0xe000, 0);
    sprite(0, 0, 0, 4, 0);
    CHECK("S/H: low priority sprite shadowed", pixel(0, 0), dim_red);
    sprite(0, 0, 0, 0x8004, 0);
    CHECK("S/H: high priority sprite normal", pixel(0, 0), red);
    sprite(0, 0, 0, 2, 0);
    CHECK("S/H: colour 14 of palette 0 stays normal", pixel(0, 0), green);
    /* operators: palette 3, colour 14 highlights and 15 shadows; the sprite itself is not drawn */
    sprite(0, 0, 0, 0x6002, 0);
    CHECK("highlight operator on shadow: normal", pixel(0, 0), white);
    vram16(0xc000, 0x8000);
    CHECK("highlight operator on normal: highlight", pixel(0, 0), lit_white);
    vram16(0xe000, 0x8001);
    CHECK("a high priority plane covers a low priority highlight operator", pixel(0, 0), red);
    vram16(0xe000, 1);
    CHECK("highlight operator on a lit red pixel", pixel(0, 0), lit_red);
    sprite(0, 0, 0, 0x6003, 0);
    CHECK("shadow operator on a lit pixel", pixel(0, 0), dim_red);
    vram16(0xe000, 0x8001);               /* a high priority plane covers a low priority operator */
    CHECK("covered operator does nothing", pixel(0, 0), red);
}

static void test_interlace_double(void) {
    picture();
    /* plane A tile 1 in 8x16 cells (64 bytes): rows 0 red, row 1 green */
    cram(2, GREEN);
    memset(md.vram, 0, 0x200);
    for (unsigned i = 0; i < 4; i++) { md.vram[64 + i] = 0x11; md.vram[64 + 4 + i] = 0x22; }
    vram16(0xc000, 1);
    reg(12, 0x87);
    md.frames = 0;
    CHECK("interlace 2: even field shows row 0", pixel(0, 0), 0xffff0000u);
    md.frames = 1;
    CHECK("interlace 2: odd field shows row 1", pixel(0, 0), 0xff00ff00u);
    CHECK("interlace: odd frame flag", md_full_read16(&md, 0xc00004u) & 0x10u, 0x10);
    md.frames = 2;
    CHECK("interlace: even frame", md_full_read16(&md, 0xc00004u) & 0x10u, 0);
    /* a sprite: Y counts doubled lines from 256 */
    vram16(0xc000, 0);
    vram16(0xd800, 256); vram16(0xd802, 0); vram16(0xd804, 1); vram16(0xd806, 128);
    CHECK("interlace 2: sprite at the top, even field", pixel(0, 0), 0xffff0000u);
    md.frames = 1;
    CHECK("interlace 2: sprite, odd field", pixel(0, 0), 0xff00ff00u);
}

static void test_plane_quirks(void) {
    picture();
    vram16(0xc000 + 2, 1);                /* row 0, column 1 */
    reg(11, 1);                           /* invalid H scroll mode: per line over eight entries */
    vram16(0xdc00 + 1 * 4, 0xfff8);       /* line 1 of each group of eight: A moved left by 8 */
    CHECK("H scroll mode 1, line 1", pixel(0, 1), 0xffff0000u);
    vram16(0xc000 + 128 * 1 + 2, 1);      /* row 1 */
    CHECK("H scroll mode 1, line 9 reads entry 1", pixel(0, 9), 0xffff0000u);
    reg(11, 0); vram16(0xdc00 + 4, 0);
    reg(16, 0x02);                        /* invalid width: the first row on every line */
    CHECK("width code 2 shows the first row", pixel(8, 100), 0xffff0000u);
    /* window on the left, A scrolled by less than 16: the column after it takes the next one's names */
    picture();
    reg(17, 1);                           /* window over x 0-15 */
    vram16(0xdc00, 4);                    /* A right by 4 */
    vram16(0xc000 + 2 * 4, 1);            /* names column 4: seen at x 36-43, and at 20-27 by the bug */
    CHECK("window bug column takes the next names", pixel(20, 0), 0xffff0000u);
    CHECK("past the bug column A is right", pixel(36, 0), 0xffff0000u);
    vram16(0xdc00, 0);
    CHECK("no bug on a 16-pixel boundary", pixel(20, 0), 0xffffffffu);
}

static uint16_t hv_at(unsigned line_of_frame, unsigned into) {
    md.frame_cycles = (line_of_frame * 3420u + into * 7u + 6u) / 7u;
    return md_full_read16(&md, 0xc00008u);
}
static void test_hv_counter(void) {
    picture();
    CHECK("V counter at the V-int", hv_at(0, 0) >> 8, 0xe0);
    CHECK("V counter $EA", hv_at(10, 0) >> 8, 0xea);
    CHECK("V counter jumps back to $E5", hv_at(11, 0) >> 8, 0xe5);
    CHECK("V counter $FF", hv_at(37, 0) >> 8, 0xff);
    CHECK("V counter line 0", hv_at(38, 0) >> 8, 0);
    for (unsigned h32 = 0; h32 < 2; h32++) {
        reg(12, h32 ? 0 : 0x81);
        const unsigned top = h32 ? 0x93 : 0xb6, again = h32 ? 0xe9 : 0xe5;
        unsigned seen = 0, last = 0, bad = 0;
        uint8_t got[256] = {0};
        for (unsigned c = 0; c < 488; c++) {
            md.frame_cycles = 38u * 3420u / 7u + 1u + c;
            last = md_full_read16(&md, 0xc00008u) & 0xffu;
            if (last > top && last < again) bad++;
            if (!got[last]) { got[last] = 1; seen++; }
        }
        CHECK("H counter stays in its two ranges", bad, 0);
        CHECK("H counter covers the line", seen > (h32 ? 160u : 200u), 1);
    }
}

static unsigned rows_seen, row_max;
static void count_line(void *user, const MdFull *m, unsigned line) {
    (void)user; (void)m; rows_seen++; if (line > row_max) row_max = line;
}
static void run_stopped_frame(void) {
    rows_seen = row_max = 0;
    md.stopped = 1; md.line_hook = count_line;
    md_full_frame(&md, 0);
}
static void test_pal(void) {
    static int16_t s[2 * 1024];
    boot();
    CHECK("NTSC status bit 0", md_full_read16(&md, 0xc00004u) & 1u, 0);
    run_stopped_frame(); run_stopped_frame();
    CHECK("NTSC active lines", rows_seen, 224);
    md_full_audio_read(&md, s, 1024);
    run_stopped_frame();
    unsigned n = md_full_audio_read(&md, s, 1024);
    CHECK("NTSC samples per frame", n >= 735 && n <= 737, 1);
    /* a cartridge for Europe only */
    static uint8_t pal_rom[512];
    memcpy(pal_rom + 0x1f0, "E  ", 3);
    md_rom = pal_rom;
    boot();
    md_rom = rom;
    CHECK("PAL status bit 0", md_full_read16(&md, 0xc00004u) & 1u, 1);
    md.frame_cycles = (0x102u - 224u) * 3420u / 7u + 1u; /* VDP line 258 */
    CHECK("PAL V counter $102", md_full_read16(&md, 0xc00008u) >> 8, 0x02);
    md.frame_cycles += 489u;
    CHECK("PAL V counter jumps to $CA", md_full_read16(&md, 0xc00008u) >> 8, 0xca);
    md.frame_cycles = 0;
    run_stopped_frame(); run_stopped_frame();
    md_full_audio_read(&md, s, 1024);
    run_stopped_frame();
    n = md_full_audio_read(&md, s, 1024);
    CHECK("PAL samples per frame (49.70 Hz)", n >= 886 && n <= 888, 1);
    CHECK("PAL V28 lines", rows_seen, 224);
    reg(1, 0x1c);                         /* V30 */
    run_stopped_frame();
    CHECK("V30 cut on a 224-row host", rows_seen, 224);
    md.mul_fixed |= MD_SCREEN_240;
    run_stopped_frame();
    CHECK("V30 lines", rows_seen, 240);
    CHECK("V30 last row", row_max, 239);
}

static void test_unused_space(void) {
    static uint8_t prog[512];
    prog[0x102] = 0x4e; prog[0x103] = 0x71;
    md_rom = prog;
    boot();
    md.pc = 0x102;
    CHECK("beyond the ROM: the next instruction's high byte", md_full_read16(&md, 0x300000u), 0x4e00);
    CHECK("unused space, odd byte", md_full_read8(&md, 0x400001u), 0);
    md_full_write16(&md, 0x500000u, 0x1234);
    md_full_write8(&md, 0x000100u, 0x55);
    CHECK("writes to ROM and unused space are dropped", md.fault, 0);
    md_full_write16(&md, 0xc0a504u, 0x8f06); /* a VDP mirror */
    CHECK("VDP mirror", md.vdp_reg[15], 6);
    md_full_write16(&md, 0xd8ff04u, 0x8f08);
    CHECK("VDP mirror in $D80000", md.vdp_reg[15], 8);
    CHECK("no fault so far", md.fault, 0);
    md_full_read16(&md, 0x800000u);
    CHECK("$800000 locks up", md.fault, 1);
    boot();
    md_full_read16(&md, 0xd00084u);
    CHECK("an address outside the VDP mirrors locks up", md.fault != 0, 1);
    md_rom = rom;
}

/* Z80 accesses to the 68000 bank window and the fixed VDP window pay the
 * documented bus-arbiter wait states (three Z80 T-states each here, from
 * gen-hw 2.3 and the measured 2-5 range; see md_full_audio.c).  The Z80
 * runs a two-instruction probe: LD A,(8000h/7F00h) then LD (1F00h),A.
 * The first instruction is 13 T-states, so with +3 wait it ends at 16; at
 * target cycle 16 the marker must stay untouched, while target 15 would let
 * a no-wait implementation execute the store.  Target 17 proves the wait
 * is not larger than 3 (the store completes at 29 > 17). */
static void z80_probe(MdFull *m, uint16_t addr) {
    boot();
    static uint8_t bus_rom[4] = { 0x5a, 0, 0, 0 };
    md_rom = bus_rom; md_rom_size = sizeof bus_rom;
    memset(m->zram, 0, sizeof m->zram);
    m->zram[0] = 0x3a; m->zram[1] = (uint8_t)addr; m->zram[2] = (uint8_t)(addr >> 8); /* LD A,(addr) */
    m->zram[3] = 0x32; m->zram[4] = 0x00; m->zram[5] = 0x1f;                            /* LD ($1F00),A */
    m->zram[6] = 0x18; m->zram[7] = 0xfe;                                                /* JR $ */
    m->zram[0x1f00] = 0;
    m->frames = 0;
    m->z80_reset = 1; m->z80_bus = 0;
    m->sound_cpu.cycles = 0;
    m->sound_cpu.pc = 0;
    m->z80_bank = 0;
    m->frame_cycles = 0;
}
static void test_z80_bus_wait(void) {
    /* target 16: LD A,(8000h) with +3 wait reaches 16 and stops before the store */
    MdFull *m = &md;
    z80_probe(m, 0x8000);
    m->frame_cycles = 35; /* floor(35 * 7 / 15) = 16 Z80 cycles */
    (void)md_full_sound_read(m, 0x1f00);
    CHECK("banked read wait: store not reached at 16", m->zram[0x1f00], 0);
    /* target 17: the same first instruction is complete, the store runs (13+3+13=29) */
    z80_probe(m, 0x8000);
    m->frame_cycles = 37; /* floor(37 * 7 / 15) = 17 */
    (void)md_full_sound_read(m, 0x1f00);
    CHECK("banked read wait: store reached at 17", m->zram[0x1f00], 0x5a);
    /* fixed VDP bank $7F00 pays the same wait */
    z80_probe(m, 0x7f00);
    m->frame_cycles = 35;
    (void)md_full_sound_read(m, 0x1f00);
    CHECK("VDP read wait: store not reached at 16", m->zram[0x1f00], 0);
    z80_probe(m, 0x7f00);
    m->frame_cycles = 37;
    (void)md_full_sound_read(m, 0x1f00);
    CHECK("VDP read wait: store reached at 17", m->zram[0x1f00], 0xff);
    md_rom = rom; md_rom_size = sizeof rom;
}

static void wake(void *ctx, const MdFull *m) {
    FILE *f = ctx;
    uint32_t state[] = {m->frames, m->line, m->cycles, m->frame_cycles, m->insn_cycles,
                        m->instructions, m->pc, m->sr, md_full_hash(m)};
    CHECK("V-int vector", m->pc, 0x110);
    if (f) CHECK("wake", fwrite(state, sizeof state, 1, f), 1);
}

static void test_wake(void) {
    const char *path = getenv("MD_WAKE_TRACE");
    FILE *f = path ? fopen(path, "wb") : NULL;
    if (path && !f) { failures++; return; }
    rom[0x79] = 0; rom[0x7a] = 1; rom[0x7b] = 0x10;
    rom[0x100] = 0x60; rom[0x101] = 0xfe; /* BRA.S -2 */
    rom[0x110] = 0x4e; rom[0x111] = 0x73; /* RTE */
    boot();
    md.pc = 0x100; md.a[7] = 0xffff00; md.sr = 0x2000;
    md.exact_clock = 1; md.no_vint0 = 0;
    md.phase_hook = wake; md.phase_on_vint = 1; md.hook_user = f;
    reg(1, 0x34);
    md_full_write8(&md, 0xc00011, 0x80);
    md_full_write8(&md, 0xc00011, 8);
    md_full_write8(&md, 0xc00011, 0x90);
    for (unsigned i = 0; i < 4; ++i) {
        int16_t pcm[2048];
        md_full_frame(&md, 1);
        CHECK("fault", md.fault, 0);
        CHECK("native", md.native_hits > 0 && !md.fallback_hits, 1);
        unsigned n = md_full_audio_read(&md, pcm, 1024);
        CHECK("samples", n > 0, 1);
        if (f) {
            uint32_t end[] = {md.cycles, md.frame_cycles, md.instructions, md_full_hash(&md), n};
            CHECK("end", fwrite(end, sizeof end, 1, f), 1);
            CHECK("pcm", fwrite(pcm, 4, n, f), n);
        }
    }
    CHECK("wait", md.wait_skipped != 0, !getenv("MD_M68K_COUNTED"));
    if (f) fclose(f);
}

static void test_gpgx_dma_blank(void) {
    /* BizHawk 2.9.1 GPGX uses the full blanking rate for CRAM and VSRAM. */
    for (unsigned wide = 0; wide < 2; ++wide) {
        for (unsigned code = 0x23; code <= 0x25; code += 2) {
            for (unsigned vblank = 0; vblank < 2; ++vblank) {
                boot();
                md.mul_fixed = md.exact_clock = 0;
                md.gpgx_bus = 1;
                md.line_master = 3420;
                md.line = vblank ? 225 : 1;
                unsigned start = md.line * 3420u;
                md.frame_cycles = start / 7u;
                md.clock_off = start % 7u;
                reg(1, vblank ? 0x54 : 0x14);
                reg(12, wide ? 0x81 : 0);
                reg(19, 32);
                command(code, 0);
                unsigned elapsed = md.frame_cycles * 7u + md.clock_off - start;
                CHECK("GPGX blank DMA duration", elapsed, 32u * 3420u / (wide ? 204u : 166u));
                CHECK("GPGX blank DMA address", md.vdp_addr, 64);
            }
        }
    }
}

static void test_gpgx_dma_phase(void) {
    for (unsigned phase = 0; phase < 7; ++phase) {
        boot();
        md.mul_fixed = md.exact_clock = 0;
        md.gpgx_bus = 1;
        md.line_master = 3420;
        md.clock_off = phase;
        reg(1, 0x54);
        reg(12, 0x81);
        md.frame_cycles = 490;
        unsigned start = md.cycles;
        /* Two separate H40 VRAM transfers, each 3420 / 9 clocks. */
        for (unsigned n = 1; n <= 2; ++n) {
            reg(19, 1);
            command(0x21, 0x100);
            unsigned end = 3430 + phase + n * 380;
            CHECK("DMA master time", md.frame_cycles * 7 + md.clock_off, end);
            CHECK("DMA CPU charge", md.cycles - start, end / 7 - 490);
        }
        reg(12, 0);
        /* At 6412 + phase only phase zero has room for a full word. */
        md.frame_cycles = 916;
        md.clock_off = phase;
        reg(19, 1);
        command(0x21, 0x100);
        CHECK("DMA line capacity", md.frame_cycles * 7 + md.clock_off, phase ? 6840 + 427 : 6840);
    }
}

static void test_gpgx_fifo_h40_rollover(void) {
    /* GPGX H40: last slot at 3420 + 3380 = 971 * 7 + 3.
     * The next line starts with slots at 352, 820, 948 and 1076. */
    const unsigned slots[] = {6800, 7192, 7660, 7788, 7916};
    for (unsigned width = 1; width <= 2; ++width) {
        for (unsigned phase = 0; phase < 7; ++phase) {
            boot();
            md.mul_fixed = md.exact_clock = 0;
            md.gpgx_bus = 1;
            md.line_master = 3420;
            md.line = 1;
            reg(1, 0x44);
            reg(12, 1);
            md.frame_cycles = 971;
            md.clock_off = phase;
            command(width == 1 ? 3 : 1, 0);
            data(0); data(0); data(0); data(0);
            CHECK("H40 FIFO full", md_full_read16(&md, 0xc00004) & 0x300, 0x100);
            unsigned first = phase >= 3;
            for (unsigned i = 1; i <= 2; ++i) {
                data(0);
                CHECK("H40 FIFO wait across lines", md.frame_cycles * 7u + md.clock_off,
                      slots[first + i * width - 1]);
                CHECK("H40 FIFO refilled", md_full_read16(&md, 0xc00004) & 0x300, 0x100);
            }
        }
    }
}

static void test_gpgx_fifo_width(void) {
    for (unsigned phase = 0; phase < 7; ++phase) {
        boot();
        md.mul_fixed = md.exact_clock = 0;
        md.gpgx_bus = 1;
        md.line_master = 3420;
        md.line = 1;
        reg(1, 0x44);
        reg(12, 0);
        md.frame_cycles = 500;
        md.clock_off = phase;
        command(1, 0);
        data(0); data(0); data(0); data(0);
        md.frame_cycles = 521;
        CHECK("VRAM needs two slots", md_full_read16(&md, 0xc00004) & 0x300, 0x100);
        command(3, 0);
        CHECK("CRAM counts partial VRAM slot", md_full_read16(&md, 0xc00004) & 0x300,
              phase < 3 ? 0x100 : 0);
        data(0);
        CHECK("CRAM fifth write", md.frame_cycles * 7u + md.clock_off, phase < 3 ? 3650 : 3647 + phase);
        data(0);
        CHECK("CRAM sixth write", md.frame_cycles * 7u + md.clock_off, 3930);
        command(1, 0);
        data(0);
        CHECK("VRAM resumes two slots", md.frame_cycles * 7u + md.clock_off, 4390);
    }
}

static void test_gpgx_vdp_phase(void) {
    for (unsigned phase = 0; phase < 7; ++phase) {
        boot();
        md.mul_fixed = md.exact_clock = 0;
        md.gpgx_bus = 1;
        md.line_master = 3420;
        md.clock_off = phase;
        reg(1, 0x44);
        reg(12, 0);
        /* 488 * 7 = 3416, four master clocks before line zero. */
        md.frame_cycles = 488;
        CHECK("GPGX HV rollover", md_full_read16(&md, 0xc00008), phase < 4 ? 0xff84 : 0x0085);
        CHECK("GPGX blanking", md_full_read16(&md, 0xc00004) & 8, phase < 4 ? 8 : 0);

        /* The first H32 slot is at 3420 + 230 = 521 * 7 + 3. */
        md.line = 1;
        md.frame_cycles = 521;
        CHECK("GPGX FIFO empty", md_full_read16(&md, 0xc00004) & 0x300, 0x200);
        command(5, 0);
        data(0);
        CHECK("GPGX FIFO partial", md_full_read16(&md, 0xc00004) & 0x300, 0);

        data(0); data(0); data(0);
        CHECK("GPGX FIFO full", md_full_read16(&md, 0xc00004) & 0x300, 0x100);
        data(0);
        CHECK("GPGX FIFO fifth write", md.frame_cycles * 7u + md.clock_off, phase < 3 ? 3650 : 3930);
        data(0);
        CHECK("GPGX FIFO sixth write", md.frame_cycles * 7u + md.clock_off, phase < 3 ? 3930 : 4230);
        CHECK("GPGX FIFO refilled", md_full_read16(&md, 0xc00004) & 0x300, 0x100);
        unsigned first = phase < 3 ? 4230 : 4390;
        unsigned last = phase < 3 ? 4870 : 5030;
        const unsigned times[] = {first - 1, first, last - 1, last};
        const unsigned flags[] = {0x100, 0, 0, 0x200};
        for (unsigned i = 0; i < 4; ++i) {
            md.frame_cycles = times[i] / 7;
            md.clock_off = times[i] % 7;
            CHECK("GPGX FIFO drain", md_full_read16(&md, 0xc00004) & 0x300, flags[i]);
        }
    }
}

static unsigned phase_seen;
static void check_deadline(void *user, const MdFull *m) {
    (void)user;
    unsigned base = m->frames * 262u * 3420u;
    unsigned target = base + m->phase_line * 3420u + (m->phase_line == 225 ? 788u : 0u);
    CHECK("GPGX line or V-int deadline", m->cycles, (target + 6u) / 7u + m->phase_cycle);
    ++phase_seen;
}

static void test_gpgx_clock(void) {
    const unsigned lines[] = {1, 225, 261};
    for (unsigned i = 0; i < 3; ++i) {
        md_full_reset(&md);
        md.mul_fixed = 0;
        md.gpgx_bus = md.stopped = 1;
        md.line_master = 3420;
        md.exact_clock = md.clock_off = 0;
        md.phase_line = lines[i];
        /* Force a slice past the last line to model instruction overshoot. */
        md.phase_cycle = i == 2 ? 500 : 0;
        md.phase_hook = check_deadline;
        phase_seen = 0;
        for (unsigned f = 1; f <= 7; ++f) {
            md_full_frame(&md, 0);
            unsigned end = f * 262u * 3420u;
            unsigned expected = i == 2 ? (end - 3420u + 6u) / 7u + 500u : (end + 6u) / 7u;
            CHECK("GPGX cumulative cycles", md.cycles, expected);
            CHECK("GPGX carry", md.frame_cycles * 7u + md.clock_off, expected * 7u - end);
        }
        CHECK("GPGX deadlines sampled", phase_seen, 7);
    }
}

int main(void) {
    setenv("DP_MD_GPGX_BUS", "1", 1);
    boot();
    CHECK("Standalone reset ignores TAS compatibility", md.gpgx_bus, 0);
    unsetenv("DP_MD_GPGX_BUS");
    test_wake();
    memset(rom, 0, sizeof rom);
    test_dma_fill();
    test_dma_copy();
    test_ports();
    test_ram_mirror();
    test_psg_silence();
    test_shadow_highlight();
    test_interlace_double();
    test_plane_quirks();
    test_hv_counter();
    test_pal();
    test_unused_space();
    test_z80_bus_wait();
    test_gpgx_clock();
    test_gpgx_vdp_phase();
    test_gpgx_fifo_width();
    test_gpgx_fifo_h40_rollover();
    test_gpgx_dma_phase();
    test_gpgx_dma_blank();
    printf("megadrive_full_bus: %d failure(s)\n", failures);
    return failures != 0;
}
