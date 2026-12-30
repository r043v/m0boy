/* F5 then F7 in the DOS window bring back the CPU, the services and the RAM. */
#define SDL_MAIN_HANDLED
#include "dos_window.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void) {
    enum { RAM = 1 << 20 };
    static DosDisplay display;
    static DosServices services;
    static DosX86 cpu;
    uint8_t *ram = calloc(RAM, 1);
    const DosX86Bus bus = {.direct = ram, .direct_size = RAM, .program_path = "dos_window_state"};
    CHECK(ram && dos_window_open(&display));
    ram[1234] = 1;
    cpu.reg[0] = 2;
    services.video_mode = 3;
    display.pc.commands = PC_CMD_SAVE;
    CHECK(dos_window_run(&display, &services, &bus, &cpu, ram));
    ram[1234] = 9;
    cpu.reg[0] = 9;
    services.video_mode = 9;
    display.pc.commands = PC_CMD_LOAD;
    CHECK(dos_window_run(&display, &services, &bus, &cpu, ram));
    CHECK(ram[1234] == 1 && cpu.reg[0] == 2 && services.video_mode == 3);
    dos_window_close(&display);
    remove("dos_window_state.state");
    free(ram);
    return 0;
}
