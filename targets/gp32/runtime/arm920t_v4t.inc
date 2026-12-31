/* Bind the inline ARMv4T core to the register file stored in GP32 snapshots. */
#define M0_ARMV4T_NATIVE_STATE Arm920t
#define M0_ARMV4T_MODEL(cpu) ARMV4T_ARM920T
#define M0_ARMV4T_VECTORS(cpu) (((cpu)->control & 8192) ? 0xffff0000u : 0u)
#define M0_ARMV4T_BANK_CHANGED(cpu) (++(cpu)->effects)
#if defined(M0_ARM_PORT) && defined(M0_GP32_AOT) && defined(__GNUC__)
static inline __attribute__((always_inline)) int gp32_access(void *, uint32_t, unsigned,
                                                            unsigned, uint32_t *);
#define M0_ARMV4T_BLOCK_ACCESS(bus) gp32_access
#define M0_ARMV4T_SPARSE_LIST 1
#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define M0_ARMV4T_DIRECT_SPAN gp32_direct_span
#define M0_ARMV4T_DIRECT_WORD gp32_direct_word
/* All words share the same alignment. Keep per-word bus handling if
   any part of the transfer could fault or invoke an observer. */
static inline int gp32_direct_span(Arm920t *cpu, uint32_t addr, unsigned bytes)
{
    const S3c2400Bus *bus = cpu->config.bus;
    uint32_t offset = (addr & ~3u) - S3C2400_SDRAM_BASE;
    return !(cpu->control & 1) && offset <= S3C2400_BANK_SIZE - bytes &&
           (size_t)offset + bytes <= bus->ram_size && !cpu->write_count &&
           !M0_OBSERVER(cpu->config.access) && !M0_OBSERVER(bus->hooks.access) &&
           bus->ram && (!(addr & 3) || !(cpu->control & 2));
}

static inline void gp32_direct_word(Arm920t *cpu, uint32_t addr, int load, uint32_t *value)
{
    uint32_t offset = (addr & ~3u) - S3C2400_SDRAM_BASE;
    uint8_t *ptr = GP32_RAM(cpu->config.bus->ram, offset);
    if (load) *value = endian(cpu, gp32_load(ptr, 4), 4);
    else gp32_store(ptr, endian(cpu, *value, 4), 4);
}
#endif
#endif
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

/* A fixed-address data access from generated code. Untranslated, unobserved
   SDRAM and peripheral registers are reached directly; MMU, alignment,
   observation, write-buffer or rejected accesses return to the faithful bus. */
static inline bool gp32_direct_bus(Arm920t *cpu, uint32_t address, unsigned size, bool write, uint32_t *value)
{
    if ((size != 1 && size != 2 && size != 4) || (cpu->control & 1u) || cpu->write_count ||
        M0_OBSERVER(cpu->config.access) || (address & (size - 1u)) != 0 || !cpu->config.bus)
        return false;
    const S3c2400Bus *bus = cpu->config.bus;
    if (!M0_OBSERVER(bus->hooks.access) && bus->ram) {
        uint32_t offset = address - S3C2400_SDRAM_BASE;
        if (offset < S3C2400_BANK_SIZE && offset + size <= bus->ram_size) {
            uint8_t *memory = GP32_RAM(bus->ram, offset);
            if (write)
                gp32_store(memory, endian(cpu, *value, size) & (UINT32_MAX >> (32 - 8 * size)), size);
            else
                *value = endian(cpu, gp32_load(memory, size), size);
            return true;
        }
    }
    if (address >= UINT32_C(0x14000000) && address <= UINT32_MAX - (size - 1u)) {
        S3c2400Access access;
        if (write)
            access = s3c2400_bus_write(bus, S3C2400_STORE, address, size, endian(cpu, *value, size));
        else
            access = s3c2400_bus_read(bus, S3C2400_LOAD, address, size);
        if (!access.accepted) return false;
        if (!write) *value = endian(cpu, access.value, size);
#ifdef M0_ARM_PORT
        port_device_access(cpu, address);
#endif
        return true;
    }
    return false;
}

