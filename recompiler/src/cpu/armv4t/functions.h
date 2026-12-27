#pragma once
/**
 * @file functions.h
 * @brief Formed ARM/Thumb functions with local registers for the true port.
 */
#include "emitter.h"
#include "regions.h"

#include <algorithm>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace m0boy::armv4t {

struct ArmFunctionPlan {
    uint32_t entry = 0;
    std::vector<uint32_t> addresses;
    std::vector<uint32_t> words;
    unsigned max_steps = 0;   // 0 when loops or internal calls make it unbounded
    bool unbounded = false;
};

inline bool thumb_decode_alu(const Armv4tThumb& t, Armv4tArm& op) {
    op = {};
    op.cond = 14;
    op.rn = A4_NONE;
    op.rm = A4_NONE;
    op.rs = A4_NONE;
    op.rd = A4_NONE;
    switch (t.op) {
    case T4_LSL: case T4_LSR: case T4_ASR:
        op.op = A4_MOV; op.rd = t.rd; op.rm = t.rn;
        op.shift = t.op == T4_LSL ? A4_LSL : t.op == T4_LSR ? A4_LSR : A4_ASR;
        op.amount = (uint8_t)t.imm; op.flags = 1; return true;
    case T4_LSL_REG: case T4_LSR_REG: case T4_ASR_REG: case T4_ROR:
        op.op = A4_MOV; op.rd = t.rd; op.rm = t.rn; op.rs = t.rm;
        op.shift = t.op == T4_ROR ? A4_ROR : t.op == T4_LSL_REG ? A4_LSL :
                   t.op == T4_LSR_REG ? A4_LSR : A4_ASR;
        op.flags = 1; return true;
    case T4_ADD: case T4_SUB:
        op.op = t.op == T4_ADD ? A4_ADD : A4_SUB;
        op.rd = t.rd; op.rn = t.rn; op.flags = 1;
        if (t.rm == T4_NONE) op.imm = (uint32_t)t.imm; else op.rm = t.rm;
        return true;
    case T4_MOV: op.op = A4_MOV; op.rd = t.rd; op.imm = (uint32_t)t.imm; op.flags = 1; return true;
    case T4_CMP: op.op = A4_CMP; op.rn = t.rn; op.imm = (uint32_t)t.imm; op.flags = 1; return true;
    case T4_AND: op.op = A4_AND; op.rd = t.rd; op.rn = t.rn; op.rm = t.rm; op.flags = 1; return true;
    case T4_EOR: op.op = A4_EOR; op.rd = t.rd; op.rn = t.rn; op.rm = t.rm; op.flags = 1; return true;
    case T4_ADC: op.op = A4_ADC; op.rd = t.rd; op.rn = t.rn; op.rm = t.rm; op.flags = 1; return true;
    case T4_SBC: op.op = A4_SBC; op.rd = t.rd; op.rn = t.rn; op.rm = t.rm; op.flags = 1; return true;
    case T4_ORR: op.op = A4_ORR; op.rd = t.rd; op.rn = t.rn; op.rm = t.rm; op.flags = 1; return true;
    case T4_BIC: op.op = A4_BIC; op.rd = t.rd; op.rn = t.rn; op.rm = t.rm; op.flags = 1; return true;
    case T4_TST: case T4_CMP_REG: case T4_CMN:
        op.op = t.op == T4_TST ? A4_TST : t.op == T4_CMN ? A4_CMN : A4_CMP;
        op.rn = t.rn; op.rm = t.rm; op.flags = 1; return true;
    case T4_NEG:
        op.op = A4_SUB; op.rd = t.rd; op.rm = t.rm; op.flags = 1; return true;
    case T4_MVN:
        op.op = A4_MVN; op.rd = t.rd; op.rm = t.rm; op.flags = 1; return true;
    case T4_ADD_HI: case T4_MOV_HI: case T4_CMP_HI:
        if (t.rm == 15 || (t.rn == 15 && t.op == T4_ADD_HI) || t.rd == 15) return false;
        if (t.op == T4_ADD_HI) { op.op = A4_ADD; op.rd = t.rd; op.rn = t.rn; op.rm = t.rm; }
        else if (t.op == T4_MOV_HI) { op.op = A4_MOV; op.rd = t.rd; op.rm = t.rm; }
        else { op.op = A4_CMP; op.rn = t.rn; op.rm = t.rm; op.flags = 1; }
        return true;
    default:
        return false;
    }
}

