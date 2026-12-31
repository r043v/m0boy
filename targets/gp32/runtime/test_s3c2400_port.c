/* s3c2400_run in a port build: how translated passes are charged, per mode,
   and what the interrupt observer sees.  The stub
   below stands for the generated application, which counts no clock. */
#include "s3c2400.h"

#undef NDEBUG
#include <assert.h>
#include <stdlib.h>

static const uint8_t bios[GP32_BIOS_SIZE] = {0xfe, 0xff, 0xff, 0xea}; /* b . */

static unsigned translated, seen[3];
static uint64_t seen_cycle;
static bool busy, streaming;
static bool leave_irq;
static S3c2400 *stop_iis;

void m0_gp32_missed(uint32_t pc, bool thumb, unsigned reason)
{
    (void)pc;
    (void)thumb;
    (void)reason;
    assert(0 && "unexpected interpreter fallback");
}

Arm920tStep arm920t_aot_run(Arm920t *cpu, Arm920tAot *run)
{
    extern void *m0_arm_port_run;
    unsigned mode = cpu->cpsr & 31u;
    if (streaming && (mode == 0x11 || mode == 0x12)) {
        assert(run->left == 1);
        assert(!m0_arm_port_run); /* no additional MMIO charge */
        assert(!run->port_spins && run->pc == cpu->r[15]);
        ++run->port_spins;
        if (stop_iis && translated == 1) {
            assert(stop_iis->idle_budget > run->cost);
            s3c2400_bus_write(&stop_iis->bus, S3C2400_STORE, 0x15508004u, 4, 0);
            assert(!stop_iis->idle_budget && !stop_iis->iis[1]);
            streaming = false;
        }
        if (leave_irq && translated == 1) cpu->cpsr = 0xd3;
    } else {
        assert(m0_arm_port_run == run);
    }
    if (busy) {
        assert(run->left == 8);
        busy = false;
        run->left = 1; /* the caller completes the last instruction */
    }
    ++translated;
    return ARM920T_INSTRUCTION;
}

static void observe(const S3c2400 *s, uint64_t cycle, unsigned source, S3c2400IrqEvent event)
{
    (void)s;
    assert(source == 10 || event == S3C2400_IRQ_SERVE);
    ++seen[event];
    seen_cycle = cycle;
}

int main(void)
{
    S3c2400 *s = calloc(1, sizeof *s);
    assert(s && s3c2400_boot(s, bios, sizeof bios, (Arm920tConfig){0},
                             (S3c2400Hooks){0}, (S3c2400Video){0}));
    s->ram[0] = 0xfe, s->ram[1] = 0xff, s->ram[2] = 0xff, s->ram[3] = 0xea;

    s->cpu.cpsr = 0xd2;
    s3c2400_run(s, 10); /* idle IIS keeps the ordinary port clock */
    s->iis[0] = 1;
    s->iis[1] = 0x80;
    streaming = true;

    /* IRQ and FIQ modes: translated in short passes, each retired instruction
       charged one budget, so a long handler still loses timer deadlines. */
    for (uint32_t mode = 0x92; mode >= 0x91; --mode) {
        s->cpu.cpsr = 0xc0 | mode;
        s->cpu.r[15] = S3C2400_SDRAM_BASE;
        const uint64_t cycles = s->cycles, steps = s->steps;
        translated = 0;
        s3c2400_run(s, 1000);
        assert(translated && s->steps - steps == 1000 && s->cycles - cycles >= 1000);
    }
    translated = 0;

    /* Returning from IRQ must restore normal port accounting immediately. */
    s->cpu.cpsr = 0xd2;
    s->granted_clocks = s->idle_budget = 100;
    leave_irq = true;
    s3c2400_run(s, 4);
    leave_irq = false;
    assert(translated == 4 && s->cpu.cpsr == 0xd3);
    translated = 0;

    /* An IIS mode write inside the handler ends the one-step grants. */
    s->cpu.cpsr = 0xd2;
    s->granted_clocks = s->idle_budget = 100;
    stop_iis = s;
    s3c2400_run(s, 4);
    stop_iis = NULL;
    assert(translated == 4 && !streaming);
    s3c2400_bus_write(&s->bus, S3C2400_STORE, 0x15508004u, 4, 0x80);
    streaming = true;
    translated = 0;

    /* Any other mode, interrupts masked or not, stays on the translated code. */
    s->cpu.cpsr = 0xd3;
    s3c2400_run(s, 10);
    assert(translated == 10);

    /* A busy passage must yield at the device edge even without MMIO. */
    s->granted_clocks = s->idle_budget = 7;
    s->cycles_per_instruction = 1;
    const uint64_t before = s->cycles;
    busy = true;
    s3c2400_run(s, 9);
    busy = false;
    assert(s->cycles == before + 9);

    s3c2400_irq_observer = observe;
    s->cpu.cpsr = 0x13; /* supervisor, interrupts open */
    s->irq[2] = ~(1u << 10);
    s3c2400_set_irq(s, 10);
    s3c2400_set_irq(s, 10);
    assert(seen[S3C2400_IRQ_RAISE] == 1 && seen[S3C2400_IRQ_MERGE] == 1);
    assert(seen_cycle == s->cycles);
    s->cpu.r[15] = S3C2400_SDRAM_BASE;
    assert(s3c2400_step(s) == ARM920T_EXCEPTION && seen[S3C2400_IRQ_SERVE] == 1);
    free(s);
    return 0;
}
