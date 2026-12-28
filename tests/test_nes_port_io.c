/* The true port's constant I/O fast path must return the same bytes as the
 * faithful bus for $4015-$4017, open-bus upper bits included. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nes.h"
#include "nes_gen.h"

#define CHECK(c, msg) do { if (!(c)) { \
    fprintf(stderr, "nes_port_io: FAIL %s (line %d)\n", msg, __LINE__); exit(1); } } while (0)

static uint8_t prg[32768], chr[8192];

static void boot(void) {
    nes_init(prg, sizeof prg, chr, sizeof chr, 0);
    machine.input = NES_A | NES_B | NES_START;
    machine.input2 = NES_SELECT | NES_RIGHT;
    machine.strobe = 0;
    machine.shift[0] = machine.shift[1] = 0;
    machine.pad_reads = 0;
}

int main(void) {
    boot();
    nes_bus_write(0x4016, 1);
    CHECK(nes_bus_read(0x4016) == 0x41, "faithful strobe pressed");
    boot();
    machine.strobe = 1;
    CHECK(nes_gen_port_io_rd(0x4016) == 0x41, "port strobe pressed upper bits");
    boot();
    machine.strobe = 1;
    CHECK(nes_gen_port_io_rd(0x4017) == 0x40, "port strobe second pad released");

    boot();
    nes_bus_write(0x4016, 1);
    nes_bus_write(0x4016, 0);
    uint8_t faithful[24];
    for (unsigned i = 0; i < 12; i++) {
        faithful[i] = nes_bus_read(0x4016);
        faithful[12 + i] = nes_bus_read(0x4017);
    }
    CHECK(faithful[0] == 0x41 && faithful[1] == 0x41 &&
          faithful[2] == 0x40 && faithful[3] == 0x41, "faithful latch bits and open bus");
    CHECK(faithful[8] == 0x41 && faithful[9] == 0x41, "faithful empty shifter high");

    boot();
    nes_bus_write(0x4016, 1);
    nes_bus_write(0x4016, 0);
    for (unsigned i = 0; i < 12; i++) {
        const uint8_t a = nes_gen_port_io_rd(0x4016);
        const uint8_t b = nes_gen_port_io_rd(0x4017);
        CHECK(a == faithful[i], "port $4016 sequence matches faithful");
        CHECK(b == faithful[12 + i], "port $4017 sequence matches faithful");
    }
    boot();
    nes_gen_port_io_wr(0x4016, 1);
    nes_gen_port_io_wr(0x4016, 0);
    CHECK(nes_bus_read(0x4016) == 0x41, "port latch visible on the faithful bus");
    boot();
    nes_bus_write(0x4016, 1);
    CHECK(nes_gen_port_io_rd(0x4016) == 0x41, "faithful latch visible on the port");
    boot();
    for (uint8_t v = 0; v < 2; v++) {
        nes_bus_write(0x4017, v);
        CHECK(nes_gen_port_io_rd(0x4015) == nes_bus_read(0x4015), "port $4015 matches faithful");
    }
    puts("nes port io ok");
    return 0;
}