inline bool arm_function_insn(uint32_t pc, uint32_t word, std::vector<uint32_t>& nexts, bool& returns) {
    const Armv4tArm t = armv4t_arm(word);
    nexts.clear();
    returns = false;
    if (t.cond == 15) return false;
    if (t.op <= A4_MVN) {
        if (t.user && t.rd != 15) return false;
        if (t.rd == 15) {
            if (!(t.op == A4_MOV && t.rn == A4_NONE && t.rm == 14 && t.shift == A4_LSL &&
                  t.amount == 0 && !t.flags))
                return false;
            returns = true;
            if (t.cond != 14) nexts.push_back(pc + 4);
            return true;
        }
        Armv4tArm op;
        if (!LocalAlu::decode(false, word, op)) return false;
        nexts.push_back(pc + 4);
        return true;
    }
    switch (t.op) {
    case A4_B: {
        nexts.push_back(pc + 8 + t.imm);
        if (t.cond != 14) nexts.push_back(pc + 4);
        return true;
    }
    case A4_BL:
        nexts.push_back(pc + 4);
        return true;
    case A4_BX:
        if (t.rm != 14) return false;
        returns = true;
        if (t.cond != 14) nexts.push_back(pc + 4);
        return true;
    case A4_MUL: case A4_MLA: case A4_UMULL: case A4_UMLAL: case A4_SMULL: case A4_SMLAL:
        if (t.rd >= 15 || t.rm >= 15 || t.rs >= 15 || (t.op != A4_MUL && t.rn >= 15)) return false;
        nexts.push_back(pc + 4);
        return true;
    case A4_LDR: case A4_LDRB: case A4_LDRH: case A4_LDRSB: case A4_LDRSH:
    case A4_STR: case A4_STRB: case A4_STRH: {
        if (t.rd >= 15 || t.user) return false;
        if (t.rn == 15 && (!t.pre || t.writeback)) return false;
        if (t.rm != A4_NONE && t.rs != A4_NONE) return false;
        if (t.rm == 15) return false;
        nexts.push_back(pc + 4);
        return true;
    }
    case A4_LDM: case A4_STM:
        if (t.user || !t.list || (t.rn == 15 && t.writeback) ||
            (t.writeback && (t.list & (1u << t.rn))))
            return false;
        if (t.op == A4_LDM && (t.list & 0x8000)) {
            returns = true;
            if (t.cond != 14) nexts.push_back(pc + 4);
        } else {
            nexts.push_back(pc + 4);
        }
        return true;
    default:
        return false;
    }
}

inline bool analyze_arm_function(const Instructions& code, uint32_t entry, ArmFunctionPlan& plan) {
    std::map<uint32_t, int> state;
    std::map<uint32_t, uint32_t> words;
    bool has_return = false;
    std::function<bool(uint32_t)> visit = [&](uint32_t at) -> bool {
        auto st = state.find(at);
        if (st != state.end()) return true;
        auto it = code.find(at);
        if (it == code.end()) return false;
        uint32_t word = it->second;
        std::vector<uint32_t> nexts;
        bool returns = false;
        if (!arm_function_insn(at, word, nexts, returns)) return false;
        if (returns) has_return = true;
        state[at] = 1;
        words[at] = word;
        if (words.size() > 512) return false;
        for (uint32_t next : nexts)
            if (!visit(next)) return false;
        state[at] = 2;
        return true;
    };
    if (!visit(entry) || !has_return) return false;
    plan = {};
    plan.entry = entry;
    for (const auto& [pc, word] : words) {
        plan.addresses.push_back(pc);
        plan.words.push_back(word);
        const Armv4tArm t = armv4t_arm(word);
        if (t.op == A4_BL || (t.op == A4_B && pc + 8 + t.imm <= pc)) plan.unbounded = true;
    }
    plan.max_steps = plan.unbounded ? 0 : static_cast<unsigned>(plan.addresses.size());
    return true;
}

inline bool thumb_function_insn(uint32_t pc, uint32_t word, std::vector<uint32_t>& nexts, bool& returns) {
    const Armv4tThumb t = armv4t_thumb((uint16_t)word);
    returns = false;
    nexts.clear();
    switch (t.op) {
    case T4_BX:
        if (t.rm != 14) return false;
        returns = true;
        return true;
    case T4_MOV_HI:
        if (t.rd == 15) {
            if (t.rm != 14) return false;
            returns = true;
            return true;
        }
        if (t.rm == 15) return false;
        nexts.push_back(pc + 2); return true;
    case T4_ADD_HI: case T4_CMP_HI:
        if (t.rd == 15 || t.rm == 15 || t.rn == 15) return false;
        nexts.push_back(pc + 2); return true;
    case T4_BRANCH:
        nexts.push_back(pc + 4 + (uint32_t)t.imm);
        if (t.cond != 14) nexts.push_back(pc + 2);
        return true;
    case T4_BL_HIGH: case T4_BL_LOW:
        nexts.push_back(pc + 2);
        return true;
    case T4_LDR: case T4_STR: case T4_LDRB: case T4_STRB:
    case T4_LDRH: case T4_STRH: case T4_LDRSB: case T4_LDRSH:
        if (t.rd == 15) return false;
        if (t.rn >= 15 && !(t.op == T4_LDR && t.rm == T4_NONE)) return false;
        if (t.rm != T4_NONE && t.rm >= 15) return false;
        nexts.push_back(pc + 2); return true;
    case T4_PUSH:
        if (!t.list) return false;
        nexts.push_back(pc + 2); return true;
    case T4_POP:
        if (!t.list) return false;
        if (t.list & 0x8000) { returns = true; return true; }
        nexts.push_back(pc + 2); return true;
    case T4_LDM: case T4_STM:
        if (!t.list || t.rn >= 15 || (t.list & (1u << t.rn))) return false;
        nexts.push_back(pc + 2); return true;
    case T4_MUL:
        if (t.rd >= 15 || t.rm >= 15) return false;
        nexts.push_back(pc + 2); return true;
    case T4_ADDRESS: case T4_ADJUST_SP:
        if (t.rd == 15 || (t.rn != 15 && t.rn != 13)) return false;
        nexts.push_back(pc + 2); return true;
    case T4_SWI: case T4_INVALID:
        return false;
    default: {
        Armv4tArm op;
        if (!thumb_decode_alu(t, op) || op.rd == 15 || op.rn == 15 || op.rm == 15 || op.rs == 15)
            return false;
        nexts.push_back(pc + 2);
        return true;
    }
    }
}