/* Local memory helper for formed leaf functions: direct bus when safe, exact
   fallback otherwise. Returns false when the faithful path aborts. */
static inline bool gp32_local_access(Arm920t *cpu, uint32_t address, unsigned size, bool write, uint32_t *value)
{
    if (gp32_direct_bus(cpu, address, size, write, value)) return true;
    return gp32_access(cpu, address, size, write ? A4_WRITE : 0, value) != 0;
}

/* Check that the words of a formed function are still the compiled ones and
   that no observer, translation or write buffer requires the faithful path. */
static inline bool gp32_function_guard(const Arm920t *cpu, const uint32_t *addresses,
                                       const uint32_t *words, unsigned count, unsigned width)
{
    if ((width != 2 && width != 4) || (cpu->control & 1u) || cpu->write_count ||
        M0_OBSERVER(cpu->config.access) || M0_OBSERVER(cpu->config.trace) ||
        M0_OBSERVER(cpu->config.predicate))
        return false;
    const S3c2400Bus *bus = cpu->config.bus;
    if (!bus || !bus->ram) return false;
    for (unsigned i = 0; i < count; ++i) {
        uint32_t offset = addresses[i] - S3C2400_SDRAM_BASE;
        if (offset >= S3C2400_BANK_SIZE || offset + width > bus->ram_size ||
            offset + width > S3C2400_BANK_SIZE)
            return false;
        if (gp32_load(GP32_RAM(bus->ram, offset), width) != words[i]) return false;
    }
    return true;
}

/* Direct call to a formed leaf function with budget and observer guards. */
static inline Arm920tStep gp32_call_func(int (*func)(Arm920t *, Arm920tAot *),
                                         Arm920t *cpu, Arm920tAot *run,
                                         uint32_t lr, uint32_t target, unsigned max_steps,
                                         bool thumb)
{
    bool pending = cpu->waiting || (cpu->irq && !(cpu->cpsr & 128u)) ||
                   (cpu->fiq_line && !(cpu->cpsr & 64u));
    if ((max_steps ? run->left <= max_steps + 1u : run->left <= 2u) || pending ||
        (((cpu->cpsr & 32u) != 0) != thumb)) {
        cpu->r[14] = lr;
        cpu->r[15] = target;
        return ARM920T_INSTRUCTION;
    }
    cpu->r[14] = lr;
    int status = func(cpu, run);
    if (status == M0_GP32_FUNC_RETURN) return ARM920T_INSTRUCTION;
    if (status == M0_GP32_FUNC_EXCEPTION) return ARM920T_EXCEPTION;
    if (status == M0_GP32_FUNC_CHANGED) {
        cpu->r[14] = lr;
        cpu->r[15] = target;
    }
    return ARM920T_INSTRUCTION;
}

/* Fixed-address ARM/Thumb single transfer. Opcode is a compile-time constant,
   so the decoder and the fallback collapse where direct access is possible. */
static inline Arm920tStep gp32_fixed_arm(Arm920t *cpu, uint32_t address, uint32_t opcode, uint32_t pc)
{
    Armv4tArm t = armv4t_arm(opcode);
    bool store = t.op == A4_STR || t.op == A4_STRB || t.op == A4_STRH;
    bool load = t.op == A4_LDR || t.op == A4_LDRB || t.op == A4_LDRH ||
                t.op == A4_LDRSB || t.op == A4_LDRSH;
    unsigned size = (t.op == A4_LDR || t.op == A4_STR) ? 4 :
                    (t.op == A4_LDRH || t.op == A4_STRH || t.op == A4_LDRSB || t.op == A4_LDRSH) ? 2 : 1;
    bool sign = t.op == A4_LDRSB || t.op == A4_LDRSH;
    if ((load || store) && t.rd < 15) {
        uint32_t value = store ? cpu->r[t.rd] : 0;
        if (gp32_direct_bus(cpu, address, size, store, &value)) {
            if (load) cpu->r[t.rd] = armv4t_load_value(value, size, sign, address);
            return ARM920T_INSTRUCTION;
        }
    }
    Armv4tBus bus = gp32_cpu_bus(cpu);
    return gp32_exit(cpu, armv4t_arm_memory(cpu, &bus, t, pc));
}

