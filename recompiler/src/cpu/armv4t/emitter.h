#pragma once
#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <string>
#include <stdexcept>
#if __has_include("../../../../targets/common/runtime/armv4t_arm.h")
#include "../../../../targets/common/runtime/armv4t_arm.h"
#include "../../../../targets/common/runtime/armv4t_thumb.h"
#include "../../../../targets/common/runtime/armv4t_alu.h"
#else
#include "armv4t_arm.h"
#include "armv4t_thumb.h"
#include "armv4t_alu.h"
#endif

namespace m0boy::armv4t {
inline std::string fmt(const char* format, ...) __attribute__((format(printf, 1, 2)));
inline std::string fmt(const char* format, ...) {
    char buffer[512];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(buffer, sizeof buffer, format, args);
    va_end(args);
    if (length < 0) throw std::runtime_error("ARM code formatting failed");
    if (size_t(length) < sizeof buffer) return buffer;
    std::string full(size_t(length), '\0');
    va_start(args, format);
    vsnprintf(full.data(), full.size() + 1, format, args);
    va_end(args);
    return full;
}

inline std::string source_reg(unsigned reg, unsigned bias) {
    if (reg == A4_NONE) return "0u";
    return reg == 15 ? fmt("pc + %uu", bias) : fmt("cpu->r[%u]", reg);
}

// Straight-line ALU runs use the common shifter and ALU. Name each result
// separately so a later write can kill a value or its NZCV before writeback.
struct LocalAlu {
    std::string regs[15], flags;
    std::string reg_base = "cpu->r";
    std::string psr_base = "cpu->cpsr";

    static bool decode(bool thumb, uint32_t word, Armv4tArm& t) {
        if (!thumb) {
            t = armv4t_arm(word);
            return t.cond != 15 && t.op <= A4_MVN && t.rd != 15 && !t.user;
        }
        const auto u = armv4t_thumb(static_cast<uint16_t>(word));
        if (u.op < T4_ADD || u.op > T4_CMP) return false;
        static constexpr Armv4tArmOp ops[] = {A4_ADD, A4_SUB, A4_MOV, A4_CMP};
        t = {};
        t.op = ops[u.op - T4_ADD];
        t.rd = u.op == T4_CMP ? uint8_t(A4_NONE) : u.rd;
        t.rn = u.rn;
        t.rm = u.rm;
        t.rs = A4_NONE;
        t.imm = u.imm;
        t.flags = 1;
        t.cond = 14;
        return true;
    }

    std::string status() const { return flags.empty() ? psr_base : flags + ".nzcv"; }

    std::string reg(unsigned r) const { return reg_base + "[" + std::to_string(r) + "]"; }

    std::string source(unsigned reg, uint32_t visible) const {
        if (reg == A4_NONE) return "0u";
        if (reg == 15) return fmt("0x%xu", visible);
        return regs[reg].empty() ? this->reg(reg) : regs[reg];
    }

    std::string emit(const Armv4tArm& t, uint32_t pc) {
        const auto name = fmt("v_%08x", pc);
        const auto psr = status();
        const uint32_t visible = pc + (t.rs == A4_NONE ? 8 : 12);
        std::string rhs;
        if (t.rm == A4_NONE) {
            auto carry = t.amount ? fmt("0x%xu", t.imm >> 31 << 29) : psr + " & A4_C";
            rhs = fmt("(Armv4tShift){0x%xu, %s}", t.imm, carry.c_str());
        } else {
            auto amount = t.rs == A4_NONE ? fmt("%uu", unsigned(t.amount)) : source(t.rs, pc + 8);
            rhs = fmt("armv4t_shift(%s, %u, %s, %s)", source(t.rm, visible).c_str(),
                      unsigned(t.shift), amount.c_str(), psr.c_str());
        }
        auto line = fmt("            Armv4tResult %s = armv4t_alu(%u, %s, %s, %s);\n",
                        name.c_str(), unsigned(t.op), source(t.rn, visible).c_str(), rhs.c_str(), psr.c_str());
        if (t.cond != 14)
            line += fmt("            if (!armv4t_pass(%u, %s)) %s = (Armv4tResult){%s, %s & A4_NZCV};\n",
                        unsigned(t.cond), psr.c_str(), name.c_str(),
                        t.rd == A4_NONE ? "0u" : source(t.rd, visible).c_str(), psr.c_str());
        if (t.rd != A4_NONE) regs[t.rd] = name + ".value";
        if (t.flags) flags = name;
        return line;
    }