inline bool analyze_thumb_function(const Instructions& code, uint32_t entry, ArmFunctionPlan& plan) {
    std::map<uint32_t, int> state;
    std::map<uint32_t, uint32_t> words;
    bool has_return = false;
    std::function<bool(uint32_t)> visit = [&](uint32_t at) -> bool {
        auto st = state.find(at);
        if (st != state.end()) return true;
        auto it = code.find(at);
        if (it == code.end()) return false;
        uint32_t word = it->second;
        std::vector<uint32_t> nexts;
        bool returns = false;
        if (!thumb_function_insn(at, word, nexts, returns)) return false;
        if (returns) has_return = true;
        state[at] = 1;
        words[at] = word;
        if (words.size() > 512) return false;
        for (uint32_t next : nexts)
            if (!visit(next)) return false;
        state[at] = 2;
        return true;
    };
    if (!visit(entry) || !has_return) return false;
    plan = {};
    plan.entry = entry;
    for (const auto& [pc, word] : words) {
        plan.addresses.push_back(pc);
        plan.words.push_back(word);
        const Armv4tThumb t = armv4t_thumb((uint16_t)word);
        if (t.op == T4_BL_HIGH || t.op == T4_BL_LOW ||
            (t.op == T4_BRANCH && pc + 4 + (uint32_t)t.imm <= pc))
            plan.unbounded = true;
    }
    plan.max_steps = plan.unbounded ? 0 : static_cast<unsigned>(plan.addresses.size());
    return true;
}

inline std::string arm_function_load() {
    std::string out;
    for (unsigned i = 0; i < 15; ++i)
        out += fmt("    r[%u] = cpu->r[%u];\n", i, i);
    out += "    psr = cpu->cpsr;\n";
    return out;
}

inline std::string arm_function_store(const std::string& pc_expr, const std::string& psr_expr) {
    std::string out;
    for (unsigned i = 0; i < 15; ++i)
        out += fmt("    cpu->r[%u] = r[%u];\n", i, i);
    out += fmt("    cpu->cpsr = %s;\n", psr_expr.c_str());
    out += fmt("    cpu->r[15] = %s;\n", pc_expr.c_str());
    return out;
}

struct ArmFunctionSink {
    std::string count_stmt;
    std::string leave_cond;
    std::function<std::string(const std::string& address, unsigned size, bool write, const std::string& value)> access;
    std::function<std::string(uint32_t pc)> trap;
    std::function<std::string(uint32_t pc)> enter;
    std::function<std::string(uint32_t pc, uint32_t target)> backedge;
    std::function<std::string(uint32_t pc, uint32_t target, uint32_t return_pc, bool thumb)> call;
    std::function<std::string(const std::string& lr_expr, const std::string& pc_expr)> leave_to;
};

