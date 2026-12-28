/* The frozen on-disk and exchange layouts: existing fields keep their size and offset, and the fields added
 * for SCU timers, Sound Request edge, VDP1 erase TVM and SYSRES live in padding holes and are copied by
 * saturn_state_dump() into the exchange SaturnStateDump. */
#include "saturn.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(SaturnState) == 8499680, "SaturnState keeps its on-disk size");
_Static_assert(sizeof(SaturnStateDump) == 8499648, "SaturnStateDump keeps its exchange size");
_Static_assert(offsetof(SaturnState, cdb) == 13176 && offsetof(SaturnState, wram) == 19152, "live header layout");
_Static_assert(offsetof(SaturnState, vdp1_regs) == 3693264 && offsetof(SaturnState, vdp2_regs) == 4221681, "live memory layout");
_Static_assert(offsetof(SaturnState, scu_dsp) == 4222648 && offsetof(SaturnState, smpc_done) == 4224856, "live device layout");
_Static_assert(offsetof(SaturnState, backup) == 4224977 && offsetof(SaturnState, bios_default_vectors) == 4290513, "live late layout");
_Static_assert(offsetof(SaturnState, divide_until) == 4305344 && offsetof(SaturnState, cart_ram) == 4305360, "live cart layout");
_Static_assert(offsetof(SaturnState, cdx) == 8499664, "live extra CD fields at the end");
_Static_assert(offsetof(SaturnStateDump, cdb) == 12648 && offsetof(SaturnStateDump, wram) == 18624, "dump header layout");
_Static_assert(offsetof(SaturnStateDump, vdp1_regs) == 3692736 && offsetof(SaturnStateDump, vdp2_regs) == 4221153, "dump memory layout");
_Static_assert(offsetof(SaturnStateDump, scu_dsp) == 4222120 && offsetof(SaturnStateDump, smpc_done) == 4224328, "dump device layout");
_Static_assert(offsetof(SaturnStateDump, backup) == 4224449 && offsetof(SaturnStateDump, bios_default_vectors) == 4290497, "dump late layout");
_Static_assert(offsetof(SaturnStateDump, divide_until) == 4305328 && offsetof(SaturnStateDump, cart_ram) == 4305344, "dump cart layout");
/* The added fields occupy the old padding holes (existing offsets unchanged on both layouts). */
_Static_assert(offsetof(SaturnState, scu_timer1_cycles) == 12084 && offsetof(SaturnState, sound_req) == 13165, "live holes 1");
_Static_assert(offsetof(SaturnState, scu_timer0_count) == 4224780 && offsetof(SaturnState, scu_timer1_value) == 4224782, "live holes 2");
_Static_assert(offsetof(SaturnState, vdp1_erase_tvm) == 4224795 && offsetof(SaturnState, scu_timer0_line) == 4224803, "live holes 3");
_Static_assert(offsetof(SaturnState, system_reset_pending) == 4291025, "live hole 4");
_Static_assert(offsetof(SaturnStateDump, scu_timer1_cycles) == 748 && offsetof(SaturnStateDump, sound_req) == 12635, "dump holes 1");
_Static_assert(offsetof(SaturnStateDump, scu_timer0_count) == 4224252 && offsetof(SaturnStateDump, scu_timer1_value) == 4224254, "dump holes 2");
_Static_assert(offsetof(SaturnStateDump, vdp1_erase_tvm) == 4224267 && offsetof(SaturnStateDump, scu_timer0_line) == 4224275, "dump holes 3");
_Static_assert(offsetof(SaturnStateDump, system_reset_pending) == 4291009, "dump hole 4");

int main(void)
{
    Saturn *s = calloc(1, sizeof *s);
    SaturnStateDump *d = calloc(1, sizeof *d);
    if (!s || !d) return 2;
    saturn_reset(s, 0x06004000u, 0x06008000u);
    s->state.scu_timer1_cycles = 0x11223344u;
    s->state.sound_req = 0x5au;
    s->state.scu_timer0_count = 0x0123u;
    s->state.scu_timer1_value = 0x01ffu;
    s->state.vdp1_erase_tvm = 4u;
    s->state.scu_timer0_line = 7u;
    s->state.system_reset_pending = 1u;
    saturn_state_dump(s, d);
    int fail = 0;
#define SAME(field) do { if (d->field != s->state.field) { printf("FAIL: dump %s\n", #field); fail = 1; } } while (0)
    SAME(scu_timer1_cycles); SAME(sound_req); SAME(scu_timer0_count); SAME(scu_timer1_value);
    SAME(vdp1_erase_tvm); SAME(scu_timer0_line); SAME(system_reset_pending);
#undef SAME
    puts(fail ? "saturn state dump: FAIL" : "saturn state dump: ok");
    free(d); free(s);
    return fail;
}
