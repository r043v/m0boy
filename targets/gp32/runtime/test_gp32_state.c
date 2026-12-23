#include "gp32_state.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
    static S3c2400 soc;
    static Gp32Host host;
    /* SUBS pc, lr, #4 at the low FIQ vector. */
    uint8_t rom[32] = {[28] = 4, 0xf0, 0x5e, 0xe2};
    soc.bus.boot_rom = rom;
    soc.bus.boot_rom_size = sizeof rom;
    Arm920t *cpu = &soc.cpu;
    Arm920tConfig config = {.bus = &soc.bus};
    arm920t_reset(cpu, config, false);
    arm920t_set_status(cpu, 0x3f);
    cpu->r[8] = 108;
    cpu->r[13] = 113;
    cpu->r[15] = 0x42;
    cpu->fiq_line = true;
    CHECK(arm920t_step(cpu) == ARM920T_EXCEPTION && cpu->r[15] == 28);
    cpu->fiq_line = false;
    cpu->r[8] = 208;
    cpu->r[13] = 213;

    size_t size;
    uint8_t *data = gp32_state_pack(&soc, &host, 42, &size);
    CHECK(data);
    arm920t_reset(cpu, config, true);
    CHECK(gp32_state_unpack(&soc, &host, 42, data, size));
    free(data);

    CHECK(cpu->config.bus == &soc.bus && cpu->r[8] == 208 && cpu->r[13] == 213);
    CHECK(arm920t_step(cpu) == ARM920T_INSTRUCTION);
    CHECK(cpu->cpsr == 0x3f && cpu->r[15] == 0x42);
    CHECK(cpu->r[8] == 108 && cpu->r[13] == 113);
    cpu->control |= 8192;
    cpu->fiq_line = true;
    CHECK(arm920t_step(cpu) == ARM920T_EXCEPTION && cpu->r[15] == 0xffff001c);
    CHECK(cpu->r[8] == 208 && cpu->r[13] == 213);
    return 0;
}
