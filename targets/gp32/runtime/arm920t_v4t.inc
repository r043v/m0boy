/* Bind the inline ARMv4T core to the register file stored in GP32 snapshots. */
#define M0_ARMV4T_NATIVE_STATE Arm920t
#define M0_ARMV4T_MODEL(cpu) ARMV4T_ARM920T
#define M0_ARMV4T_VECTORS(cpu) (((cpu)->control & 8192) ? 0xffff0000u : 0u)
#define M0_ARMV4T_BANK_CHANGED(cpu) (++(cpu)->effects)
#ifdef M0_GP32_FLAT_RUNTIME
#include "armv4t_bus.h"
#else
#include "../../common/runtime/armv4t_bus.h"
#endif
#undef M0_ARMV4T_BANK_CHANGED
#undef M0_ARMV4T_VECTORS
#undef M0_ARMV4T_MODEL
#undef M0_ARMV4T_NATIVE_STATE

void arm920t_reset(Arm920t *cpu, Arm920tConfig config, bool high_vectors)
{
    memset(cpu, 0, sizeof *cpu);
    cpu->config = config;
    cpu->control = 0x78 | (high_vectors ? 8192 : 0);
    cpu->replacement_random = cpu->tlb_generation = 1;
    armv4t_reset_registers(cpu);
}

void arm920t_set_status(Arm920t *cpu, uint32_t status)
{
    armv4t_status(cpu, status);
}

#ifdef M0_ARM_PORT
extern void *m0_arm_port_run;
/* True-port device access: 16 cycles per peripheral access are taken from
   the next-event span; at the event boundary the generated code yields. */
static inline void port_device_access(Arm920t *cpu, uint32_t physical)
{
    (void)cpu;
    if (physical < 0x10000000u || physical >= 0x20000000u || !m0_arm_port_run) return;
    Arm920tAot *run = m0_arm_port_run;
    if (*run->budget <= 16u)
        run->wait_span = *run->budget == UINT32_MAX ? UINT32_MAX : *run->budget + 1u;
    else
        *run->budget -= 16u;
}
#endif

static int gp32_access(void *context, uint32_t addr, unsigned size, unsigned flags, uint32_t *value)
{
    Arm920t *cpu = context;
    uint32_t physical = 0;
    int ok = memory(cpu, flags & A4_WRITE ? S3C2400_STORE : S3C2400_LOAD, addr, size,
                    !!(flags & A4_USER_ACCESS), !!(flags & A4_LOCK), value, &physical);
#ifdef M0_ARM_PORT
    if (ok) port_device_access(cpu, physical);
#endif
    return ok;
}

bool arm920t_data_byte(Arm920t *cpu, uint32_t address, bool load, uint8_t *byte)
{
    uint32_t x = load ? 0 : *byte;
    if (!gp32_access(cpu, address, 1, load ? 0 : A4_WRITE, &x)) return false;
    if (load) *byte = (uint8_t)x;
    return true;
}

static int gp32_swi(void *context, Armv4tState *cpu, uint32_t number, uint32_t pc)
{
    (void)context;
    ++cpu->effects;
    if (!cpu->config.software_interrupt) return 0;
    return cpu->config.software_interrupt(cpu->config.software_interrupt_context, number, pc);
}

static int gp32_cp(void *context, Armv4tState *cpu, Armv4tArm t)
{
    if (t.op != A4_MCR && t.op != A4_MRC) return 0;
    (void)context;
    uint32_t fields = (uint32_t)t.opc1 << 21 | (uint32_t)(t.op == A4_MRC) << 20 |
                      (uint32_t)t.rn << 16 | (uint32_t)t.rd << 12 | (uint32_t)t.cp << 8 |
                      (uint32_t)t.opc2 << 5 | t.rm;
    return cp15(cpu, fields);
}

static inline Armv4tBus gp32_cpu_bus(Arm920t *cpu)
{
    Armv4tBus bus = {cpu, gp32_access, gp32_cp, gp32_swi, !(cpu->control & 2)};
    return bus;
}

static inline Arm920tStep gp32_exit(Arm920t *cpu, Armv4tExit result)
{
    if (result != A4_TRAP) return ARM920T_INSTRUCTION;
    ++cpu->effects;
    return ARM920T_EXCEPTION;
}

static Arm920tStep gp32_prefetch_abort(Arm920t *cpu, uint32_t pc)
{
    armv4t_exception(cpu, A4_PREFETCH_ABORT, pc);
    return gp32_exit(cpu, A4_TRAP);
}

/* A changed AOT instruction has already been fetched. Observe it exactly once. */
static Arm920tStep gp32_fetched(Arm920t *cpu, uint32_t pc, uint32_t physical,
                                uint32_t word, bool thumb_mode)
{
    Armv4tThumb th;
    Armv4tArm ar;
    unsigned cond;
    if (thumb_mode) { th = armv4t_thumb((uint16_t)word); cond = th.cond; }
    else { ar = armv4t_arm(word); cond = ar.cond; }
    Arm920tTrace event = {pc, physical, word, thumb_mode, armv4t_pass(cond, cpu->cpsr)};
    if (cond < 14 && M0_OBSERVER(cpu->config.predicate))
        event.executed = cpu->config.predicate(cpu->config.context, &event);
    if (M0_OBSERVER(cpu->config.trace)) cpu->config.trace(cpu->config.context, &event);
    if (!event.executed) {
        cpu->r[15] = pc + (thumb_mode ? 2 : 4);
        return ARM920T_INSTRUCTION;
    }
    Armv4tBus bus = gp32_cpu_bus(cpu);
    if (thumb_mode) {
        th.cond = 14;
        return gp32_exit(cpu, armv4t_run_thumb(cpu, &bus, th));
    }
    ar.cond = 14;
    return gp32_exit(cpu, armv4t_run_arm(cpu, &bus, ar));
}

static Arm920tStep step_drained(Arm920t *cpu)
{
    if (cpu->irq || cpu->fiq_line) cpu->waiting = false;
    if (cpu->waiting) return ARM920T_WAITING;
    if (armv4t_interrupt(cpu, cpu->irq, cpu->fiq_line)) return gp32_exit(cpu, A4_TRAP);
    uint32_t pc = cpu->r[15], word = 0, physical;
    bool thumb_mode = (cpu->cpsr & A4_T) != 0;
    if (!memory(cpu, S3C2400_FETCH, pc, thumb_mode ? 2 : 4, false, false, &word, &physical))
        return gp32_prefetch_abort(cpu, pc);
    return gp32_fetched(cpu, pc, physical, word, thumb_mode);
}

Arm920tStep arm920t_step(Arm920t *cpu)
{
    drain_word(cpu);
    return step_drained(cpu);
}
