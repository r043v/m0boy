/* State save/reload on the Saturn runtime: a state saved in the middle of a scanline with SCU Timer 0 and
 * Timer 1 running must replay the same interrupts at the same clocks.  The live SaturnState layout and the
 * exchange SaturnStateDump keep their frozen sizes; the fields added for the timers, Sound Request edge,
 * VDP1 erase mode and SYSRES live in padding holes so old states still load. */
#include "saturn.h"
#include "saturn_devices.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(SaturnState) == 8499680, "SaturnState keeps the on-disk size");
_Static_assert(sizeof(SaturnStateDump) == 8499648, "SaturnStateDump keeps the exchange size");

#define SCU 0x05fe0000u
static int fail;

static void check(int ok, const char *what)
{
    if (!ok) { printf("FAIL: %s\n", what); fail = 1; }
}
static void p32(Saturn *s, uint32_t a, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++) saturn_poke(s, a + i, (uint8_t)(v >> (24 - 8 * i)));
}
static void observe_noop(void *user, SaturnAccess access, uint32_t addr, uint8_t value)
{
    (void)user; (void)access; (void)addr; (void)value;
}
static void vec(Saturn *s, unsigned source, uint32_t handler)
{
    p32(s, 0x06000000u + 4u * saturn_irq_vector(s, source), handler);
}

static unsigned copy_irqs(const Saturn *s, uint32_t from, uint8_t out[][16])
{
    const uint32_t total = s->state.irqlog_total[0];
    if (total < from || total - from > 256u) return 257u;
    for (uint32_t k = from; k < total; k++) memcpy(out[k - from], s->state.irqlog[0][k & 255u], 16);
    return total - from;
}

static void state_save_replay(void)
{
    Saturn *s = calloc(1, sizeof *s);
    if (!s) { fail = 1; return; }
    setenv("DEEPEEL_SAT_BUS_CACHE", "0", 1);
saturn_reset(s, 0x06004000u, 0x06008000u);
    static uint8_t code[0x1000], handler[0x40];
    for (unsigned i = 0; i < sizeof code; i += 4) { code[i] = 0xaf; code[i + 1] = 0xfe; code[i + 2] = 0; code[i + 3] = 9; }   // bra .; nop
    for (unsigned i = 0; i < sizeof handler; i += 4) { handler[i] = 0x00; handler[i + 1] = 0x2b; handler[i + 2] = 0; handler[i + 3] = 9; }   // rte; nop
    check(saturn_load(s, 0x06004000u, code, sizeof code), "loop code loaded");
    check(saturn_load(s, 0x06005000u, handler, sizeof handler), "interrupt handler loaded");
    vec(s, 3, 0x06005000u);   // Timer 0
    vec(s, 4, 0x06005000u);   // Timer 1
    SaturnCpu *c = &s->state.sh2[0].cpu;
    c->pc = 0x06004000u; c->r[15] = 0x06008000u; c->vbr = 0x06000000u; c->sr = 0;
    p32(s, SCU + 0x90, 5);    // T0C = 5: Timer 0 compares on the fifth HBlank after VBlank OUT
    p32(s, SCU + 0x94, 64);   // T1S = 64: Timer 1 expires 256 clocks after its HBlank reload
    p32(s, SCU + 0x98, 1);    // T1MD: Timer 1 on, every line
    p32(s, SCU + 0xa0, 0xbfe7u);   // IMS: only Timer 0 (bit 3) and Timer 1 (bit 4) unmasked
    saturn_mmio_write(s, SCU + 0xa0, 4, 0, 0xbfe7u);
    s->observe = observe_noop;   // no batched device ticks: one instruction, one exact device tick

    const uint32_t lc = saturn_line_cycles(s);
    uint32_t steps = 0;
    for (; steps < 4000000u; steps++) {
        if (!saturn_step(s)) break;
        const uint32_t line = s->state.video_phase / lc, in_line = s->state.video_phase % lc;
        if (s->state.frame >= 1 && line >= 9 && line <= 11 && in_line >= 120 && in_line <= 200) break;
    }
    check(steps < 4000000u, "reached a mid-line point with both timers running");
    check(s->state.frame >= 1 && s->state.video_phase / lc >= 9 && s->state.video_phase % lc >= 120 && s->state.video_phase % lc <= 200, "saved in the middle of a line");
    saturn_flush(s);

    static SaturnState saved;
    memcpy(&saved, &s->state, sizeof saved);
    const uint32_t from = saved.irqlog_total[0];
    static uint8_t irq_a[256][16], irq_b[256][16];
    for (uint32_t k = 0; k < 80000u; k++) if (!saturn_step(s)) { check(0, "continue stopped"); break; }
    const unsigned na = copy_irqs(s, from, irq_a);
    check(na > 0 && na <= 256u, "interrupts taken while continuing");

    saturn_scout_take(s, &saved);
    for (uint32_t k = 0; k < 80000u; k++) if (!saturn_step(s)) { check(0, "replay stopped"); break; }
    const unsigned nb = copy_irqs(s, from, irq_b);
    check(na == nb, "same number of interrupts after reload and replay");
    if (na == nb) {
        for (unsigned i = 0; i < na; i++) {
            if (memcmp(irq_a[i], irq_b[i], 16)) {
                uint32_t ca, cb; uint16_t va, vb; unsigned sa, sb;
                memcpy(&ca, irq_a[i], 4); memcpy(&cb, irq_b[i], 4);
                memcpy(&va, irq_a[i] + 8, 2); memcpy(&vb, irq_b[i] + 8, 2);
                sa = irq_a[i][10]; sb = irq_b[i][10];
                printf("FAIL: IRQ %u differs: clock %u src %u vec %04x / clock %u src %u vec %04x\n", i, ca, sa, va, cb, sb, vb);
                fail = 1;
                break;
            }
        }
    }
    free(s);
}

int main(void)
{
    state_save_replay();
    puts(fail ? "saturn state: FAIL" : "saturn state: ok");
    return fail;
}
