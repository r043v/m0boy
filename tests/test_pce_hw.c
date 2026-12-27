/* Hardware behaviour of the PC Engine runtime, written from the references
 * (HuC6280/HuC6270/HuC6260 manuals, PSG manual, Charles MacDonald's
 * pcetech.txt), not from the implementation. */
#include "pce.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern __typeof__(machine) machine;

static uint8_t rom[0x60000];

static void boot(uint32_t bytes) {
    pce_init(rom, bytes);
    machine.cpu.mpr[0] = 0xFF;
    machine.cpu.mpr[1] = 0xF8;
    huc6280_map(&machine.cpu);
}

static void step(uint16_t pc) {
    machine.cpu.pc = pc;
    huc6280_run(&machine.cpu, machine.cpu.cycles + 1);
}

/* decimal ADC adjusts both digits and carries out of 99 */
static void test_adc_decimal(void) {
    memset(rom, 0, 0x2000);
    rom[0] = 0x65; rom[1] = 0x10; /* adc $10 */
    rom[0x1FFE] = 0x00; rom[0x1FFF] = 0xE0;
    boot(0x2000);
    for (unsigned a = 0; a < 100; a++)
        for (unsigned m = 0; m < 100; m++)
            for (unsigned c = 0; c < 2; c++) {
                machine.cpu.a = (uint8_t)((a / 10) << 4 | a % 10);
                machine.wram[0x10] = (uint8_t)((m / 10) << 4 | m % 10);
                machine.cpu.p = (uint8_t)(PCE_P_D | PCE_P_I | c);
                step(0xE000);
                const unsigned sum = a + m + c, low = sum % 100;
                const uint8_t want = (uint8_t)((low / 10) << 4 | low % 10);
                assert(machine.cpu.a == want);
                assert((machine.cpu.p & PCE_P_C) == (sum > 99));
                assert(!(machine.cpu.p & PCE_P_Z) == (want != 0));
                assert(!(machine.cpu.p & PCE_P_N) == !(want & 0x80));
            }
}

/* JMP (abs) reads the high byte from the next address, across a page */
static void test_jmp_indirect(void) {
    memset(rom, 0, 0x2000);
    rom[0] = 0x6C; rom[1] = 0xFF; rom[2] = 0x20; /* jmp ($20ff) */
    rom[0x1FFE] = 0x00; rom[0x1FFF] = 0xE0;
    boot(0x2000);
    machine.wram[0xFF] = 0x34;
    machine.wram[0x100] = 0x12;
    machine.wram[0x00] = 0x56;
    step(0xE000);
    assert(machine.cpu.pc == 0x1234);
}

/* a timer period is (reload + 1) * 1024 cycles, with no extra reload tick */
static void test_timer_period(void) {
    static const uint8_t program[] = {
        0x78,             /* sei */
        0xD4,             /* csh */
        0xA9, 0xFF, 0x53, 0x01, /* lda #$ff; tam #$01 */
        0xA9, 0xF8, 0x53, 0x02, /* lda #$f8; tam #$02 */
        0xA2, 0xFF, 0x9A, /* ldx #$ff; txs */
        0x9C, 0x00, 0x0C, /* stz $0c00: reload 0 */
        0xA9, 0x01, 0x8D, 0x01, 0x0C, /* start */
        0xA9, 0x03, 0x8D, 0x02, 0x14, /* timer interrupt only */
        0x58,             /* cli */
        0x80, 0xFE,       /* bra * */
    };
    static const uint8_t handler[] = {
        0xEE, 0x00, 0x20, /* inc $2000 */
        0xD0, 0x03,       /* bne +3 */
        0xEE, 0x01, 0x20, /* inc $2001 */
        0x8D, 0x03, 0x14, /* sta $1403: acknowledge */
        0x40,             /* rti */
    };
    memset(rom, 0, 0x2000);
    memcpy(rom, program, sizeof program);
    memcpy(rom + 0x100, handler, sizeof handler);
    rom[0x1FFA] = 0x00; rom[0x1FFB] = 0xE1;
    rom[0x1FFE] = 0x00; rom[0x1FFF] = 0xE0;
    pce_init(rom, 0x2000);
    for (unsigned i = 0; i < 60; i++) pce_frame();
    const unsigned count = machine.wram[0] | machine.wram[1] << 8;
    const unsigned ticks = 60u * 262u * 455u / 1024u; /* 6985 */
    assert(count > ticks - 60 && count <= ticks + 2);
}

