#include "../../common/runtime/armv4t_state.h"
#include <stdio.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
    for (unsigned model = 0; model < 2; ++model) {
        Armv4tState cpu;
        armv4t_reset(&cpu, (Armv4tModel)model, 1);
        uint32_t base = model ? 0xffff0000u : 0;
        CHECK(cpu.r[15] == base && cpu.cpsr == 0xd3);
        CHECK(!armv4t_interrupt(&cpu, 1, 1));
        armv4t_status(&cpu, A4_USR | A4_Z);
        for (unsigned r = 0; r < 15; ++r) cpu.r[r] = r;
        armv4t_status(&cpu, A4_SYS | A4_Z);
        CHECK(cpu.r[13] == 13 && cpu.r[14] == 14);
        armv4t_exchange(&cpu, 0x103);
        CHECK(cpu.r[15] == 0x102 && (cpu.cpsr & A4_T));
        CHECK(armv4t_interrupt(&cpu, 1, 0));
        CHECK(cpu.r[14] == 0x106 && cpu.r[15] == base + 24 && cpu.r[12] == 12);
        CHECK(cpu.cpsr == (A4_IRQ | A4_I | A4_Z));
        cpu.r[13] = 0x1234;
        CHECK(armv4t_interrupt(&cpu, 1, 1));
        CHECK(cpu.r[15] == base + 28 && cpu.r[14] == base + 28);
        CHECK(!cpu.r[8] && !cpu.r[12] && cpu.r[7] == 7 && !cpu.r[13]);
        cpu.r[8] = 0xface;
        armv4t_restore(&cpu, cpu.r[14] - 4);
        CHECK(cpu.r[15] == base + 24 && cpu.r[8] == 8 && cpu.r[13] == 0x1234);
        armv4t_restore(&cpu, cpu.r[14] - 4);
        CHECK(cpu.r[15] == 0x102 && cpu.cpsr == (A4_SYS | A4_Z | A4_T));
        CHECK(cpu.r[13] == 13 && cpu.r[14] == 14);
        CHECK(armv4t_interrupt(&cpu, 1, 1) && cpu.r[8] == 0xface);
        armv4t_restore(&cpu, cpu.r[14] - 4);
        for (unsigned i = 1; i <= 4; ++i) {
            armv4t_exception(&cpu, (Armv4tException)i, 0x102);
            CHECK(cpu.r[15] == base + i * 4);
            CHECK(cpu.r[14] == (i <= 2 ? 0x104 : i == 3 ? 0x106 : 0x10a));
            armv4t_restore(&cpu, 0x103);
            CHECK(cpu.r[15] == 0x102 && cpu.cpsr == (A4_SYS | A4_Z | A4_T));
        }
        armv4t_exchange(&cpu, 0x102);
        CHECK(cpu.r[15] == 0x100 && !(cpu.cpsr & A4_T));
    }
    return 0;
}
