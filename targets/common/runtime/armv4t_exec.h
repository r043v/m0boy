#ifndef M0_ARMV4T_EXEC_H
#define M0_ARMV4T_EXEC_H
#include "armv4t_state.h"
#include "armv4t_thumb.h"

/* Architectural exits. The platform owns fetch, cycle accounting and pending IRQ lines. */
typedef enum { A4_NEXT, A4_REDIRECT, A4_TRAP, A4_MEMORY, A4_COPROCESSOR } Armv4tExit;

static inline Armv4tExit armv4t_trap(Armv4tState *cpu, Armv4tException reason, uint32_t pc)
{
    armv4t_exception(cpu, reason, pc);
    return A4_TRAP;
}

static inline void armv4t_flags(Armv4tState *cpu, Armv4tResult r)
{
    cpu->cpsr = (cpu->cpsr & ~A4_NZCV) | r.nzcv;
}

static inline Armv4tExit armv4t_data(Armv4tState *cpu, Armv4tArm t, uint32_t pc)
{
    uint32_t visible = pc + (t.rs == A4_NONE ? 8 : 12);
    uint32_t a = t.rn == 15 ? visible : t.rn == A4_NONE ? 0 : cpu->r[t.rn];
    Armv4tShift rhs = {t.imm, cpu->cpsr & A4_C};
    if (t.rm != A4_NONE) {
        uint32_t m = t.rm == 15 ? visible : cpu->r[t.rm];
        unsigned count = t.rs == A4_NONE ? t.amount : t.rs == 15 ? pc + 8 : cpu->r[t.rs];
        rhs = armv4t_shift(m, t.shift, count, cpu->cpsr);
    } else if (t.amount) rhs.carry = t.imm & A4_N ? A4_C : 0;
    Armv4tResult r = armv4t_alu(t.op, a, rhs, cpu->cpsr);
    if (t.rd == 15) {
        if (t.flags) armv4t_restore(cpu, r.value);
        else armv4t_jump(cpu, r.value);
        return A4_REDIRECT;
    }
    if (t.rd != A4_NONE) cpu->r[t.rd] = r.value;
    if (t.user && armv4t_bank(cpu->cpsr)) armv4t_status(cpu, cpu->spsr[armv4t_bank(cpu->cpsr)]);
    else if (t.flags) armv4t_flags(cpu, r);
    return A4_NEXT;
}

static inline void armv4t_product(Armv4tState *cpu, Armv4tArm t)
{
    uint32_t a = cpu->r[t.rm], b = cpu->r[t.rs], nz;
    if (t.op == A4_MUL || t.op == A4_MLA) {
        uint32_t x = a * b;
        if (t.op == A4_MLA) x += cpu->r[t.rn];
        cpu->r[t.rd] = x;
        nz = armv4t_nz(x);
    } else {
        uint64_t x = t.op == A4_SMULL || t.op == A4_SMLAL ?
            (uint64_t)((int64_t)(int32_t)a * (int32_t)b) : (uint64_t)a * b;
        if (t.op == A4_UMLAL || t.op == A4_SMLAL)
            x += ((uint64_t)cpu->r[t.rd] << 32) | cpu->r[t.rn];
        cpu->r[t.rn] = (uint32_t)x;
        cpu->r[t.rd] = (uint32_t)(x >> 32);
        nz = x ? cpu->r[t.rd] & A4_N : A4_Z;
    }
    if (t.flags) cpu->cpsr = (cpu->cpsr & ~(A4_N | A4_Z)) | nz;
}

static inline void armv4t_psr(Armv4tState *cpu, Armv4tArm t)
{
    unsigned bank = armv4t_bank(cpu->cpsr);
    uint32_t *saved = &cpu->spsr[bank];
    if (t.op == A4_MRS) {
        if (t.rd != 15) cpu->r[t.rd] = t.saved && bank ? *saved : cpu->cpsr;
        return;
    }
    uint32_t x = t.rm == A4_NONE ? t.imm : cpu->r[t.rm];
    uint32_t mask = t.mask & 8 ? A4_NZCV : 0;
    if (t.mask & 1) mask |= 255;
    if (t.saved) {
        if (bank) *saved = (*saved & ~mask) | (x & mask);
    } else {
        if ((cpu->cpsr & 31) == A4_USR) mask &= A4_NZCV;
        mask &= ~A4_T; /* Interworking uses BX or exception return. */
        armv4t_status(cpu, (cpu->cpsr & ~mask) | (x & mask));
    }
}