/* $1402 reads back the disable bits under the I/O buffer and acknowledges
 * nothing: only a write to $1403 does */
static void test_irq_registers(void) {
    boot(0x2000);
    pce_bus_write(0x1402, 0x05);
    pce_bus_write(0x080F, 0xFF); /* fills the I/O buffer */
    machine.timer_irq = 1;
    assert(pce_bus_read(0x1402) == 0xFD);
    assert(machine.timer_irq == 1);
    pce_bus_write(0x1403, 0);
    assert(machine.timer_irq == 0);
}

/* reading the colour table high byte sets bits 7-1 and advances the address;
 * the address registers are write-only */
static void test_vce_read(void) {
    boot(0x2000);
    pce_bus_write(0x0402, 0);
    pce_bus_write(0x0403, 0);
    pce_bus_write(0x0404, 0x34);
    pce_bus_write(0x0405, 0x01);
    pce_bus_write(0x0404, 0x56);
    pce_bus_write(0x0405, 0x00);
    pce_bus_write(0x0402, 0);
    assert(pce_bus_read(0x0404) == 0x34);
    assert(pce_bus_read(0x0405) == 0xFF);
    assert(pce_bus_read(0x0404) == 0x56);
    assert(pce_bus_read(0x0405) == 0xFE);
    assert(pce_bus_read(0x0402) == 0xFF);
    assert(pce_bus_read(0x0400) == 0xFF);
}

static void vdc_reg(unsigned index, unsigned value) {
    vdc_write(&machine.vdc, 0, (uint8_t)index);
    vdc_write(&machine.vdc, 2, (uint8_t)value);
    vdc_write(&machine.vdc, 3, (uint8_t)(value >> 8));
}

static void vdc_setup(void) {
    vdc_reset(&machine.vdc);
    vdc_reg(0x0C, 0x1702); /* VSW 2, VDS $17 */
    vdc_reg(0x0D, 223);
    vdc_reg(0x0E, 3);
    vdc_reg(0x0B, 31);
}

/* RCR $40 is the first active line and $40 + k the k-th line after it, over
 * the whole 262-line frame: one match per frame and none elsewhere */
static void test_raster_compare(void) {
    unsigned first = 0;
    vdc_setup();
    vdc_reg(0x05, 0x80);
    for (unsigned line = 0; line < 262; line++) {
        vdc_line(&machine.vdc, line);
        if (vdc_display_line(&machine.vdc)) { first = line; break; }
    }
    assert(first);
    for (unsigned rcr = 0x40; rcr < 0x40 + 262; rcr++) {
        unsigned matches = 0, at = 0;
        vdc_setup();
        vdc_reg(0x05, 0x84);
        vdc_reg(0x06, rcr);
        for (unsigned frame = 0; frame < 3; frame++)
            for (unsigned line = 0; line < 262; line++) {
                machine.vdc.status = 0;
                vdc_line(&machine.vdc, line);
                if (frame == 2 && (machine.vdc.status & VDCS_RR)) { matches++; at = line; }
            }
        /* the status raised after line N is seen by the CPU during line N+1 */
        const unsigned want = (first + 262 - 1 + (rcr - 0x40)) % 262;
        if (matches != 1 || at != want)
            fprintf(stderr, "rcr %x: %u matches, line %u, want %u\n", rcr, matches, at, want);
        assert(matches == 1 && at == want);
    }
}

/* the first active line shows line BYR of the map, the next one BYR + 1 */
static void test_background_y(void) {
    vdc_setup();
    vdc_reg(0x05, 0x80);
    vdc_reg(0x08, 10);
    unsigned line = 0;
    for (; line < 262; line++) {
        vdc_line(&machine.vdc, line);
        if (vdc_display_line(&machine.vdc)) break;
    }
    assert(machine.vdc.bg_y == 10);
    vdc_line(&machine.vdc, line + 1);
    assert(machine.vdc.bg_y == 11);
}

