/* Exercise the ordinary missing-entry path with code in RAM. */
#include "ws.h"
#include "ws_config.h"
#include "ws_gen.h"
#include <stddef.h>

int main(void)
{
    static Ws ws;
    ws.display[0x16] = 158; /* Normal frame length. */
    ws.ram[0] = 0xa4; /* movsb */
    ws.ram[1] = 0xab; /* stosw */
    ws.ram[2] = 0xf4; /* hlt */
    ws.reg[6] = 32;
    ws.reg[7] = 64;
    ws.ram[32] = 42;
    ws.reg[0] = 0x1234;
    ws_gen_fuel = 100;
    if (ws_step_with_video(&ws, NULL, NULL) != WS_STEP_HALTED ||
        ws.line_clock || ws.ram[64] != 42 || ws.ram[65] != 0x34 || ws.ram[66] != 0x12)
        return 1;

    ws.irq_enable = 0x40;
    if (ws_step_with_video(&ws, NULL, NULL) != WS_STEP_OK ||
        ws.line != 1 || ws_gen_fuel != WS_GEN_FUEL)
        return 2;

    ws.halted = false;
    ws.ip = 3;
    ws.ram[3] = 0xeb; /* jmp $ */
    ws.ram[4] = 0xfe;
    ws_gen_fuel = 0;
    if (ws_step_with_video(&ws, NULL, NULL) != WS_STEP_OK ||
        ws.line != 2 || ws_gen_fuel != WS_GEN_FUEL)
        return 3;

    ws.ip = 0;
    if (ws_step(&ws) != WS_STEP_OK || !ws.line_clock)
        return 4;
    return 0;
}