/* Called after predicate evaluation, with r15 already pointing to the next instruction. */
static inline Armv4tExit armv4t_arm_body(Armv4tState *cpu, Armv4tArm t, uint32_t pc)
{
    if (t.op <= A4_MVN) return armv4t_data(cpu, t, pc);
    switch (t.op) {
    case A4_B: case A4_BL:
        if (t.op == A4_BL) cpu->r[14] = pc + 4;
        cpu->r[15] = pc + 8 + t.imm;
        return A4_REDIRECT;
    case A4_BX:
        armv4t_exchange(cpu, t.rm == 15 ? pc + 8 : cpu->r[t.rm]);
        return A4_REDIRECT;
    case A4_MUL: case A4_MLA: case A4_UMULL: case A4_UMLAL: case A4_SMULL: case A4_SMLAL:
        armv4t_product(cpu, t);
        return A4_NEXT;
    case A4_MRS: case A4_MSR:
        armv4t_psr(cpu, t);
        return A4_NEXT;
    case A4_SWI: return armv4t_trap(cpu, A4_SOFTWARE, pc);
    case A4_INVALID: return armv4t_trap(cpu, A4_UNDEFINED, pc);
    case A4_MRC: case A4_MCR: case A4_CDP: case A4_LDC: case A4_STC:
        return A4_COPROCESSOR;
    default: return A4_MEMORY;
    }
}

static inline Armv4tExit armv4t_thumb_body(Armv4tState *cpu, Armv4tThumb t, uint32_t pc)
{
    uint32_t a = t.rn == 15 ? pc + 4 : t.rn == T4_NONE ? 0 : cpu->r[t.rn];
    uint32_t b = t.rm == 15 ? pc + 4 : t.rm == T4_NONE ? (uint32_t)t.imm : cpu->r[t.rm];
    Armv4tResult r;
    Armv4tShift rhs = {b, cpu->cpsr & A4_C};
    Armv4tArmOp op;
    switch (t.op) {
    case T4_BRANCH:
        if (!armv4t_pass(t.cond, cpu->cpsr)) return A4_NEXT;
        cpu->r[15] = pc + 4 + (uint32_t)t.imm;
        return A4_REDIRECT;
    case T4_BL_HIGH:
        cpu->r[14] = pc + 4 + (uint32_t)t.imm;
        return A4_NEXT;
    case T4_BL_LOW:
        armv4t_jump(cpu, cpu->r[14] + (uint32_t)t.imm);
        cpu->r[14] = (pc + 2) | 1;
        return A4_REDIRECT;
    case T4_BX:
        armv4t_exchange(cpu, b);
        return A4_REDIRECT;
    case T4_MOV_HI: case T4_ADD_HI:
        if (t.op == T4_ADD_HI) b += a;
        if (t.rd == 15) {
            armv4t_jump(cpu, b);
            return A4_REDIRECT;
        }
        cpu->r[t.rd] = b;
        return A4_NEXT;
    case T4_ADDRESS: case T4_ADJUST_SP:
        cpu->r[t.rd] = (t.rn == 15 ? a & ~3u : a) + b;
        return A4_NEXT;
    case T4_LSL: case T4_LSR: case T4_ASR:
    case T4_LSL_REG: case T4_LSR_REG: case T4_ASR_REG: case T4_ROR: {
        unsigned type = t.op == T4_ROR ? (unsigned)A4_ROR : t.op >= T4_LSL_REG ?
                        (unsigned)t.op - T4_LSL_REG : (unsigned)t.op - T4_LSL;
        rhs = armv4t_shift(a, type, b, cpu->cpsr);
        op = A4_MOV;
        break;
    }
    case T4_ADD: op = A4_ADD; break;
    case T4_SUB: case T4_NEG: op = A4_SUB; break;
    case T4_MOV: op = A4_MOV; break;
    case T4_CMP: case T4_CMP_HI: case T4_CMP_REG: op = A4_CMP; break;
    case T4_AND: op = A4_AND; break;
    case T4_EOR: op = A4_EOR; break;
    case T4_ADC: op = A4_ADC; break;
    case T4_SBC: op = A4_SBC; break;
    case T4_TST: op = A4_TST; break;
    case T4_CMN: op = A4_CMN; break;
    case T4_ORR: op = A4_ORR; break;
    case T4_MUL: rhs.value = a * b; op = A4_MOV; break;
    case T4_BIC: op = A4_BIC; break;
    case T4_MVN: op = A4_MVN; break;
    case T4_SWI: return armv4t_trap(cpu, A4_SOFTWARE, pc);
    case T4_INVALID: return armv4t_trap(cpu, A4_UNDEFINED, pc);
    default: return A4_MEMORY;
    }
    r = armv4t_alu(op, a, rhs, cpu->cpsr);
    armv4t_flags(cpu, r);
    if (op != A4_CMP && op != A4_CMN && op != A4_TST) cpu->r[t.rd] = r.value;
    return A4_NEXT;
}
#endif
