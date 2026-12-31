#ifndef M0_ARMV4T_BUS_H
#define M0_ARMV4T_BUS_H
#include "armv4t_exec.h"

/* Pass the original virtual address. The platform checks alignment faults
 * before accessing the aligned bus word. Return zero on abort. */
enum { A4_WRITE = 1, A4_FETCH = 2, A4_USER_ACCESS = 4, A4_SEQUENTIAL = 8, A4_LOCK = 16 };
/* Recompiled code, whose operands are constants, asks for full inlining. */
#ifndef M0_ARMV4T_FOLD
#define M0_ARMV4T_FOLD static inline
#endif
typedef struct {
    void *context;
    int (*access)(void *, uint32_t address, unsigned bytes, unsigned flags, uint32_t *value);
    int (*coprocessor)(void *, Armv4tState *, Armv4tArm);
    int (*swi)(void *, Armv4tState *, uint32_t number, uint32_t pc);
    unsigned odd_ldrsh_byte; /* Platform compatibility policy when alignment checks are off. */
} Armv4tBus;

M0_ARMV4T_FOLD uint32_t armv4t_load_value(uint32_t x, unsigned size, unsigned sign, uint32_t addr)
{
    if (size == 4) return armv4t_shift(x, A4_ROR, (addr & 3) * 8, 0).value;
    if (size == 1) return sign ? ((x & 255) ^ 128) - 128 : x & 255;
    if (sign) return ((x & 65535) ^ 32768) - 32768;
    return armv4t_shift(x & 65535, A4_ROR, (addr & 1) * 8, 0).value;
}

M0_ARMV4T_FOLD Armv4tExit armv4t_single(Armv4tState *cpu, const Armv4tBus *bus, uint32_t pc,
                                     uint32_t addr, unsigned rd, unsigned size,
                                     unsigned sign, unsigned flags,
                                     uint32_t *writeback, uint32_t end)
{
    uint32_t value = rd == 15 ? pc + 12 : cpu->r[rd];
    if (sign && size == 2 && (addr & 1) &&
        (M0_ARMV4T_MODEL(cpu) == ARMV4T_ARM7TDMI || bus->odd_ldrsh_byte)) size = 1;
    int ok = bus->access(bus->context, addr, size, flags, &value);
    /* ARM7 late abort updates the original bank before entering Abort mode. */
    if (writeback && (ok || M0_ARMV4T_MODEL(cpu) == ARMV4T_ARM7TDMI)) *writeback = end;
    if (!ok)
        return armv4t_trap(cpu, A4_DATA_ABORT, pc);
    if (!(flags & A4_WRITE)) {
        value = armv4t_load_value(value, size, sign, addr);
        if (rd == 15) {
            armv4t_jump(cpu, value);
            return A4_REDIRECT;
        }
        cpu->r[rd] = value;
    }
    return A4_NEXT;
}

static inline uint32_t *armv4t_user_reg(Armv4tState *cpu, unsigned r)
{
    unsigned bank = armv4t_bank(cpu->cpsr);
    if (bank == 1 && r >= 8 && r <= 12) return &cpu->shared[r - 8];
    if (bank && r == 13) return &cpu->bank[0][0];
    if (bank && r == 14) return &cpu->bank[0][1];
    return &cpu->r[r];
}