    std::string spill(uint32_t pc) const {
        std::string out;
        for (unsigned i = 0; i < 15; ++i)
            if (!regs[i].empty()) out += fmt("            %s = %s;\n", reg(i).c_str(), regs[i].c_str());
        if (!flags.empty()) out += "            armv4t_flags(cpu, " + flags + ");\n";
        return out + fmt("            cpu->r[15] = 0x%08xu;\n", pc);
    }
};

// A repeated sample gives identical results if no live-in is overwritten
// and neither the output values nor final flags depend on incoming NZCV.
struct PollInputs {
    unsigned live = 0;
    bool independent = true;
    bool full_flags = false;

    void observe(const LocalAlu& local, const Armv4tArm& op) {
        independent &= op.cond == 14 && op.op != A4_ADC && op.op != A4_SBC &&
                       op.op != A4_RSC && op.shift != A4_RRX;
        for (unsigned r : {op.rn, op.rm, op.rs})
            if (r < 15 && local.regs[r].empty()) live |= 1u << r;
        if (op.flags && (op.op == A4_CMP || op.op == A4_CMN || op.op == A4_ADD ||
                         op.op == A4_SUB || op.op == A4_RSB)) full_flags = true;
    }

    bool invariant(const LocalAlu& local) const {
        for (unsigned r = 0; r < 15; ++r)
            if ((live & (1u << r)) && !local.regs[r].empty()) return false;
        return independent && full_flags;
    }
};

inline std::string alu_body(unsigned op, unsigned rd, unsigned rn, const std::string& rhs,
                     bool flags, const char* carry, unsigned bias = 8) {
    const auto dest = rd == A4_NONE ? "" : rd == 15 ? "uint32_t target = " : fmt("cpu->r[%u] = ", rd);
    auto body = fmt("    %s@alu(cpu, %u, %s, %s, %s, %s);\n", dest.c_str(), op,
                    source_reg(rn, bias).c_str(), rhs.c_str(), flags && rd != 15 ? "true" : "false", carry);
    if (rd == 15)
        body += flags ? "    armv4t_restore(cpu, target);\n" : "    armv4t_jump(cpu, target);\n";
    return body;
}

// The caller advances R15 and supplies the machine-specific C runtime names.
inline std::string handler(bool thumb, uint32_t opcode, const std::string& prefix,
                           const std::string& next) {
    unsigned condition;
    std::string body;
    std::string result;
    bool needs_bus = false;
    auto software_interrupt = [&](uint32_t number) {
        // GBA keeps the PC implicit between branches. BIOS calls can read the return address.
        body = fmt("    cpu->r[15] = pc + %u;\n    Armv4tBus bus = @full_bus(cpu);\n", thumb ? 2u : 4u);
        result = fmt("@exit(cpu, armv4t_swi(cpu, &bus, %uu, pc))", number);
    };
    if (!thumb) {
        const auto t = armv4t_arm(opcode);
        condition = t.cond;
        if (t.op >= A4_MUL && t.op <= A4_LDM) {
            const auto operand = fmt("(Armv4tArm){.op=%u,.imm=%uu,.list=%u,.rd=%u,.rn=%u,.rm=%u,.rs=%u,"
                                     ".shift=%u,.amount=%u,.flags=%u,.pre=%u,.up=%u,.writeback=%u,.user=%u}",
                                     unsigned(t.op), t.imm, unsigned(t.list), unsigned(t.rd), unsigned(t.rn),
                                     unsigned(t.rm), unsigned(t.rs), unsigned(t.shift), unsigned(t.amount),
                                     unsigned(t.flags), unsigned(t.pre), unsigned(t.up), unsigned(t.writeback),
                                     unsigned(t.user));
            if (t.op <= A4_SMLAL)
                body = "    armv4t_product(cpu, " + operand + ");\n";
            else {
                needs_bus = true;
                result = "@exit(cpu, armv4t_arm_memory(cpu, &bus, " + operand + ", pc))";
            }
        }
        if (t.op == A4_MCR || t.op == A4_MRC) {
            needs_bus = true;
            result = fmt("@exit(cpu, armv4t_coprocessor(cpu, &bus, (Armv4tArm){.op=%u,.rd=%u,.rn=%u,.rm=%u,"
                         ".cp=%u,.opc1=%u,.opc2=%u}, pc))", unsigned(t.op), unsigned(t.rd), unsigned(t.rn),
                         unsigned(t.rm), unsigned(t.cp), unsigned(t.opc1), unsigned(t.opc2));
        }
        if (t.op == A4_SWI) software_interrupt(t.imm);
        if (t.op == A4_MRS || t.op == A4_MSR)
            body = fmt("    armv4t_psr(cpu, (Armv4tArm){.op=%u,.imm=%uu,.rd=%u,.rm=%u,.saved=%u,.mask=%u});\n",
                       unsigned(t.op), t.imm, unsigned(t.rd), unsigned(t.rm), unsigned(t.saved), unsigned(t.mask));
        if (t.op == A4_BX)
            body = "    armv4t_exchange(cpu, " + source_reg(t.rm, 8) + ");\n";
        if (t.op <= A4_MVN && !t.user && t.rm == A4_NONE) {
            const char* carry = t.amount ? (t.imm >> 31 ? "true" : "false") : "(cpu->cpsr & C) != 0";
            body = alu_body(t.op, t.rd, t.rn, fmt("0x%xu", t.imm), t.flags, carry);
        }
        if (t.op <= A4_MVN && !t.user && t.rm != A4_NONE) {
            const bool reg = t.rs != A4_NONE;
            const unsigned bias = reg ? 12 : 8;
            const auto amount = reg ? source_reg(t.rs, 8) : fmt("%uu", unsigned(t.amount));
            body = fmt("    Armv4tShift rhs = armv4t_shift(%s, %u, %s, cpu->cpsr);\n",
                       source_reg(t.rm, bias).c_str(), unsigned(t.shift), amount.c_str());
            body += alu_body(t.op, t.rd, t.rn, "rhs.value", t.flags, "rhs.carry", bias);
        }
        if (t.op == A4_BL) body = "    cpu->r[14] = pc + 4;\n";
        if (t.op == A4_B || t.op == A4_BL)
            body += fmt("    cpu->r[15] = pc + 0x%xu;\n", 8u + t.imm);
    } else {
        const auto t = armv4t_thumb(static_cast<uint16_t>(opcode));
        condition = t.cond;
        if ((t.op == T4_LDR || t.op == T4_STR) && t.rm == T4_NONE)
            result = fmt("@thumb_word(cpu, pc, %s, %u, %u, %u)",
                         t.op == T4_LDR ? "T4_LDR" : "T4_STR", unsigned(t.rd),
                         unsigned(t.rn), unsigned(t.imm));
        if (result.empty() && ((t.op >= T4_STR && t.op <= T4_LDRSH) ||
                               (t.op >= T4_PUSH && t.op <= T4_LDM))) {
            needs_bus = true;
            result = fmt("@exit(cpu, armv4t_thumb_memory(cpu, &bus, "
                         "(Armv4tThumb){.op=%u,.imm=%d,.list=%u,.rd=%u,.rn=%u,.rm=%u}, pc))",
                         unsigned(t.op), t.imm, unsigned(t.list), unsigned(t.rd), unsigned(t.rn), unsigned(t.rm));
        }
        if (t.op == T4_SWI) software_interrupt(t.imm);
        if (t.op == T4_BX)
            body = "    armv4t_exchange(cpu, " + source_reg(t.rm, 4) + ");\n";
        if (t.op == T4_ADDRESS || t.op == T4_ADJUST_SP) {
            const char* base = t.rn == 15 ? "((pc + 4u) & ~3u)" : "cpu->r[13]";
            body = fmt("    cpu->r[%u] = %s %c %uu;\n", unsigned(t.rd), base,
                       t.imm < 0 ? '-' : '+', unsigned(t.imm < 0 ? -t.imm : t.imm));
        }
        if (t.op >= T4_ADD_HI && t.op <= T4_MOV_HI) {
            static constexpr unsigned ops[] = {A4_ADD, A4_CMP, A4_MOV};
            const bool compare = t.op == T4_CMP_HI;
            body = alu_body(ops[t.op - T4_ADD_HI], compare ? unsigned(A4_NONE) : t.rd,
                            t.rn, source_reg(t.rm, 4), compare, "(cpu->cpsr & C) != 0", 4);
        }
        if (t.op >= T4_ADD && t.op <= T4_CMP) {
            static constexpr unsigned ops[] = {A4_ADD, A4_SUB, A4_MOV, A4_CMP};
            const auto rhs = t.rm == T4_NONE ? fmt("0x%xu", unsigned(t.imm)) : source_reg(t.rm, 4);
            body = alu_body(ops[t.op - T4_ADD], t.op == T4_CMP ? unsigned(A4_NONE) : t.rd,
                            t.rn, rhs, true, "(cpu->cpsr & C) != 0");
        }
        if ((t.op >= T4_LSL && t.op <= T4_ASR) ||
            (t.op >= T4_LSL_REG && t.op <= T4_ASR_REG) || t.op == T4_ROR) {
            const bool reg = t.rm != T4_NONE;
            const unsigned type = t.op == T4_ROR ? 3 : t.op - (reg ? T4_LSL_REG : T4_LSL);
            const auto amount = reg ? source_reg(t.rm, 4) : fmt("%uu", unsigned(t.imm));
            body = fmt("    Armv4tShift rhs = armv4t_shift(%s, %u, %s, cpu->cpsr);\n",
                       source_reg(t.rn, 4).c_str(), type, amount.c_str());
            body += fmt("    cpu->r[%u] = @alu(cpu, 13, 0u, rhs.value, true, rhs.carry);\n", unsigned(t.rd));
        } else if (t.op == T4_MUL) {
            body = fmt("    cpu->r[%u] *= cpu->r[%u];\n    @nz(cpu, cpu->r[%u]);\n",
                       unsigned(t.rd), unsigned(t.rm), unsigned(t.rd));
        } else if (t.op >= T4_AND && t.op <= T4_MVN) {
            static constexpr unsigned ops[] = {
                A4_AND, A4_EOR, A4_NONE, A4_NONE, A4_NONE, A4_ADC, A4_SBC, A4_NONE,
                A4_TST, A4_SUB, A4_CMP, A4_CMN, A4_ORR, A4_NONE, A4_BIC, A4_MVN};
            const bool test = t.op == T4_TST || t.op == T4_CMP_REG || t.op == T4_CMN;
            body = alu_body(ops[t.op - T4_AND], test ? unsigned(A4_NONE) : t.rd, t.rn,
                            source_reg(t.rm, 4), true, "(cpu->cpsr & C) != 0");
        }
        if (t.op == T4_BRANCH || t.op == T4_BL_HIGH)
            body = fmt("    cpu->r[%u] = pc + 0x%xu;\n", t.op == T4_BRANCH ? 15u : 14u, 4u + t.imm);
        if (t.op == T4_BL_LOW)
            body = fmt("    cpu->r[15] = (cpu->r[14] + 0x%xu) & ~1u;\n", unsigned(t.imm)) +
                   "    cpu->r[14] = (pc + 2) | 1u;\n";
    }
    if (!result.empty()) {
        if (needs_bus) body = "    Armv4tBus bus = @cpu_bus(cpu);\n";
        body += "    return " + result + ";\n";
    }
    else if (body.empty()) body = fmt("    return @%s(cpu, 0x%xu, pc);\n", thumb ? "thumb" : "arm", opcode);
    else body += "    return NEXT_STEP;\n";
    if (condition != 14)
        body = fmt("    if (!armv4t_pass(%u, cpu->cpsr)) return NEXT_STEP;\n", condition) + body;
    for (size_t pos = 0; (pos = body.find("@", pos)) != std::string::npos; pos += prefix.size())
        body.replace(pos, 1, prefix);
    const std::string token = "NEXT_STEP";
    for (size_t pos = 0; (pos = body.find(token, pos)) != std::string::npos; pos += next.size())
        body.replace(pos, token.size(), next);
    return body;
}

// Straight-line constant hints for memory address specialization. Every use
// is guarded by the actual base register, so an interrupt, an unusual entry
// or a rewritten literal only makes the guard fail and keeps the generic path.
struct Constants {
    uint32_t value[16] = {};
    unsigned known = 0;
    bool get(unsigned r, uint32_t& v) const {
        if (r >= 15 || !(known & (1u << r))) return false;
        v = value[r];
        return true;
    }
    void set(unsigned r, uint32_t v) {
        if (r < 15) { value[r] = v; known |= 1u << r; }
    }
    void kill(unsigned r) { if (r < 15) known &= ~(1u << r); }
    void clear() { known = 0; }
};

template <class Reader>
void track_arm(Constants& c, uint32_t pc, uint32_t word, Reader read) {
    Armv4tArm t = armv4t_arm(word);
    const uint32_t visible = pc + (t.rs == A4_NONE ? 8u : 12u);
    const auto source = [&](unsigned r, uint32_t& v) -> bool {
        if (r == A4_NONE) { v = 0; return true; }
        if (r == 15) { v = visible; return true; }
        return c.get(r, v);
    };
    if (t.op <= A4_MVN) {
        const bool writes = t.rd < 15;
        if (t.cond != 14) { if (writes) c.kill(t.rd); return; }
        bool ok = true;
        uint32_t a = 0, b = 0;
        if (t.op != A4_MOV && t.op != A4_MVN) ok = source(t.rn, a);
        if (t.rm == A4_NONE) b = t.imm;
        else if (ok) {
            if (!source(t.rm, b)) ok = false;
            else if (t.rs != A4_NONE) {
                uint32_t amount = 0;
                if (!source(t.rs, amount) || t.shift == A4_RRX) ok = false;
                else b = armv4t_shift(b, t.shift, amount, 0).value;
            } else if (t.shift == A4_RRX) ok = false;
            else b = armv4t_shift(b, t.shift, t.amount, 0).value;
        }
        if (t.op == A4_ADC || t.op == A4_SBC || t.op == A4_RSC) ok = false;
        if (ok) {
            Armv4tResult r = armv4t_alu(t.op, a, (Armv4tShift){b, 0}, 0);
            if (writes) c.set(t.rd, r.value);
        } else if (writes) c.kill(t.rd);
        return;
    }
    switch (t.op) {
    case A4_LDR: case A4_LDRB: case A4_LDRH: case A4_LDRSB: case A4_LDRSH:
        if (t.op == A4_LDR && t.rn == 15 && t.pre && t.rm == A4_NONE &&
            !t.user && t.writeback == 0 && t.cond == 14) {
            uint32_t address = t.up ? pc + 8 + t.imm : pc + 8 - t.imm;
            uint32_t value;
            if (read(address, 4, value)) { c.set(t.rd, value); return; }
        }
        if (!t.pre || t.writeback) c.kill(t.rn);
        c.kill(t.rd);
        return;
    case A4_STR: case A4_STRB: case A4_STRH:
        if (!t.pre || t.writeback) c.kill(t.rn);
        return;
    case A4_LDM:
        if (t.writeback) c.kill(t.rn);
        for (unsigned r = 0; r < 15; ++r)
            if (t.list & (1u << r)) c.kill(r);
        if (t.user || (t.list & 0x8000)) c.clear();
        return;
    case A4_STM:
        if (t.writeback) c.kill(t.rn);
        if (t.user) c.clear();
        return;
    case A4_SWP: case A4_SWPB:
        c.kill(t.rd);
        return;
    case A4_MUL: case A4_MLA: case A4_UMULL: case A4_UMLAL: case A4_SMULL: case A4_SMLAL:
    case A4_B: case A4_BL: case A4_BX: case A4_SWI: case A4_MRS: case A4_MSR:
    case A4_MCR: case A4_MRC: case A4_CDP: case A4_STC: case A4_LDC: case A4_INVALID:
    default:
        c.clear();
        return;
    }
}

template <class Reader>
void track_thumb(Constants& c, uint32_t pc, uint32_t word, Reader read) {
    Armv4tThumb t = armv4t_thumb((uint16_t)word);
    if (t.cond != 14) { c.clear(); return; }
    const auto get = [&](unsigned r, uint32_t& v) -> bool {
        if (r == 15) { v = pc + 4; return true; }
        return c.get(r, v);
    };
    switch (t.op) {
    case T4_MOV:
        c.set(t.rd, t.imm);
        return;
    case T4_ADD: case T4_SUB: {
        uint32_t a = 0, b = 0;
        if (t.rm == T4_NONE) {
            if (get(t.rn, a)) c.set(t.rd, t.op == T4_ADD ? a + t.imm : a - (uint32_t)t.imm);
            else c.kill(t.rd);
        } else if (get(t.rn, a) && get(t.rm, b)) c.set(t.rd, t.op == T4_ADD ? a + b : a - b);
        else c.kill(t.rd);
        return;
    }
    case T4_LDR:
        if (t.rn == 15) {
            uint32_t address = ((pc + 4) & ~3u) + (uint32_t)t.imm, value;
            if (read(address, 4, value)) { c.set(t.rd, value); return; }
        }
        c.kill(t.rd);
        return;
    case T4_LDRB: case T4_LDRH: case T4_LDRSB: case T4_LDRSH:
        c.kill(t.rd);
        return;
    case T4_STR: case T4_STRH: case T4_STRB: case T4_PUSH: case T4_STM:
        return;
    case T4_POP: case T4_LDM:
        for (unsigned r = 0; r < 15; ++r)
            if (t.list & (1u << r)) c.kill(r);
        if (t.list & 0x8000) c.clear();
        return;
    case T4_ADDRESS: case T4_ADJUST_SP: {
        uint32_t a = 0;
        if (get(t.rn, a)) c.set(t.rd, a + (uint32_t)t.imm);
        else c.kill(t.rd);
        return;
    }
    case T4_MOV_HI: case T4_ADD_HI: case T4_CMP_HI: {
        if (t.rd == 15) { c.clear(); return; }
        if (t.op == T4_CMP_HI) return;
        uint32_t a = 0, b = 0;
        if (t.op == T4_MOV_HI) {
            if (t.rm < 15 && c.get(t.rm, b)) c.set(t.rd, b);
            else if (t.rm == 15) c.set(t.rd, pc + 4);
            else c.kill(t.rd);
        } else if (get(t.rn, a) && get(t.rm, b)) c.set(t.rd, a + b);
        else c.kill(t.rd);
        return;
    }
    case T4_LSL: case T4_LSR: case T4_ASR: {
        uint32_t a = 0;
        if (get(t.rn, a)) {
            unsigned shift = t.op == T4_LSL ? A4_LSL : t.op == T4_LSR ? A4_LSR : A4_ASR;
            c.set(t.rd, armv4t_shift(a, shift, (unsigned)t.imm, 0).value);
        } else c.kill(t.rd);
        return;
    }
    case T4_AND: case T4_EOR: case T4_LSL_REG: case T4_LSR_REG: case T4_ASR_REG:
    case T4_ADC: case T4_SBC: case T4_ROR: case T4_NEG: case T4_ORR: case T4_MUL:
    case T4_BIC: case T4_MVN:
        c.kill(t.rd);
        return;
    case T4_TST: case T4_CMP_REG: case T4_CMN: case T4_CMP:
        return;
    case T4_BRANCH: case T4_SWI: case T4_BL_HIGH: case T4_BL_LOW: case T4_BX:
    default:
        c.clear();
        return;
    }
}
} // namespace m0boy::armv4t