inline std::string emit_arm_function_body(const ArmFunctionPlan& plan, const ArmFunctionSink& sink) {
    std::string out = fmt("    goto L_%08x;\n", plan.entry);
    for (size_t index = 0; index < plan.addresses.size(); ++index) {
        const uint32_t pc = plan.addresses[index], word = plan.words[index];
        const uint32_t fall = pc + 4;
        const Armv4tArm t = armv4t_arm(word);
        out += fmt("L_%08x: ;\n", pc);
        if (sink.enter) out += sink.enter(pc);
        if (!sink.count_stmt.empty()) out += "    " + sink.count_stmt + "\n";
        std::string ret;
        if (t.op == A4_BX && t.rm == 14) {
            ret = fmt("        uint32_t target_%08x = r[14];\n"
                      "        uint32_t out_psr_%08x = (psr & ~A4_T) | ((target_%08x & 1u) ? A4_T : 0u);\n"
                      "        uint32_t out_pc_%08x = target_%08x & ((out_psr_%08x & A4_T) ? ~1u : ~3u);\n",
                      pc, pc, pc, pc, pc, pc);
            ret += arm_function_store(fmt("out_pc_%08x", pc), fmt("out_psr_%08x", pc));
            ret += "        return 0;\n";
        } else if (t.op <= A4_MVN && t.rd == 15) {
            ret = fmt("        uint32_t target_%08x = r[14];\n"
                      "        uint32_t out_pc_%08x = target_%08x & ((psr & A4_T) ? ~1u : ~3u);\n",
                      pc, pc, pc);
            ret += arm_function_store(fmt("out_pc_%08x", pc), "psr");
            ret += "        return 0;\n";
        }
        if (!ret.empty()) {
            if (t.cond == 14) out += "    {\n" + ret + "    }\n";
            else {
                out += fmt("    if (armv4t_pass(%u, psr)) {\n", unsigned(t.cond)) + ret + "    }\n";
                out += fmt("    goto L_%08x;\n", fall);
            }
            continue;
        }
        if (t.op == A4_B) {
            const uint32_t target = pc + 8 + t.imm;
            const bool back = target <= pc && sink.backedge;
            const std::string edge = back ? sink.backedge(pc, target) : "";
            if (t.cond == 14) {
                if (back) out += edge;
                out += fmt("    goto L_%08x;\n", target);
            } else {
                out += fmt("    if (armv4t_pass(%u, psr)) {\n", unsigned(t.cond));
                if (back) out += edge;
                out += fmt("        goto L_%08x;\n    }\n    goto L_%08x;\n", target, fall);
            }
            continue;
        }
        if (t.op == A4_BL) {
            const uint32_t target = pc + 8 + t.imm;
            if (sink.call) {
                if (t.cond == 14) out += sink.call(pc, target, fall, false);
                else out += fmt("    if (armv4t_pass(%u, psr)) {\n", unsigned(t.cond)) +
                             sink.call(pc, target, fall, false) + "    }\n";
            }
            out += fmt("    goto L_%08x;\n", fall);
            continue;
        }
        if (t.op >= A4_MUL && t.op <= A4_SMLAL) {
            out += fmt("    if (armv4t_pass(%u, psr)) {\n", unsigned(t.cond));
            if (t.op == A4_MUL || t.op == A4_MLA) {
                out += fmt("        uint32_t value_%08x = r[%u] * r[%u]", pc, unsigned(t.rm), unsigned(t.rs));
                if (t.op == A4_MLA) out += fmt(" + r[%u]", unsigned(t.rn));
                out += ";\n";
                out += fmt("        r[%u] = value_%08x;\n", unsigned(t.rd), pc);
                out += fmt("        if (%s) psr = (psr & ~(A4_N | A4_Z)) | armv4t_nz(value_%08x);\n",
                           t.flags ? "true" : "false", pc);
            } else {
                const bool sign = t.op == A4_SMULL || t.op == A4_SMLAL;
                const bool accumulate = t.op == A4_UMLAL || t.op == A4_SMLAL;
                out += fmt("        uint64_t wide_%08x = %s((%s)r[%u] * (%s)r[%u]);\n",
                           pc, sign ? "(uint64_t)" : "", sign ? "int64_t" : "uint64_t",
                           unsigned(t.rm), sign ? "int64_t" : "uint64_t", unsigned(t.rs));
                if (accumulate)
                    out += fmt("        wide_%08x += ((uint64_t)r[%u] << 32) | r[%u];\n",
                               pc, unsigned(t.rd), unsigned(t.rn));
                out += fmt("        r[%u] = (uint32_t)wide_%08x;\n        r[%u] = (uint32_t)(wide_%08x >> 32);\n",
                           unsigned(t.rn), pc, unsigned(t.rd), pc);
                out += fmt("        if (%s) psr = (psr & ~(A4_N | A4_Z)) | "
                           "(wide_%08x ? (r[%u] & A4_N) : A4_Z);\n",
                           t.flags ? "true" : "false", pc, unsigned(t.rd));
            }
            out += "    }\n";
            out += fmt("    goto L_%08x;\n", fall);
            continue;
        }
        if (t.op <= A4_MVN) {
            LocalAlu local;
            local.reg_base = "r";
            local.psr_base = "psr";
            Armv4tArm op;
            if (!LocalAlu::decode(false, word, op)) return {};
            out += local.emit(op, pc);
            if (op.rd < 15) out += fmt("    r[%u] = v_%08x.value;\n", unsigned(op.rd), pc);
            if (op.flags) out += fmt("    psr = (psr & ~A4_NZCV) | v_%08x.nzcv;\n", pc);
            out += fmt("    goto L_%08x;\n", fall);
            continue;
        }
        if (t.op == A4_LDM || t.op == A4_STM) {
            const bool load = t.op == A4_LDM;
            const unsigned count = static_cast<unsigned>(__builtin_popcount(t.list));
            const std::string base = t.rn == 15 ? fmt("0x%08xu", pc + 8) : fmt("r[%u]", unsigned(t.rn));
            out += fmt("    if (armv4t_pass(%u, psr)) {\n", unsigned(t.cond));
            out += fmt("        uint32_t base_%08x = %s;\n", pc, base.c_str());
            out += fmt("        uint32_t end_%08x = base_%08x %c %uu;\n", pc, pc,
                       t.up ? '+' : '-', 4 * count);
            if (t.up) {
                if (t.pre) out += fmt("        uint32_t addr_%08x = base_%08x + 4u;\n", pc, pc);
                else out += fmt("        uint32_t addr_%08x = base_%08x;\n", pc, pc);
            } else {
                if (t.pre) out += fmt("        uint32_t addr_%08x = end_%08x;\n", pc, pc);
                else out += fmt("        uint32_t addr_%08x = end_%08x + 4u;\n", pc, pc);
            }
            unsigned idx = 0;
            bool base_loaded = false;
            for (unsigned reg = 0; reg < 16; ++reg) {
                if (!(t.list & (1u << reg))) continue;
                const uint32_t at = pc; (void)at;
                if (load) {
                    out += fmt("        uint32_t val_%08x_%u = 0;\n", pc, reg);
                    out += fmt("        if (!(%s)) {\n",
                               sink.access(fmt("addr_%08x + %uu", pc, 4 * idx), 4, false,
                                           fmt("val_%08x_%u", pc, reg)).c_str());
                    out += arm_function_store(fmt("0x%08xu", pc), "psr");
                    out += sink.trap(pc);
                    out += "        }\n";
                    if (reg == 15) out += fmt("        uint32_t target_%08x = val_%08x_15;\n", pc, pc);
                    else out += fmt("        r[%u] = val_%08x_%u;\n", reg, pc, reg);
                    if (reg == unsigned(t.rn)) base_loaded = true;
                } else {
                    const std::string value = reg == 15 ? fmt("0x%08xu", pc + 12) : fmt("r[%u]", reg);
                    out += fmt("        uint32_t val_%08x_%u = %s;\n", pc, reg, value.c_str());
                    out += fmt("        if (!(%s)) {\n",
                               sink.access(fmt("addr_%08x + %uu", pc, 4 * idx), 4, true,
                                           fmt("val_%08x_%u", pc, reg)).c_str());
                    out += arm_function_store(fmt("0x%08xu", pc), "psr");
                    out += sink.trap(pc);
                    out += "        }\n";
                }
                ++idx;
            }
            if (t.writeback && !(load && base_loaded))
                out += fmt("        r[%u] = end_%08x;\n", unsigned(t.rn), pc);
            if (load && (t.list & 0x8000)) {
                out += fmt("        uint32_t out_pc_%08x = target_%08x & ((psr & A4_T) ? ~1u : ~3u);\n", pc, pc);
                out += arm_function_store(fmt("out_pc_%08x", pc), "psr");
                out += "        return 0;\n";
            } else if (!sink.leave_cond.empty()) {
                out += fmt("        if (%s) {\n", sink.leave_cond.c_str());
                out += arm_function_store(fmt("0x%08xu", fall), "psr");
                out += "            return 1;\n        }\n";
            }
            out += "    }\n";
            if (!(load && (t.list & 0x8000) && t.cond == 14))
                out += fmt("    goto L_%08x;\n", fall);
            continue;
        }
        if (t.op == A4_LDR || t.op == A4_LDRB || t.op == A4_LDRH || t.op == A4_LDRSB ||
            t.op == A4_LDRSH || t.op == A4_STR || t.op == A4_STRB || t.op == A4_STRH) {
            const bool store = t.op == A4_STR || t.op == A4_STRB || t.op == A4_STRH;
            const bool sign = t.op == A4_LDRSB || t.op == A4_LDRSH;
            const unsigned size = (t.op == A4_LDR || t.op == A4_STR) ? 4 :
                                  (t.op == A4_LDRH || t.op == A4_STRH || t.op == A4_LDRSB || t.op == A4_LDRSH) ? 2 : 1;
            const std::string base = t.rn == 15 ? fmt("0x%08xu", pc + 8) : fmt("r[%u]", unsigned(t.rn));
            std::string offset;
            if (t.rm == A4_NONE) offset = fmt("0x%xu", t.imm);
            else offset = fmt("armv4t_shift(r[%u], %u, %u, psr).value", unsigned(t.rm),
                              unsigned(t.shift), unsigned(t.amount));
            const bool update = (!t.pre || t.writeback) && (store || t.rd != t.rn);
            const bool conditional = t.cond != 14;
            if (conditional) out += fmt("    if (armv4t_pass(%u, psr)) {\n", unsigned(t.cond));
            out += "    {\n";
            out += fmt("        uint32_t base_%08x = %s;\n", pc, base.c_str());
            out += fmt("        uint32_t offset_%08x = %s;\n", pc, offset.c_str());
            out += fmt("        uint32_t end_%08x = base_%08x %c offset_%08x;\n", pc, pc, t.up ? '+' : '-', pc);
            out += fmt("        uint32_t addr_%08x = %s;\n", pc, t.pre ? fmt("end_%08x", pc).c_str() : fmt("base_%08x", pc).c_str());
            out += fmt("        uint32_t val_%08x = %s;\n", pc, store ? fmt("r[%u]", unsigned(t.rd)).c_str() : "0u");
            out += fmt("        if (!(%s)) {\n",
                       sink.access(fmt("addr_%08x", pc), size, store, fmt("val_%08x", pc)).c_str());
            out += arm_function_store(fmt("0x%08xu", pc), "psr");
            out += sink.trap(pc);
            out += "        }\n";
            if (update) out += fmt("        r[%u] = end_%08x;\n", unsigned(t.rn), pc);
            if (!store)
                out += fmt("        r[%u] = armv4t_load_value(val_%08x, %u, %s, addr_%08x);\n",
                           unsigned(t.rd), pc, size, sign ? "true" : "false", pc);
            if (!sink.leave_cond.empty()) {
                out += fmt("        if (%s) {\n", sink.leave_cond.c_str());
                out += arm_function_store(fmt("0x%08xu", fall), "psr");
                out += "            return 1;\n        }\n";
            }
            out += "    }\n";
            if (conditional) out += "    }\n";
            out += fmt("    goto L_%08x;\n", fall);
            continue;
        }
        return {};
    }
    return out;
}