/* A fixed bus binding can expose the word transfer to the optimizer. */
#ifndef M0_ARMV4T_BLOCK_ACCESS
#define M0_ARMV4T_BLOCK_ACCESS(bus) ((bus)->access)
#endif
M0_ARMV4T_SHARED Armv4tExit armv4t_block(Armv4tState *cpu, const Armv4tBus *bus, uint32_t pc,
                                    unsigned rn, unsigned list, int load, int pre, int up,
                                    int writeback, int user)
{
    uint32_t base = cpu->r[rn], bytes = 0;
    for (unsigned bits = list; bits; bits &= bits - 1) bytes += 4;
#ifdef M0_ARMV4T_DIRECT_SPAN
    /* An empty list transfers only PC but adjusts the base by 64. */
    unsigned span = list ? bytes : 4;
#endif
    if (!list) { list = 0x8000; bytes = 64; }
    uint32_t end = up ? base + bytes : base - bytes;
    uint32_t addr = (up ? base : end) + (up == pre ? 4 : 0);
    int base_loaded = 0, aborted = 0;
    int restore = user && load && (list & 0x8000);
    unsigned flags = load ? 0 : A4_WRITE;
    uint32_t target = 0;
#ifdef M0_ARMV4T_DIRECT_SPAN
    int direct = M0_ARMV4T_DIRECT_SPAN(cpu, addr, span);
#endif
#ifdef M0_ARMV4T_SPARSE_LIST
    for (unsigned bits = list & 0xffffu; bits; bits &= bits - 1) {
        unsigned r = __builtin_ctz(bits);
#else
    for (unsigned r = 0; r < 16; ++r) {
        if (!(list & (1u << r))) continue;
#endif
        uint32_t *reg = user && !restore ? armv4t_user_reg(cpu, r) : &cpu->r[r];
        uint32_t v = r == 15 ? pc + (cpu->cpsr & A4_T ? 6 : 12) : *reg;
        if (!load && writeback && r == rn && reg == &cpu->r[rn] && (flags & A4_SEQUENTIAL))
            v = end;
        /* ARM7 completes the bus sequence even after a late abort. The
         * memory controller decides which stores reach memory. */
#ifdef M0_ARMV4T_DIRECT_SPAN
        if (direct) {
            M0_ARMV4T_DIRECT_WORD(cpu, addr, load, &v);
        } else
#endif
        if (!M0_ARMV4T_BLOCK_ACCESS(bus)(bus->context, addr, 4, flags, &v)) {
            aborted = 1;
            if (M0_ARMV4T_MODEL(cpu) != ARMV4T_ARM7TDMI) break;
        }
        if (load && !aborted) {
            if (r == 15) target = v;
            else *reg = v;
            if (reg == &cpu->r[rn]) base_loaded = 1;
        }
        addr += 4;
        flags |= A4_SEQUENTIAL;
    }
    if (aborted) {
        cpu->r[rn] = writeback && M0_ARMV4T_MODEL(cpu) == ARMV4T_ARM7TDMI ? end : base;
        return armv4t_trap(cpu, A4_DATA_ABORT, pc);
    }
    if (writeback && !base_loaded) cpu->r[rn] = end;
    if (!load || !(list & 0x8000)) return A4_NEXT;
    if (restore) armv4t_restore(cpu, target);
    else armv4t_jump(cpu, target);
    return A4_REDIRECT;
}
#undef M0_ARMV4T_BLOCK_ACCESS
#undef M0_ARMV4T_SPARSE_LIST
#undef M0_ARMV4T_DIRECT_SPAN
#undef M0_ARMV4T_DIRECT_WORD

M0_ARMV4T_FOLD Armv4tExit armv4t_arm_memory(Armv4tState *cpu, const Armv4tBus *bus,
                                         Armv4tArm t, uint32_t pc)
{
    uint32_t base = t.rn == 15 ? pc + 8 : cpu->r[t.rn];
    if (t.op == A4_LDM || t.op == A4_STM)
        return armv4t_block(cpu, bus, pc, t.rn, t.list, t.op == A4_LDM, t.pre, t.up, t.writeback, t.user);
    if (t.op == A4_SWP || t.op == A4_SWPB) {
        unsigned size = t.op == A4_SWP ? 4 : 1;
        uint32_t x = 0, y = cpu->r[t.rm];
        /* The GP32 bus observes both locked cycles even on a rejected read. */
        int read_ok = bus->access(bus->context, base, size, A4_LOCK, &x);
        int write_ok = (read_ok || M0_ARMV4T_MODEL(cpu) == ARMV4T_ARM920T) &&
                       bus->access(bus->context, base, size, A4_LOCK | A4_WRITE, &y);
        if (!read_ok || !write_ok)
            return armv4t_trap(cpu, A4_DATA_ABORT, pc);
        cpu->r[t.rd] = armv4t_load_value(x, size, 0, base);
        return A4_NEXT;
    }
    uint32_t offset = t.imm;
    if (t.rm != A4_NONE)
        offset = armv4t_shift(t.rm == 15 ? pc + 8 : cpu->r[t.rm], t.shift, t.amount, cpu->cpsr).value;
    uint32_t end = t.up ? base + offset : base - offset;
    int store = t.op == A4_STR || t.op == A4_STRB || t.op == A4_STRH;
    unsigned size = t.op == A4_LDR || t.op == A4_STR ? 4 :
                    t.op == A4_STRH || t.op == A4_LDRH || t.op == A4_LDRSH ? 2 : 1;
    int update = (!t.pre || t.writeback) && (store || t.rd != t.rn);
    return armv4t_single(cpu, bus, pc, t.pre ? end : base, t.rd, size,
        t.op == A4_LDRSB || t.op == A4_LDRSH, (store ? A4_WRITE : 0) | (t.user ? A4_USER_ACCESS : 0),
        update ? &cpu->r[t.rn] : NULL, end);
}

M0_ARMV4T_FOLD Armv4tExit armv4t_thumb_memory(Armv4tState *cpu, const Armv4tBus *bus,
                                           Armv4tThumb t, uint32_t pc)
{
    if (t.op == T4_PUSH || t.op == T4_POP || t.op == T4_LDM || t.op == T4_STM)
        return armv4t_block(cpu, bus, pc, t.rn, t.list, t.op == T4_LDM || t.op == T4_POP,
                            t.op == T4_PUSH, t.op != T4_PUSH, 1, 0);
    uint32_t addr = t.rn == 15 ? (pc + 4) & ~3u : cpu->r[t.rn];
    addr += t.rm == T4_NONE ? (uint32_t)t.imm : cpu->r[t.rm];
    unsigned size = t.op == T4_LDR || t.op == T4_STR ? 4 :
                    t.op == T4_STRH || t.op == T4_LDRH || t.op == T4_LDRSH ? 2 : 1;
    return armv4t_single(cpu, bus, pc, addr, t.rd, size, t.op == T4_LDRSB || t.op == T4_LDRSH,
                         t.op == T4_STR || t.op == T4_STRB || t.op == T4_STRH ? A4_WRITE : 0, NULL, 0);
}

/* R15 already points past the instruction in both execution paths. */
static inline Armv4tExit armv4t_swi(Armv4tState *cpu, const Armv4tBus *bus, uint32_t number, uint32_t pc)
{
    if (bus->swi && bus->swi(bus->context, cpu, number, pc)) return A4_REDIRECT;
    return armv4t_trap(cpu, A4_SOFTWARE, pc);
}

static inline Armv4tExit armv4t_coprocessor(Armv4tState *cpu, const Armv4tBus *bus, Armv4tArm t, uint32_t pc)
{
    if (M0_ARMV4T_MODEL(cpu) == ARMV4T_ARM920T && bus->coprocessor && bus->coprocessor(bus->context, cpu, t))
        return A4_REDIRECT;
    return armv4t_trap(cpu, A4_UNDEFINED, pc);
}

/* Both decoded entry points are usable with compile-time constant operands. */
static inline Armv4tExit armv4t_run_arm(Armv4tState *cpu, const Armv4tBus *bus, Armv4tArm t)
{
    uint32_t pc = cpu->r[15];
    cpu->r[15] += 4;
    if (!armv4t_pass(t.cond, cpu->cpsr)) return A4_NEXT;
    if (t.op == A4_SWI) return armv4t_swi(cpu, bus, t.imm, pc);
    Armv4tExit exit = armv4t_arm_body(cpu, t, pc);
    if (exit == A4_MEMORY) return armv4t_arm_memory(cpu, bus, t, pc);
    if (exit == A4_COPROCESSOR) return armv4t_coprocessor(cpu, bus, t, pc);
    return exit;
}

static inline Armv4tExit armv4t_run_thumb(Armv4tState *cpu, const Armv4tBus *bus, Armv4tThumb t)
{
    uint32_t pc = cpu->r[15];
    cpu->r[15] += 2;
    if (t.op == T4_SWI) return armv4t_swi(cpu, bus, (uint32_t)t.imm, pc);
    Armv4tExit exit = armv4t_thumb_body(cpu, t, pc);
    return exit == A4_MEMORY ? armv4t_thumb_memory(cpu, bus, t, pc) : exit;
}

static inline Armv4tExit armv4t_step(Armv4tState *cpu, const Armv4tBus *bus)
{
    uint32_t pc = cpu->r[15], word = 0;
    int thumb = !!(cpu->cpsr & A4_T);
    if (!bus->access(bus->context, pc, thumb ? 2 : 4, A4_FETCH, &word))
        return armv4t_trap(cpu, A4_PREFETCH_ABORT, pc);
    return thumb ? armv4t_run_thumb(cpu, bus, armv4t_thumb((uint16_t)word))
                 : armv4t_run_arm(cpu, bus, armv4t_arm(word));
}
#endif
