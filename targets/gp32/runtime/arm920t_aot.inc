static inline Armv4tBus gp32_full_bus(Arm920t *cpu)
{
    return gp32_cpu_bus(cpu);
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

static inline uint32_t gp32_alu(Arm920t *cpu, Armv4tArmOp op, uint32_t a, uint32_t b,
                                bool flags, bool carry)
{
    Armv4tShift rhs = {b, carry ? A4_C : 0};
    Armv4tResult r = armv4t_alu(op, a, rhs, cpu->cpsr);
    if (flags) armv4t_flags(cpu, r);
    return r.value;
}

static inline void gp32_nz(Arm920t *cpu, uint32_t value)
{
    cpu->cpsr = (cpu->cpsr & ~(A4_N | A4_Z)) | armv4t_nz(value);
}
