/* GP32 platform bridge. Keep the existing snapshot layout while AOT migrates. */
#include "../../common/runtime/armv4t_bus.h"

static void gp32_import(Armv4tState *s, const Arm920t *cpu)
{
    s->model = ARMV4T_ARM920T;
    s->vectors = cpu->control & 8192 ? 0xffff0000u : 0;
    s->cpsr = cpu->cpsr;
    memcpy(s->r, cpu->r, sizeof s->r);
    memcpy(s->alternate, armv4t_bank(s->cpsr) == 1 ? cpu->shared : cpu->fiq, sizeof s->alternate);
    for (unsigned i = 0; i < 6; ++i) {
        s->banks[i].sp = cpu->bank[i][0];
        s->banks[i].lr = cpu->bank[i][1];
        s->banks[i].saved = cpu->spsr[i];
    }
}

static void gp32_export(Arm920t *cpu, const Armv4tState *s)
{
    if (armv4t_bank(s->cpsr) != armv4t_bank(cpu->cpsr)) ++cpu->effects;
    cpu->cpsr = s->cpsr;
    memcpy(cpu->r, s->r, sizeof s->r);
    memcpy(armv4t_bank(s->cpsr) == 1 ? cpu->shared : cpu->fiq, s->alternate, sizeof s->alternate);
    for (unsigned i = 0; i < 6; ++i) {
        cpu->bank[i][0] = s->banks[i].sp;
        cpu->bank[i][1] = s->banks[i].lr;
        cpu->spsr[i] = s->banks[i].saved;
    }
}

void arm920t_reset(Arm920t *cpu, Arm920tConfig config, bool high_vectors)
{
    Armv4tState state;
    armv4t_reset(&state, ARMV4T_ARM920T, high_vectors);
    memset(cpu, 0, sizeof *cpu);
    cpu->config = config;
    cpu->control = 0x78 | (high_vectors ? 8192 : 0);
    cpu->replacement_random = cpu->tlb_generation = 1;
    gp32_export(cpu, &state);
    cpu->effects = 0;
}

void arm920t_set_status(Arm920t *cpu, uint32_t status)
{
    Armv4tState state;
    gp32_import(&state, cpu);
    armv4t_status(&state, status);
    gp32_export(cpu, &state);
}

static int gp32_access(void *context, uint32_t addr, unsigned size, unsigned flags, uint32_t *value)
{
    Arm920t *cpu = context;
    uint32_t physical;
    return memory(cpu, flags & A4_WRITE ? S3C2400_STORE : S3C2400_LOAD, addr, size,
                  !!(flags & A4_USER_ACCESS), !!(flags & A4_LOCK), value, &physical);
}

bool arm920t_data_byte(Arm920t *cpu, uint32_t address, bool load, uint8_t *byte)
{
    uint32_t x = load ? 0 : *byte;
    if (!gp32_access(cpu, address, 1, load ? 0 : A4_WRITE, &x)) return false;
    if (load) *byte = (uint8_t)x;
    return true;
}

static int gp32_swi(void *context, Armv4tState *state, uint32_t number, uint32_t pc)
{
    Arm920t *cpu = context;
    ++cpu->effects;
    if (!cpu->config.software_interrupt) return 0;
    gp32_export(cpu, state);
    int handled = cpu->config.software_interrupt(cpu->config.software_interrupt_context, number, pc);
    gp32_import(state, cpu);
    return handled;
}

static int gp32_cp(void *context, Armv4tState *state, Armv4tArm t)
{
    if (t.op != A4_MCR && t.op != A4_MRC) return 0;
    Arm920t *cpu = context;
    gp32_export(cpu, state);
    uint32_t fields = (uint32_t)t.opc1 << 21 | (uint32_t)(t.op == A4_MRC) << 20 |
                      (uint32_t)t.rn << 16 | (uint32_t)t.rd << 12 | (uint32_t)t.cp << 8 |
                      (uint32_t)t.opc2 << 5 | t.rm;
    int handled = cp15(cpu, fields);
    gp32_import(state, cpu);
    return handled;
}

Arm920tStep arm920t_step(Arm920t *cpu)
{
    drain_word(cpu);
    if (cpu->irq || cpu->fiq_line) cpu->waiting = false;
    if (cpu->waiting) return ARM920T_WAITING;
    Armv4tState state;
    gp32_import(&state, cpu);
    Armv4tExit result = A4_TRAP;
    if (!armv4t_interrupt(&state, cpu->irq, cpu->fiq_line)) {
        uint32_t pc = state.r[15], word = 0, physical;
        bool thumb_mode = (state.cpsr & A4_T) != 0;
        unsigned size = thumb_mode ? 2 : 4;
        if (!memory(cpu, S3C2400_FETCH, pc, size, false, false, &word, &physical)) {
            armv4t_exception(&state, A4_PREFETCH_ABORT, pc);
        } else {
            Armv4tBus bus = {cpu, gp32_access, gp32_cp, gp32_swi, !(cpu->control & 2)};
            Armv4tThumb th;
            Armv4tArm ar;
            unsigned cond;
            if (thumb_mode) { th = armv4t_thumb((uint16_t)word); cond = th.cond; }
            else { ar = armv4t_arm(word); cond = ar.cond; }
            Arm920tTrace event = {pc, physical, word, thumb_mode, armv4t_pass(cond, state.cpsr)};
            if (cond < 14 && M0_OBSERVER(cpu->config.predicate))
                event.executed = cpu->config.predicate(cpu->config.context, &event);
            if (M0_OBSERVER(cpu->config.trace)) cpu->config.trace(cpu->config.context, &event);
            cpu->r[15] = pc + size;
            if (!event.executed) return ARM920T_INSTRUCTION;
            if (thumb_mode) {
                th.cond = 14;
                result = armv4t_run_thumb(&state, &bus, th);
            } else {
                ar.cond = 14;
                result = armv4t_run_arm(&state, &bus, ar);
            }
        }
    }
    gp32_export(cpu, &state);
    if (result != A4_TRAP) return ARM920T_INSTRUCTION;
    ++cpu->effects;
    return ARM920T_EXCEPTION;
}