static uint32_t lfsr_after(uint32_t lfsr, unsigned steps) {
    while (steps--) lfsr = ((lfsr << 1) | (((lfsr >> 17) ^ (lfsr >> 12)) & 1)) & 0x3FFFF;
    return lfsr;
}

/* noise clock = 7.16 MHz / (128 * complement of the 5-bit value) */
static void test_noise_frequency(void) {
    for (unsigned value = 0; value < 31; value += 30) {
        psg_t p;
        uint8_t samples[11025];
        psg_reset(&p);
        const uint32_t seed = p.lfsr;
        psg_write(&p, 0x00, 4);
        psg_write(&p, 0x04, 0x9F);
        psg_write(&p, 0x07, (uint8_t)(0x80 | value));
        psg_render(&p, samples, sizeof samples, 11025);
        const unsigned want = 3579545u / (64u * (31u - value));
        unsigned found = 0;
        for (unsigned steps = want - 2; steps <= want + 1; steps++)
            found |= lfsr_after(seed, steps) == p.lfsr;
        assert(found);
    }
}

/* a waveform write is ignored while the channel is on */
static void test_waveform_write(void) {
    psg_t p;
    psg_reset(&p);
    psg_write(&p, 0x00, 0);
    psg_write(&p, 0x06, 7);
    assert(p.ch[0].waveform[0] == 7 && p.ch[0].waveform_index == 1);
    psg_write(&p, 0x04, 0x9F);
    psg_write(&p, 0x06, 9);
    assert(p.ch[0].waveform[1] == 0 && p.ch[0].waveform_index == 1);
}

/* 384 KiB HuCards: 256 KiB mirrored at $00-$3F, the last 128 KiB at $40-$7F */
static void test_384k_map(void) {
    for (unsigned page = 0; page < 48; page++) rom[page * 0x2000u] = (uint8_t)page;
    boot(0x60000);
    static const uint8_t map[][2] = { { 0x00, 0x00 }, { 0x1F, 0x1F }, { 0x20, 0x00 }, { 0x30, 0x10 },
                                      { 0x40, 0x20 }, { 0x4F, 0x2F }, { 0x50, 0x20 }, { 0x7F, 0x2F } };
    for (unsigned i = 0; i < sizeof map / sizeof *map; i++) {
        machine.cpu.mpr[2] = map[i][0];
        huc6280_map(&machine.cpu);
        assert(machine.cpu.rbase[2] && machine.cpu.rbase[2][0] == map[i][1]);
    }
}

/* a snapshot holds the frame loop's clocks: replaying from it gives the
 * same cycle count, as a rewinding explorer needs */
static void test_snapshot(void) {
    memset(rom, 0, 0x2000);
    rom[0] = 0x80; rom[1] = 0xFE; /* bra * */
    rom[0x1FFE] = 0x00; rom[0x1FFF] = 0xE0;
    pce_init(rom, 0x2000);
    void *snapshot = malloc(pce_snapshot_size());
    pce_frame();
    pce_snapshot_save(snapshot);
    const uint32_t before = machine.cpu.cycles;
    pce_frame();
    const uint32_t frame = machine.cpu.cycles - before;
    for (unsigned i = 0; i < 9; i++) pce_frame();
    pce_snapshot_load(snapshot);
    pce_frame();
    assert(machine.cpu.cycles - before == frame);
    free(snapshot);
}

int main(int argc, char **argv) {
    static const struct { const char *name; void (*run)(void); } tests[] = {
        { "adc", test_adc_decimal }, { "jmp", test_jmp_indirect }, { "timer", test_timer_period },
        { "irq", test_irq_registers }, { "vce", test_vce_read }, { "rcr", test_raster_compare },
        { "byr", test_background_y }, { "noise", test_noise_frequency }, { "wave", test_waveform_write },
        { "map", test_384k_map }, { "snapshot", test_snapshot },
    };
    for (unsigned i = 0; i < sizeof tests / sizeof *tests; i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name)) continue;
        tests[i].run();
    }
    puts("ok: PCE hardware behaviour");
    return 0;
}