inline std::string emit_thumb_function_body(const ArmFunctionPlan& plan, const ArmFunctionSink& sink) {
    std::string out = fmt("    goto L_%08x;\n", plan.entry);
    for (size_t index = 0; index < plan.addresses.size(); ++index) {
        const uint32_t pc = plan.addresses[index], word = plan.words[index];
        const uint32_t fall = pc + 2;
        const Armv4tThumb t = armv4t_thumb((uint16_t)word);
        out += fmt("L_%08x: ;\n", pc);
        if (sink.enter) out += sink.enter(pc);
        if (!sink.count_stmt.empty()) out += "    " + sink.count_stmt + "\n";
        std::string ret;
        if (t.op == T4_BX && t.rm == 14) {
            ret = fmt("        uint32_t target_%08x = r[14];\n"
                      "        uint32_t out_psr_%08x = (psr & ~A4_T) | ((target_%08x & 1u) ? A4_T : 0u);\n"
                      "        uint32_t out_pc_%08x = target_%08x & ((out_psr_%08x & A4_T) ? ~1u : ~3u);\n",
                      pc, pc, pc, pc, pc, pc);
            ret += arm_function_store(fmt("out_pc_%08x", pc), fmt("out_psr_%08x", pc));
            ret += "        return 0;\n";
        } else if (t.op == T4_MOV_HI && t.rd == 15 && t.rm == 14) {
            ret = fmt("        uint32_t target_%08x = r[14];\n"
                      "        uint32_t out_pc_%08x = target_%08x & ((psr & A4_T) ? ~1u : ~3u);\n",
                      pc, pc, pc);
            ret += arm_function_store(fmt("out_pc_%08x", pc), "psr");
            ret += "        return 0;\n";
        } else if (t.op == T4_POP && (t.list & 0x8000)) {
            unsigned count = 0;
            for (unsigned r = 0; r < 16; ++r) if (t.list & (1u << r)) ++count;
            out += fmt("    {\n        uint32_t sp_%08x = r[13];\n        uint32_t target_%08x = 0;\n", pc, pc);
            unsigned i = 0;
            for (unsigned r = 0; r < 16; ++r) {
                if (!(t.list & (1u << r))) continue;
                out += fmt("        uint32_t val_%08x_%u = 0;\n        if (!(%s)) {\n",
                           pc, r, sink.access(fmt("sp_%08x + %uu", pc, 4 * i), 4, false,
                                              fmt("val_%08x_%u", pc, r)).c_str());
                out += arm_function_store(fmt("0x%08xu", pc), "psr");
                out += sink.trap(pc);
                out += "        }\n";
                if (r == 15) out += fmt("        target_%08x = val_%08x_15;\n", pc, pc);
                else out += fmt("        r[%u] = val_%08x_%u;\n", r, pc, r);
                ++i;
            }
            out += fmt("        r[13] = sp_%08x + %uu;\n", pc, 4 * count);
            out += fmt("        uint32_t out_pc_%08x = target_%08x & ((psr & A4_T) ? ~1u : ~3u);\n", pc, pc);
            out += arm_function_store(fmt("out_pc_%08x", pc), "psr");
            out += "        return 0;\n    }\n";
            continue;
        }
        if (!ret.empty()) {
            out += "    {\n" + ret + "    }\n";
            continue;
        }
        if (t.op == T4_PUSH || t.op == T4_POP) {
            const bool push = t.op == T4_PUSH;
            unsigned count = 0;
            for (unsigned r = 0; r < 16; ++r) if (t.list & (1u << r)) ++count;
            out += "    {\n";
            if (push) out += fmt("        uint32_t base_%08x = r[13] - %uu;\n", pc, 4 * count);
            else out += fmt("        uint32_t base_%08x = r[13];\n", pc);
            unsigned i = 0;
            for (unsigned r = 0; r < 16; ++r) {
                if (!(t.list & (1u << r))) continue;
                if (push) {
                    out += fmt("        if (!(%s)) {\n",
                               sink.access(fmt("base_%08x + %uu", pc, 4 * i), 4, true,
                                           fmt("r[%u]", r == 14 ? 14 : r)).c_str());
                    out += arm_function_store(fmt("0x%08xu", pc), "psr");
                    out += sink.trap(pc);
                    out += "        }\n";
                } else {
                    out += fmt("        uint32_t val_%08x_%u = 0;\n        if (!(%s)) {\n",
                               pc, r, sink.access(fmt("base_%08x + %uu", pc, 4 * i), 4, false,
                                                  fmt("val_%08x_%u", pc, r)).c_str());
                    out += arm_function_store(fmt("0x%08xu", pc), "psr");
                    out += sink.trap(pc);
                    out += "        }\n";
                    out += fmt("        r[%u] = val_%08x_%u;\n", r, pc, r);
                }
                ++i;
            }
            out += push ? fmt("        r[13] = base_%08x;\n", pc)
                        : fmt("        r[13] = base_%08x + %uu;\n", pc, 4 * count);
            if (!sink.leave_cond.empty()) {
                out += fmt("        if (%s) {\n", sink.leave_cond.c_str());
                out += arm_function_store(fmt("0x%08xu", fall), "psr");
                out += "            return 1;\n        }\n";
            }
            out += "    }\n";
            out += fmt("    goto L_%08x;\n", fall);
            continue;
        }
        if (t.op == T4_LDM || t.op == T4_STM) {
            const bool load = t.op == T4_LDM;
            const unsigned count = static_cast<unsigned>(__builtin_popcount(t.list));
            const std::string base = fmt("r[%u]", unsigned(t.rn));
            out += fmt("    {\n        uint32_t base_%08x = %s;\n", pc, base.c_str());
            out += fmt("        uint32_t addr_%08x = base_%08x;\n", pc, pc);
            unsigned idx = 0;
            bool base_loaded = false;
            for (unsigned r = 0; r < 8; ++r) {
                if (!(t.list & (1u << r))) continue;
                if (load) {
                    out += fmt("        uint32_t val_%08x_%u = 0;\n", pc, r);
                    out += fmt("        if (!(%s)) {\n",
                               sink.access(fmt("addr_%08x + %uu", pc, 4 * idx), 4, false,
                                           fmt("val_%08x_%u", pc, r)).c_str());
                    out += arm_function_store(fmt("0x%08xu", pc), "psr");
                    out += sink.trap(pc);
                    out += "        }\n";
                    out += fmt("        r[%u] = val_%08x_%u;\n", r, pc, r);
                    if (r == unsigned(t.rn)) base_loaded = true;
                } else {
                    out += fmt("        if (!(%s)) {\n",
                               sink.access(fmt("addr_%08x + %uu", pc, 4 * idx), 4, true,
                                           fmt("r[%u]", r)).c_str());
                    out += arm_function_store(fmt("0x%08xu", pc), "psr");
                    out += sink.trap(pc);
                    out += "        }\n";
                }
                ++idx;
            }
            if (!(load && base_loaded))
                out += fmt("        r[%u] = base_%08x + %uu;\n", unsigned(t.rn), pc, 4 * count);
            if (!sink.leave_cond.empty()) {
                out += fmt("        if (%s) {\n", sink.leave_cond.c_str());
                out += arm_function_store(fmt("0x%08xu", fall), "psr");
                out += "            return 1;\n        }\n";
            }
            out += "    }\n";
            out += fmt("    goto L_%08x;\n", fall);
            continue;
        }
        if (t.op == T4_BRANCH) {
            const uint32_t target = pc + 4 + (uint32_t)t.imm;
            const bool back = target <= pc && sink.backedge;
            const std::string edge = back ? sink.backedge(pc, target) : "";
            if (t.cond == 14) {
                if (back) out += edge;
                out += fmt("    goto L_%08x;\n", target);
            } else {
                out += fmt("    if (armv4t_pass(%u, psr)) {\n", unsigned(t.cond));
                if (back) out += edge;
                out += fmt("        goto L_%08x;\n    }\n    goto L_%08x;\n", target, fall);
            }
            continue;
        }
        if (t.op == T4_BL_HIGH) {
            out += fmt("    r[14] = 0x%08xu;\n", pc + 4 + (uint32_t)t.imm);
            out += fmt("    goto L_%08x;\n", fall);
            continue;
        }
        if (t.op == T4_BL_LOW) {
            uint32_t high_imm = 0;
            bool has_high = false;
            if (index > 0 && plan.addresses[index - 1] == pc - 2) {
                const Armv4tThumb high = armv4t_thumb((uint16_t)plan.words[index - 1]);
                if (high.op == T4_BL_HIGH) { high_imm = (uint32_t)high.imm; has_high = true; }
            }
            if (!has_high) return {};
            const uint32_t expected_lr = pc + 2 + high_imm;
            const uint32_t target = (expected_lr + (uint32_t)t.imm) & ~1u;
            out += "    {\n";
            out += fmt("        uint32_t lr_%08x = r[14];\n        uint32_t target_%08x = (lr_%08x + 0x%xu) & ~1u;\n",
                       pc, pc, pc, (uint32_t)t.imm);
            out += fmt("        if (lr_%08x == 0x%08xu) {\n", pc, expected_lr);
            if (sink.call) out += sink.call(pc, target, fall, true);
            else if (sink.leave_to)
                out += sink.leave_to(fmt("0x%08xu", fall | 1u), fmt("target_%08x", pc));
            out += "        } else {\n";
            out += sink.leave_to(fmt("0x%08xu", fall | 1u), fmt("target_%08x", pc));
            out += "        }\n    }\n";
            out += fmt("    goto L_%08x;\n", fall);
            continue;
        }
        if (t.op == T4_MUL) {
            Armv4tArm op;
            op = {};
            op.cond = 14;
            op.op = A4_MOV;
            op.rd = t.rd;
            op.rn = A4_NONE;
            op.rm = t.rn;
            op.rs = t.rm;
            op.flags = 1;
            // Thumb MUL computes rn * rm with the ordinary MOV flags model.
            out += fmt("    {\n        uint32_t prod_%08x = r[%u] * r[%u];\n", pc, unsigned(t.rn), unsigned(t.rm));
            out += fmt("        Armv4tResult v_%08x = armv4t_alu(A4_MOV, 0u, (Armv4tShift){prod_%08x, psr & A4_C}, psr);\n",
                       pc, pc);
            out += fmt("        r[%u] = v_%08x.value;\n        psr = (psr & ~A4_NZCV) | v_%08x.nzcv;\n    }\n",
                       unsigned(t.rd), pc, pc);
            out += fmt("    goto L_%08x;\n", fall);
            continue;
        }
        if (t.op == T4_ADDRESS || t.op == T4_ADJUST_SP) {
            const std::string base = t.rn == 15 ? fmt("0x%08xu", (pc + 4) & ~3u) : fmt("r[%u]", unsigned(t.rn));
            out += fmt("    r[%u] = %s + 0x%xu;\n", unsigned(t.rd), base.c_str(), uint32_t(t.imm));
            out += fmt("    goto L_%08x;\n", fall);
            continue;
        }
        if (t.op == T4_LDR || t.op == T4_STR || t.op == T4_LDRB || t.op == T4_STRB ||
            t.op == T4_LDRH || t.op == T4_STRH || t.op == T4_LDRSB || t.op == T4_LDRSH) {
            const bool store = t.op == T4_STR || t.op == T4_STRB || t.op == T4_STRH;
            const bool sign = t.op == T4_LDRSB || t.op == T4_LDRSH;
            const unsigned size = (t.op == T4_LDR || t.op == T4_STR) ? 4 :
                                  (t.op == T4_LDRH || t.op == T4_STRH || t.op == T4_LDRSB || t.op == T4_LDRSH) ? 2 : 1;
            const std::string base = t.rn == 15 ? fmt("0x%08xu", (pc + 4) & ~3u) : fmt("r[%u]", unsigned(t.rn));
            const std::string offset = t.rm == T4_NONE ? fmt("0x%xu", (uint32_t)t.imm) : fmt("r[%u]", unsigned(t.rm));
            out += "    {\n";
            out += fmt("        uint32_t addr_%08x = %s + %s;\n", pc, base.c_str(), offset.c_str());
            out += fmt("        uint32_t val_%08x = %s;\n", pc, store ? fmt("r[%u]", unsigned(t.rd)).c_str() : "0u");
            out += fmt("        if (!(%s)) {\n",
                       sink.access(fmt("addr_%08x", pc), size, store, fmt("val_%08x", pc)).c_str());
            out += arm_function_store(fmt("0x%08xu", pc), "psr");
            out += sink.trap(pc);
            out += "        }\n";
            if (!store)
                out += fmt("        r[%u] = armv4t_load_value(val_%08x, %u, %s, addr_%08x);\n",
                           unsigned(t.rd), pc, size, sign ? "true" : "false", pc);
            if (!sink.leave_cond.empty()) {
                out += fmt("        if (%s) {\n", sink.leave_cond.c_str());
                out += arm_function_store(fmt("0x%08xu", fall), "psr");
                out += "            return 1;\n        }\n";
            }
            out += "    }\n";
            out += fmt("    goto L_%08x;\n", fall);
            continue;
        }
        Armv4tArm op;
        if (!thumb_decode_alu(t, op) || op.rd == 15) return {};
        LocalAlu local;
        local.reg_base = "r";
        local.psr_base = "psr";
        out += local.emit(op, pc);
        if (op.rd < 15) out += fmt("    r[%u] = v_%08x.value;\n", unsigned(op.rd), pc);
        if (op.flags) out += fmt("    psr = (psr & ~A4_NZCV) | v_%08x.nzcv;\n", pc);
        out += fmt("    goto L_%08x;\n", fall);
    }
    return out;
}

} // namespace m0boy::armv4t
