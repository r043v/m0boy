/* The full Mega Drive machine's VDP ports, DMA, PSG levels and RAM mirrors
 * (md_full_bus.c) against the VDP notes of Charles MacDonald (genvdp) and the
 * hardware overview (gen-hw): no ROM of a game, no CPU run. */
#include <stdio.h>
#include <string.h>
#include "md_full.h"

static const uint8_t rom[512];
const uint8_t *md_rom = rom;
uint32_t md_rom_size = sizeof rom;

static int failures;
#define CHECK(what, got, want) check(what, (unsigned long)(got), (unsigned long)(want), __LINE__)
static void check(const char *what, unsigned long got, unsigned long want, int line) {
    if (got == want) return;
    printf("FAIL line %d: %s: got %#lx, want %#lx\n", line, what, got, want);
    failures++;
}

void md_full_step_native(MdFull *m) { md_full_step_interp(m); } /* no generated code here */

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

int main(void) {
    test_dma_fill();
    test_dma_copy();
    test_ports();
    test_ram_mirror();
    test_psg_silence();
    printf("megadrive_full_bus: %d failure(s)\n", failures);
    return failures != 0;
}
