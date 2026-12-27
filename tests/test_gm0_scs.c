/* gm0's SCS, SYSCTRL and GCLK registers, from the SAMD21 datasheet and the
 * ARMv6-M reference manual (gm0.c is included: its registers are static). */
#undef NDEBUG
#include <assert.h>
#define main gm0_main
#include "../targets/m0plus/gm0/gm0.c"
#undef main

int main(void) {
    reset_core();
    emuTarget = TGT_META;
    /* SysTick: the reload value the firmware writes is the period */
    scs_write(0xe000e014u, 23999u, 0xffffffffu);
    scs_write(0xe000e018u, 0, 0xffffffffu);
    assert(scs_read(0xe000e014u) == 23999u);
    sysTickPend = 0;
    tickCount += 23999u;
    tc_process(0);
    assert(!sysTickPend);
    tickCount += 1u;
    tc_process(0);
    assert(sysTickPend);
    /* without TICKINT it counts and does not pend; disabled it does neither */
    scs_write(0xe000e010u, 5u, 0xffffffffu);
    sysTickPend = 0;
    sysTickCountFlag = 0;
    tickCount += 24000u;
    tc_process(0);
    assert(!sysTickPend && (scs_read(0xe000e010u) & (1u << 16)));
    scs_write(0xe000e010u, 0, 0xffffffffu);
    tickCount += 48000u;
    tc_process(0);
    assert(!sysTickPend && !(scs_read(0xe000e010u) & (1u << 16)));
    /* GENCTRL: ID in bits 3:0, SRC in 12:8, GENEN bit 16; source 8 is the FDPLL96M */
    periph_write(0x40000c04u, 0x00030806u, 0xffffffffu);
    assert(gclk6Pll);
    periph_write(0x40000c04u, 0x00010706u, 0xffffffffu); /* generator 6 back on the DFLL48M */
    assert(!gclk6Pll);
    /* PCLKSR: DPLLLCKR bit 15, DPLLLCKF bit 16 */
    dpllOn = 1;
    assert((periph_read(0x4000080cu, 0xffffffffu) & 0x18600u) == 0x18000u);
    return 0;
}
