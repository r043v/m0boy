/* SAMD21 clock registers of the common META board (DS40001882L 15.8, 17.8):
 * the DPLL bits of PCLKSR and the source of generator 6. */
#include "samd21.h"
#include <stdio.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

int main(void) {
    static const uint8_t flash[0x400] = {0x00, 0x80, 0x00, 0x20, 0x01, 0x41};
    static uint16_t pixels[SAMD21_W * SAMD21_H];
    static Samd21 b;
    if (samd21_init(&b, flash, sizeof flash, 0x4000u, pixels)) return 1;

    /* PCLKSR: DPLLLCKR bit 15, DPLLLCKF bit 16; bits 9 and 10 are the brown-out's */
    CHECK((m0_machine_read(&b.m, 0x4000080cu, 4) & 0x18600u) == 0);
    m0_machine_write(&b.m, 0x40000844u, 2, 1);          /* DPLLCTRLA.ENABLE */
    CHECK((m0_machine_read(&b.m, 0x4000080cu, 4) & 0x18600u) == 0x18000u);

    /* GENCTRL: ID 3:0, SRC 12:8, GENEN 16, IDC 17 */
    m0_machine_write(&b.m, 0x40000c04u, 0x30806u, 4);   /* generator 6 from FDPLL96M */
    CHECK(b.gclk6_pll == 1);
    m0_machine_write(&b.m, 0x40000c04u, 0x10705u, 4);   /* generator 5 does not change it */
    CHECK(b.gclk6_pll == 1);
    m0_machine_write(&b.m, 0x40000c04u, 0x10706u, 4);   /* generator 6 from DFLL48M */
    CHECK(b.gclk6_pll == 0);

    if (!failures) puts("samd21 clocks ok");
    return failures != 0;
}