static inline Arm920tStep gp32_fixed_thumb(Arm920t *cpu, uint32_t address, uint32_t opcode, uint32_t pc)
{
    Armv4tThumb t = armv4t_thumb((uint16_t)opcode);
    bool store = t.op == T4_STR || t.op == T4_STRB || t.op == T4_STRH;
    bool load = t.op == T4_LDR || t.op == T4_LDRB || t.op == T4_LDRH ||
                t.op == T4_LDRSB || t.op == T4_LDRSH;
    unsigned size = (t.op == T4_LDR || t.op == T4_STR) ? 4 :
                    (t.op == T4_LDRH || t.op == T4_STRH || t.op == T4_LDRSB || t.op == T4_LDRSH) ? 2 : 1;
    bool sign = t.op == T4_LDRSB || t.op == T4_LDRSH;
    if ((load || store) && t.rd < 15) {
        uint32_t value = store ? cpu->r[t.rd] : 0;
        if (gp32_direct_bus(cpu, address, size, store, &value)) {
            if (load) cpu->r[t.rd] = armv4t_load_value(value, size, sign, address);
            return ARM920T_INSTRUCTION;
        }
    }
    Armv4tBus bus = gp32_cpu_bus(cpu);
    return gp32_exit(cpu, armv4t_thumb_memory(cpu, &bus, t, pc));
}

/* The page dispatcher advances R15 before invoking a handler. The common
   core takes the address of the current instruction and advances it itself. */
static inline Arm920tStep gp32_arm(Arm920t *cpu, uint32_t word, uint32_t pc)
{
    Armv4tBus bus = gp32_cpu_bus(cpu);
    cpu->r[15] = pc;
    return gp32_exit(cpu, armv4t_run_arm(cpu, &bus, armv4t_arm(word)));
}

/* For words known to be of one class: the rest of the core is not even looked
   at. The condition has been checked and R15 already advanced. */
static inline Arm920tStep gp32_arm_data(Arm920t *cpu, uint32_t word, uint32_t pc)
{
    armv4t_data(cpu, armv4t_arm(word), pc);
    return ARM920T_INSTRUCTION;
}

static inline Arm920tStep gp32_arm_memory(Arm920t *cpu, uint32_t word, uint32_t pc)
{
    Armv4tBus bus = gp32_cpu_bus(cpu);
    return gp32_exit(cpu, armv4t_arm_memory(cpu, &bus, armv4t_arm(word), pc));
}

static inline Arm920tStep gp32_thumb(Arm920t *cpu, uint32_t word, uint32_t pc)
{
    Armv4tBus bus = gp32_cpu_bus(cpu);
    cpu->r[15] = pc;
    return gp32_exit(cpu, armv4t_run_thumb(cpu, &bus, armv4t_thumb((uint16_t)word)));
}

/* The page has already advanced R15. Keep the original PC for alignment and aborts. */
static inline Arm920tStep gp32_thumb_word(Arm920t *cpu, uint32_t pc, Armv4tThumbOp op,
                                          uint8_t rd, uint8_t rn, int32_t offset)
{
    Armv4tBus bus = gp32_cpu_bus(cpu);
    Armv4tThumb t = {op, offset, 0, rd, rn, T4_NONE, 14};
    return gp32_exit(cpu, armv4t_thumb_memory(cpu, &bus, t, pc));
}

#ifndef M0_GP32_AOT
/* Exposed for runtime tests; generated code calls gp32_direct_bus directly. */
bool arm920t_direct_access(Arm920t *cpu, uint32_t address, unsigned size, bool write, uint32_t *value)
{
    return gp32_direct_bus(cpu, address, size, write, value);
}
#endif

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
