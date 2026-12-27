static inline Armv4tBus gp32_full_bus(Arm920t *cpu)
{
    return gp32_cpu_bus(cpu);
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
