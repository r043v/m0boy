/**
 * @file gba_aot.cpp
 * @brief GBA static recompiler: instruction timing and dispatch around the shared ARMv4T emitter.
 */
#include "m0boy/gba_aot.h"
#include "../cpu/armv4t/patterns.h"
#include "../cpu/armv4t/regions.h"
#include "../cpu/armv4t/functions.h"

#include <iterator>
#include <set>

namespace fs = std::filesystem;

namespace m0boy {
namespace {

using namespace armv4t;

// Memories holding code: the cartridge, then those the map gives the instructions
// of, checked when they run: the two RAMs and the BIOS image of the user, if any.
struct Memory { const char* name; uint32_t base, size; };
const Memory kHeld[] = {{"iwram", 0x03000000, 0x8000}, {"ewram", 0x02000000, 0x40000}, {"bios", 0, 0x4000}};
constexpr int FUNC_RETURN = 0, FUNC_LEAVE = 1, FUNC_CHANGED = 2, FUNC_EXCEPTION = 3;
constexpr uint32_t ROM = 0x08000000;
constexpr uint32_t BIOS = 0;
constexpr uint32_t MULTIBOOT = 0x02000000;

const Memory* held_by(uint32_t address) {
    for (const auto& m : kHeld)
        if (address - m.base < m.size) return &m;
    return nullptr;
}

using Variants = std::map<uint32_t, std::set<uint32_t>>;

bool load(const std::string& map_path, const std::string& image_path, Instructions code[2], Variants variants[2],
          std::vector<uint8_t>& rom, size_t& rom_size, std::string& error) {
    CodeMap map;
    if (!map.read(map_path, error)) return false;
    std::ifstream file(image_path, std::ios::binary);
    if (!file) { error = "cannot read " + image_path; return false; }
    rom.assign((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const std::vector<uint8_t>& image = rom;
    if (map.has_image && map.image_size != image.size()) {
        error = image_path + " is not the image described by " + map_path;
        return false;
    }
    rom_size = image.size();
    const auto word_at = [&](uint32_t offset, uint32_t width) {
        uint32_t word = 0;
        for (uint32_t i = 0; i < width; ++i) word |= uint32_t(image[offset + i]) << (8 * i);
        return word;
    };
    for (const auto& s : map.sections) {
        const uint32_t width = kWidth[s.mode];
        const uint32_t start = (map.base + static_cast<uint32_t>(s.offset) + width - 1) & ~(width - 1);
        const uint32_t end = map.base + static_cast<uint32_t>(s.offset + s.length);
        for (uint32_t at = start; at + width <= end; at += width) {
            if (held_by(at)) {
                // The image does not hold it: the map has to, except for a multiboot image.
                if (s.length == width && !s.word.empty()) {
                    const auto word = static_cast<uint32_t>(std::stoul(s.word, nullptr, 16));
                    auto [it, first] = code[s.mode].emplace(at, word);
                    if (!first && it->second != word) {
                        variants[s.mode][at].insert(it->second);
                        variants[s.mode][at].insert(word);
                    }
                } else if (map.base == MULTIBOOT && at - MULTIBOOT + width <= image.size())
                    code[s.mode][at] = word_at(at - MULTIBOOT, width);
            } else if (at >= ROM && uint64_t(at - ROM) + width <= image.size()) {
                code[s.mode][at] = word_at(at - ROM, width);
            }
        }
    }
    return true;
}

// How one instruction ends, and the internal cycles it adds.
struct Shape {
    unsigned condition = 14;
    uint32_t opcode = 0;       // without its condition
    std::string internal;      // C expression evaluated before the body
    bool fixed = false;        // branch to `target`
    bool link = false;
    bool dynamic = false;      // always leaves for the address in r15
    bool generic = false;      // unpredictable forms run in the common step
    uint32_t target = 0;
};

Shape shape(int mode, uint32_t pc, uint32_t opcode) {
    Shape s;
    s.opcode = opcode;
    if (mode == THUMB) {
        const auto t = armv4t_thumb(static_cast<uint16_t>(opcode));
        const bool block = t.op == T4_LDM || t.op == T4_POP;
        if (t.op == T4_BRANCH) {
            s.condition = t.cond;
            s.fixed = direct_target(mode, pc, opcode, s.target);
        }
        s.dynamic = t.op == T4_BL_LOW || t.op == T4_BX || t.op == T4_SWI || t.op == T4_INVALID ||
                    ((t.op == T4_ADD_HI || t.op == T4_MOV_HI) && t.rd == 15) ||
                    (block && (!t.list || t.list & 0x8000));
        if (t.op == T4_MUL) s.internal = fmt("gba_multiply_cycles(cpu->r[%u], 1)", unsigned(t.rd));
        else if ((t.op >= T4_LSL_REG && t.op <= T4_ASR_REG) || t.op == T4_ROR || block ||
                 (t.op >= T4_LDRSB && t.op <= T4_LDRSH)) s.internal = "1";
        return s;
    }
    const auto t = armv4t_arm(opcode);
    s.condition = t.cond;
    if (t.cond != 15) s.opcode = (opcode & 0x0fffffff) | 0xe0000000;
    if (t.op <= A4_MVN) {
        s.dynamic = t.rd == 15;
        if (t.rs != A4_NONE) s.internal = "1";
        return s;
    }
    switch (t.op) {
    case A4_B: case A4_BL:
        s.link = t.op == A4_BL;
        s.fixed = direct_target(mode, pc, opcode, s.target);
        break;
    case A4_SWI: case A4_BX: s.dynamic = true; break;
    case A4_MRS: case A4_MSR: case A4_STR: case A4_STRB: case A4_STRH: case A4_STM: break;
    case A4_MUL: case A4_MLA: case A4_UMULL: case A4_UMLAL: case A4_SMULL: case A4_SMLAL:
        s.generic = t.rd == 15 || t.rn == 15;
        s.internal = fmt("gba_multiply_cycles(cpu->r[%u], %d) + %u", unsigned(t.rs),
                         t.op != A4_UMULL && t.op != A4_UMLAL,
                         unsigned(t.op >= A4_UMULL) + (t.op == A4_MLA || t.op == A4_UMLAL || t.op == A4_SMLAL));
        break;
    case A4_SWP: case A4_SWPB:
        s.generic = t.rd == 15;
        s.internal = "1";
        break;
    case A4_LDR: case A4_LDRB: case A4_LDRH: case A4_LDRSB: case A4_LDRSH:
        s.dynamic = t.rd == 15;
        s.internal = "1";
        break;
    case A4_LDM:
        s.dynamic = !t.list || t.list & 0x8000;
        s.internal = "1";
        break;
    default: s.generic = true; break;   // exceptions
    }
    return s;
}

bool thumb_local(uint32_t word, Armv4tArm& op) {
    if (LocalAlu::decode(true, word, op)) return true;
    const auto t = armv4t_thumb(static_cast<uint16_t>(word));
    op = {};
    op.cond = 14;
    op.rd = t.rd;
    op.rs = A4_NONE;
    op.flags = 1;
    if (t.op >= T4_LSL && t.op <= T4_ASR) {
        op.op = A4_MOV;
        op.rn = A4_NONE;
        op.rm = t.rn;
        op.shift = t.op - T4_LSL;
        op.amount = t.imm;
        return true;
    }
    op.rn = t.rn;
    op.rm = t.rm;
    switch (t.op) {
    case T4_AND: op.op = A4_AND; break;
    case T4_ORR: op.op = A4_ORR; break;
    case T4_EOR: op.op = A4_EOR; break;
    case T4_BIC: op.op = A4_BIC; break;
    case T4_MVN: op.op = A4_MVN; break;
    case T4_NEG: op.op = A4_SUB; break; // absent Rn supplies zero
    case T4_ADC: op.op = A4_ADC; break;
    case T4_SBC: op.op = A4_SBC; break;
    case T4_TST: op.op = A4_TST; op.rd = A4_NONE; break;
    case T4_CMP_REG: op.op = A4_CMP; op.rd = A4_NONE; break;
    case T4_CMN: op.op = A4_CMN; op.rd = A4_NONE; break;
    case T4_ADD_HI: case T4_MOV_HI: case T4_CMP_HI:
        if (t.rd == 15 || t.rm == 15) return false;
        op.op = t.op == T4_ADD_HI ? A4_ADD : t.op == T4_MOV_HI ? A4_MOV : A4_CMP;
        op.flags = t.op == T4_CMP_HI;
        if (op.flags) op.rd = A4_NONE;
        break;
    case T4_ADJUST_SP: case T4_ADDRESS:
        if (t.rn != 13) return false;
        op.op = A4_ADD;
        op.imm = uint32_t(t.imm);
        op.flags = 0;
        break;
    default: return false;
    }
    return true;
}

// A stable halfword read followed by register expressions and a back edge.
// Commit only taken iterations. The exit and event-crossing iteration keep
// their individual fetches, including a possible IRQ in the middle.
std::string thumb_poll(WaitReport& waits, const Instructions& code, uint32_t pc, bool port) {
    const auto load = armv4t_thumb(static_cast<uint16_t>(code.at(pc)));
    if (load.op != T4_LDRH || load.rm != T4_NONE || load.rd == load.rn) return {};
    PollInputs inputs;
    inputs.load(pc, load.rn, load.rd, 2);
    LocalAlu local;
    local.regs[load.rd] = "sample";
    std::string body;
    for (unsigned n = 2; n <= 16; ++n) {
        const auto at = pc + 2 * (n - 1);
        if (!code.count(at) || ((at + 4) >> 24) != (pc >> 24)) break;
        const auto word = code.at(at);
        const auto t = armv4t_thumb(static_cast<uint16_t>(word));
        if (t.op == T4_BRANCH) {
            if (n < 3 || at + 4 + uint32_t(t.imm) != pc || t.cond >= 14) break;
            inputs.branch(at, pc);
            const bool stable = inputs.invariant();
            waits.sites[{THUMB, at}] = stable ? "stable" : "iterated";
            if (port) {
                if (stable) {
                    // No per-lap fetch or counter arithmetic: a stable wait
                    // advances to the next device event, then falls through to
                    // execute the poll once normally.
                    std::string out = fmt(R"(        {
            uint32_t sample;
            if (!(g->attention && gba_wanted(g)) && gba_port_sample(g, cpu->r[%u] + %uu, 2, &sample)) {
)", unsigned(load.rn), unsigned(load.imm));
                    out += body;
                    out += fmt("            if (armv4t_pass(%u, %s)) { gba_port_wait(g); steps += %u; }\n        }\n        }\n",
                               unsigned(t.cond), local.status().c_str(), n);
                    return out;
                }
                // Iterated poll: execute the loop in C without fetch timing;
                // the safety valve yields to the next event after 4096 laps.
                const uint32_t next = at + 2;
                std::string out = "        {\n            uint32_t sample;\n";
                out += fmt(R"(            for (unsigned port_laps = 0; ; ++port_laps) {
                if ((g->attention && gba_wanted(g)) || !gba_port_sample(g, cpu->r[%u] + %uu, 2, &sample)) break;
)", unsigned(load.rn), unsigned(load.imm));
                out += body;
                out += fmt("                bool repeat = armv4t_pass(%u, %s);\n", unsigned(t.cond), local.status().c_str());
                out += local.spill(next);
                out += fmt(R"(                steps += %u;
                if (!repeat) goto jumped;
                if (++port_laps >= 4096u) {
                    cpu->r[15] = 0x%08xu;
                    gba_port_wait(g);
                    goto leave;
                }
                cpu->r[15] = 0x%08xu;
                gba_port_backedge(g, 0x%08xu);
                if (g->attention && gba_wanted(g)) { cpu->r[15] = 0x%08xu; goto leave; }
            }
            cpu->r[15] = 0x%08xu;
        }
)", n, pc, pc, pc, pc, pc);
                return out;
            }
            auto out = fmt(R"(        {
            uint32_t sample;
            unsigned cost = gba_poll_cost(g, 0x%08xu, cpu->r[%u] + %uu, %u, &sample);
)", pc, unsigned(load.rn), unsigned(load.imm), n);
            if (!stable) out += R"(#ifdef M0_ARM_PORT_CLOCK
            // The sample and fetch cost are stable until the event. Keep the
            // register dependency between laps and charge only taken branches.
            unsigned trips = 0;
            unsigned limit = cost && (int32_t)(g->now + cost - g->next) < 0
                ? (g->next - g->now - 1u) / cost : 0u;
            for (; trips < limit; ++trips) {
#else
)";
            out += "            while (cost && (int32_t)(g->now + cost - g->next) < 0) {\n";
            if (!stable) out += "#endif\n";
            out += body + fmt("            if (!armv4t_pass(%u, %s)) break;\n", unsigned(t.cond), local.status().c_str());
            out += local.spill(pc);
            if (!stable) out += R"(#ifdef M0_ARM_PORT_CLOCK
            }
            if (trips) {
                g->now += cost * trips;
#else
                unsigned trips = 1u;
                g->now += cost;
#endif
)";
            const char* advance = stable ? R"(
#ifdef M0_ARM_EVENT_WAIT
            // Preserve the fetch phase of the iteration that crosses the event.
            g->now = g->next - 1u - (g->next - 1u - g->now) % cost;
            unsigned trips = 1u;
#else
            unsigned trips = (g->next - g->now - 1u) / cost;
            g->now += cost * trips;
#endif
)" : "";
            return out + fmt(R"(            g->last_fetch = 0x%08xu;
            g->next_fetch = 0x%08xu;
%s
            g->prefetch_at = g->now;
            steps += %u * trips;
            }
        }
)", at, pc, advance, n);
        }
        Armv4tArm op;
        if (!thumb_local(word, op) || op.rd == load.rn) break;
        inputs.observe(at, op);
        body += local.emit(op, at);
    }
    return {};
}

// ARM halfword/word/byte poll loop in the true-port clock: an invariant wait
// advances to the next event; an iterated loop runs in C with a safety valve.
std::string arm_poll(WaitReport& waits, const Instructions& code, uint32_t pc, bool port) {
    const auto load = armv4t_arm(code.at(pc));
    unsigned width;
    if (load.op == A4_LDRH) width = 2;
    else if (load.op == A4_LDR) width = 4;
    else if (load.op == A4_LDRB) width = 1;
    else return {};
    if (!port || !load.pre || !load.up || load.writeback || load.user || load.rm != A4_NONE ||
        load.rn >= 15 || load.rd >= 15 || load.rd == load.rn)
        return {};
    const uint32_t address = load.imm;
    PollInputs inputs;
    inputs.load(pc, load.rn, load.rd, width);
    LocalAlu local;
    local.regs[load.rd] = "sample";
    std::string body;
    for (unsigned n = 2; n <= 16; ++n) {
        const auto at = pc + 4 * (n - 1);
        if (!code.count(at) || ((at + 8) >> 24) != (pc >> 24)) break;
        const auto word = code.at(at);
        const auto t = armv4t_arm(word);
        if (t.op == A4_B) {
            if (n < 3 || t.cond >= 14 || at + 8 + t.imm != pc) break;
            inputs.branch(at, pc);
            const bool stable = inputs.invariant();
            waits.sites[{ARM, at}] = stable ? "stable" : "iterated";
            std::string out;
            if (stable) {
                out = fmt(R"(        {
            uint32_t sample;
            if (!(g->attention && gba_wanted(g)) && gba_port_sample(g, cpu->r[%u] + %uu, %u, &sample)) {
)", unsigned(load.rn), address, width);
                out += body;
                out += fmt("            if (armv4t_pass(%u, %s)) { gba_port_wait(g); steps += %u; }\n        }\n        }\n",
                           unsigned(t.cond), local.status().c_str(), n);
                return out;
            }
            const uint32_t next = at + 4;
            out = "        {\n            uint32_t sample;\n";
            out += fmt(R"(            for (unsigned port_laps = 0; ; ++port_laps) {
                if ((g->attention && gba_wanted(g)) || !gba_port_sample(g, cpu->r[%u] + %uu, %u, &sample)) break;
)", unsigned(load.rn), address, width);
            out += body;
            out += fmt("                bool repeat = armv4t_pass(%u, %s);\n", unsigned(t.cond), local.status().c_str());
            out += local.spill(next);
            out += fmt(R"(                steps += %u;
                if (!repeat) goto jumped;
                if (++port_laps >= 4096u) {
                    cpu->r[15] = 0x%08xu;
                    gba_port_wait(g);
                    goto leave;
                }
                cpu->r[15] = 0x%08xu;
                gba_port_backedge(g, 0x%08xu);
                if (g->attention && gba_wanted(g)) { cpu->r[15] = 0x%08xu; goto leave; }
            }
            cpu->r[15] = 0x%08xu;
        }
)", n, pc, pc, pc, pc, pc);
            return out;
        }
        Armv4tArm op;
        if (!LocalAlu::decode(false, word, op) || op.rd == load.rn) break;
        inputs.observe(at, op);
        body += local.emit(op, at);
    }
    return {};
}

struct FixedMemory {
    bool active = false;
    bool load = false, sign = false;
    unsigned size = 0, rd = 0;
    int base_reg = -1, offset_reg = -1;
    uint32_t address = 0, base_value = 0, offset_value = 0;
};

bool rom_word(const std::vector<uint8_t>& rom, uint32_t address, uint32_t& value) {
    if (address < ROM || address - ROM > rom.size() || rom.size() - (address - ROM) < 4) return false;
    const uint32_t offset = address - ROM;
    value = uint32_t(rom[offset]) | uint32_t(rom[offset + 1]) << 8 |
            uint32_t(rom[offset + 2]) << 16 | uint32_t(rom[offset + 3]) << 24;
    return true;
}

FixedMemory fixed_memory(int mode, uint32_t pc, uint32_t word, const Constants& c,
                         const std::vector<uint8_t>& rom) {
    FixedMemory f;
    uint32_t base = 0, offset = 0;
    bool have_base = false, have_offset = false;
    if (mode == ARM) {
        const Armv4tArm t = armv4t_arm(word);
        f.load = t.op == A4_LDR || t.op == A4_LDRB || t.op == A4_LDRH || t.op == A4_LDRSB || t.op == A4_LDRSH;
        const bool store = t.op == A4_STR || t.op == A4_STRB || t.op == A4_STRH;
        if ((!f.load && !store) || t.rd >= 15 || !t.pre || t.writeback || t.user) return f;
        f.size = (t.op == A4_LDR || t.op == A4_STR) ? 4 :
                 (t.op == A4_LDRH || t.op == A4_STRH || t.op == A4_LDRSH) ? 2 : 1;
        f.sign = t.op == A4_LDRSB || t.op == A4_LDRSH;
        f.rd = t.rd;
        if (t.rn == 15) { base = pc + 8; have_base = true; }
        else if (c.get(t.rn, base)) { have_base = true; f.base_reg = t.rn; }
        if (have_base) {
            if (t.rm == A4_NONE) { offset = t.imm; have_offset = true; }
            else if (t.rs == A4_NONE && t.shift != A4_RRX) {
                uint32_t rm = 0;
                if (t.rm == 15) { rm = pc + 8; have_offset = true; }
                else if (c.get(t.rm, rm)) { have_offset = true; f.offset_reg = t.rm; }
                if (have_offset) offset = armv4t_shift(rm, t.shift, t.amount, 0).value;
            }
        }
        if (!have_base || !have_offset) return f;
        f.address = t.up ? base + offset : base - offset;
        f.base_value = base;
        f.offset_value = offset;
    } else {
        const Armv4tThumb t = armv4t_thumb((uint16_t)word);
        f.load = t.op == T4_LDR || t.op == T4_LDRB || t.op == T4_LDRH || t.op == T4_LDRSB || t.op == T4_LDRSH;
        const bool store = t.op == T4_STR || t.op == T4_STRB || t.op == T4_STRH;
        if ((!f.load && !store) || t.rd >= 15) return f;
        f.size = (t.op == T4_LDR || t.op == T4_STR) ? 4 :
                 (t.op == T4_LDRH || t.op == T4_STRH || t.op == T4_LDRSH) ? 2 : 1;
        f.sign = t.op == T4_LDRSB || t.op == T4_LDRSH;
        f.rd = t.rd;
        if (t.rn == 15) { base = (pc + 4) & ~3u; have_base = true; }
        else if (c.get(t.rn, base)) { have_base = true; f.base_reg = t.rn; }
        if (have_base) {
            if (t.rm == T4_NONE) { offset = (uint32_t)t.imm; have_offset = true; }
            else if (t.rm == 15) { offset = pc + 4; have_offset = true; }
            else if (c.get(t.rm, offset)) { have_offset = true; f.offset_reg = t.rm; }
        }
        if (!have_base || !have_offset) return f;
        f.address = base + offset;
        f.base_value = base;
        f.offset_value = offset;
    }
    if (f.address & (f.size - 1u)) return f;
    const unsigned region = f.address >> 24;
    if (region < 2 || region > 7) return f;
    f.active = true;
    return f;
}

std::string gba_function_guard(const ArmFunctionPlan& plan, unsigned width) {
    std::string checks;
    for (size_t i = 0; i < plan.addresses.size(); ++i) {
        const Memory* m = held_by(plan.addresses[i]);
        if (!m) {
            const uint32_t pc = plan.addresses[i];
            if (pc < ROM || pc >= 0x0e000000u) return {};
            continue;
        }
        if (!checks.empty()) checks += " && ";
        const std::string load = fmt("gba_load(g->%s + 0x%x, %u) == 0x%xu", m->name,
                                     plan.addresses[i] - m->base, width, plan.words[i]);
        checks += m->base == 0 ? fmt("(g->bios && %s)", load.c_str()) : load;
    }
    return checks.empty() ? "1" : checks;
}

std::string gba_function_definition(const ArmFunctionPlan& plan, const std::string& guard, int mode,
                                    const std::map<uint32_t, ArmFunctionPlan>& functions,
                                    const std::map<uint32_t, ArmFunctionPlan>& thumb_functions) {
    if (guard.empty()) return {};
    std::string out = fmt("int m0_gba_func_%s_%08x(GbaBus *g, unsigned *steps)\n{\n", kMode[mode], plan.entry);
    out += "    Armv4tState *cpu = &g->cpu;\n";
    const char* expected_t = mode == ARM ? "(cpu->cpsr & A4_T)" : "!(cpu->cpsr & A4_T)";
    out += fmt("    if (%s || !(%s) || (g->attention && gba_wanted(g))) return %d;\n",
               expected_t, guard.c_str(), FUNC_CHANGED);
    out += "#ifdef GBA_TRACE\n    if (g->trace) return 2;\n#endif\n";
    out += "    uint32_t r[16];\n";
    for (unsigned i = 0; i < 15; ++i) out += fmt("    r[%u] = cpu->r[%u];\n", i, i);
    out += "    r[15] = 0;\n    uint32_t psr = cpu->cpsr;\n";
    ArmFunctionSink sink;
    sink.count_stmt = "++*steps;";
    sink.leave_cond = "g->attention && gba_wanted(g)";
    sink.access = [](const std::string& address, unsigned size, bool write, const std::string& value) {
        return fmt("gba_fixed_access(g, %s, %u, %s, &%s)", address.c_str(), size,
                   write ? "A4_WRITE" : "0", value.c_str());
    };
    sink.trap = [](uint32_t) { return "            return M0_GBA_FUNC_EXCEPTION;\n"; };
    sink.backedge = [](uint32_t pc, uint32_t target) {
        return fmt("        gba_port_backedge(g, 0x%08xu);\n"
                   "        if (g->attention && gba_wanted(g)) {\n", pc) +
               arm_function_store(fmt("0x%08xu", target), "psr") + "            return 1;\n        }\n";
    };
    sink.leave_to = [](const std::string& lr_expr, const std::string& pc_expr) {
        return fmt("            r[14] = %s;\n", lr_expr.c_str()) +
               arm_function_store(pc_expr, "psr") + "            return 1;\n";
    };
    sink.call = [&](uint32_t pc, uint32_t target, uint32_t return_pc, bool thumb_target) -> std::string {
        (void)pc;
        const auto& table = thumb_target ? thumb_functions : functions;
        const auto found = table.find(target);
        const uint32_t lr_value = thumb_target ? (return_pc | 1u) : return_pc;
        const char* want_t = thumb_target ? "(cpu->cpsr & A4_T)" : "!(cpu->cpsr & A4_T)";
        std::string code = "        {\n";
        code += fmt("            r[14] = 0x%08xu;\n", lr_value);
        code += arm_function_store(fmt("0x%08xu", target), "psr");
        if (found == table.end()) {
            code += "            return 1;\n        }\n";
            return code;
        }
        code += fmt("            int fr = m0_gba_func_%s_%08x(g, steps);\n", kMode[thumb_target ? THUMB : ARM], target);
        code += fmt("            if (fr == %d && cpu->r[15] == 0x%08xu && %s) {\n", FUNC_RETURN,
                    thumb_target ? return_pc : return_pc, want_t);
        code += arm_function_load();
        code += "            } else if (fr == " + std::to_string(FUNC_CHANGED) + ") {\n";
        code += fmt("                r[14] = 0x%08xu;\n", lr_value);
        code += arm_function_store(fmt("0x%08xu", target), "psr");
        code += "                return 1;\n            } else {\n                return fr;\n            }\n        }\n";
        return code;
    };
    out += mode == ARM ? emit_arm_function_body(plan, sink) : emit_thumb_function_body(plan, sink);
    out += fmt("    return %d;\n}\n\n", FUNC_CHANGED);
    return out;
}

std::string generate_part(WaitReport& waits, const Instructions code[2], const Variants variants[2], const PageList& pages,
                          const std::vector<uint8_t>& rom, bool port,
                          const std::map<uint32_t, ArmFunctionPlan>& functions,
                          const std::map<uint32_t, ArmFunctionPlan>& thumb_functions,
                          const std::string& prototypes) {
    std::string handlers[2], out;
    std::set<uint32_t> done[2];
    for (const auto& [key, addresses] : pages) {
        const int mode = key.second;
        const unsigned width = kWidth[mode];
        const uint32_t start = key.first * PAGE;
        const auto inside = [&](uint32_t pc) { return std::binary_search(addresses.begin(), addresses.end(), pc); };
        std::set<uint32_t> labels;
        std::map<uint32_t, uint32_t> calls;   // target of each Thumb BL pair
        for (uint32_t pc : addresses) {
            uint32_t target;
            const uint32_t word = code[mode].at(pc);
            if (direct_target(mode, pc, word, target) && inside(target)) labels.insert(target);
            if (mode == THUMB && inside(pc - 2)) {
                const auto high = armv4t_thumb(static_cast<uint16_t>(code[mode].at(pc - 2)));
                const auto low = armv4t_thumb(static_cast<uint16_t>(word));
                if (high.op == T4_BL_HIGH && low.op == T4_BL_LOW) {
                    target = (pc + 2 + uint32_t(high.imm) + uint32_t(low.imm)) & ~1u;
                    if (inside(target)) { calls[pc] = target; labels.insert(target); }
                }
            }
        }
        out += fmt("\nunsigned region_%s_%08x(GbaBus *g)\n{\n    Armv4tState *cpu = &g->cpu;\n"
                   "    unsigned steps = 0, result = AOT_AGAIN;\n    g->fetch_size = %u;\nentry:\n"
                   "    switch (cpu->r[15]) {\n", kMode[mode], start, width);
        const auto go = [&](uint32_t pc) {
            return labels.count(pc) ? fmt("goto at_%08x;", pc) : fmt("GO(0x%08xu)", pc);
        };
        uint32_t resume = 0, fetched = 0;
        Constants constants;
        for (uint32_t pc : addresses) {
            if (pc == addresses.front()) constants.clear();
            out += fmt("    case 0x%08xu:\n", pc);
            if (labels.count(pc)) out += fmt("    at_%08x:\n", pc);
            // Emit register-only expressions together. Each original
            // entry stays reachable for IRQ boundaries and indirect jumps.
            if (mode == THUMB && pc >= ROM && pc < 0x0e000000) out += thumb_poll(waits, code[mode], pc, port);
            if (mode == ARM && port && pc >= ROM && pc < 0x0e000000) out += arm_poll(waits, code[mode], pc, port);
            if (!port && pc >= ROM && pc < 0x0e000000 && pc >= resume) {
                LocalAlu local;
                std::string body;
                uint32_t end = pc;
                while (end - pc < 32 && inside(end) && ((end + 2 * width) >> 24) == (pc >> 24)) {
                    if (end != pc && !((end + 2 * width) & 0x1ffff)) break;
                    const auto word = code[mode].at(end);
                    Armv4tArm op;
                    if (mode == THUMB) {
                        if (!thumb_local(word, op)) break;
                    } else if (!LocalAlu::decode(false, word, op) || op.rs != A4_NONE) break;
                    body += local.emit(op, end);
                    end += width;
                }
                const unsigned count = (end - pc) / width;
                // Also pay for the terminal load, store or branch. Only its
                // fetch moves: its body still runs at the original cycle.
                const bool tail = count && inside(end) &&
                    ((end + 2 * width) >> 24) == (pc >> 24) && ((end + 2 * width) & 0x1ffff);
                if (inside(end) && count + tail >= 2) {
                    resume = end + (tail ? width : 0);
                    if (tail) fetched = end;
                    else labels.insert(end);
                    out += fmt("        if (gba_rom_run(g, 0x%08xu, %u, %u)) {\n", pc, width, count + tail) + body +
                           local.spill(end) + fmt("            steps += %u; goto %s_%08x;\n        }\n",
                                                  count + tail, tail ? "fetched" : "at", end);
                }
            }
            out += fmt("        BEGIN(0x%08xu, %u)\n", pc, width);
            if (pc && pc == fetched) out += fmt("    fetched_%08x:\n", pc);
            const auto emit = [&](uint32_t word) {
                const Shape s = shape(mode, pc, word);
                if (pc < 0x4000 && !s.generic) out += "        LATCH()\n";
                if (s.generic) {
                    out += fmt("        EXACT(0x%08xu, %u)\n", pc, width);
                    return;
                }
                const bool conditional = s.condition != 14;
                out += conditional ? fmt("        if (armv4t_pass(%u, cpu->cpsr)) {\n", s.condition) : "        {\n";
                if (s.fixed) {
                    const auto found = s.link && mode == ARM ? functions.find(s.target) : functions.end();
                    if (port && found != functions.end()) {
                        out += fmt("            cpu->r[14] = 0x%08xu;\n", pc + 4);
                        out += fmt("            {\n                int fr = m0_gba_func_arm_%08x(g, &steps);\n", s.target);
                        out += fmt("                if (fr == %d && cpu->r[15] == 0x%08xu && !(cpu->cpsr & A4_T)) {\n",
                                   FUNC_RETURN, pc + 4);
                        if (inside(pc + width)) out += "                    /* fall through */\n";
                        else out += fmt("                    GO(0x%08xu)\n", pc + width);
                        out += fmt("                } else if (fr == %d) {\n", FUNC_CHANGED);
                        out += fmt("                    cpu->r[14] = 0x%08xu;\n", pc + 4);
                        out += fmt("                    GO(0x%08xu)\n", s.target);
                        out += "                } else {\n                    goto jumped;\n                }\n            }\n";
                    } else {
                        if (s.link) out += fmt("            cpu->r[14] = 0x%08xu;\n", pc + 4);
                        if (port) {
                            if (s.target <= pc) out += fmt("            gba_port_backedge(g, 0x%08xu);\n", pc);
                            out += "            " + go(s.target) + "\n";
                        } else {
                            out += fmt("            gba_refill_at(g, 0x%08xu, %u);\n            ", s.target, width) + go(s.target) + "\n";
                        }
                    }
                } else {
                    uint32_t thumb_call_target = 0;
                    bool thumb_direct = false;
                    if (port && mode == THUMB) {
                        const Armv4tThumb low = armv4t_thumb(static_cast<uint16_t>(word));
                        if (low.op == T4_BL_LOW && code[THUMB].count(pc - 2)) {
                            const Armv4tThumb high = armv4t_thumb(static_cast<uint16_t>(code[THUMB].at(pc - 2)));
                            if (high.op == T4_BL_HIGH) {
                                const uint32_t target = (pc + 2 + uint32_t(high.imm) + uint32_t(low.imm)) & ~1u;
                                if (thumb_functions.count(target)) {
                                    thumb_direct = true;
                                    thumb_call_target = target;
                                }
                            }
                        }
                    }
                    if (thumb_direct) {
                        out += fmt("            cpu->r[14] = 0x%08xu;\n", (pc + 2) | 1u);
                        out += fmt("            {\n                int fr = m0_gba_func_thumb_%08x(g, &steps);\n", thumb_call_target);
                        out += fmt("                if (fr == %d && cpu->r[15] == 0x%08xu && (cpu->cpsr & A4_T)) {\n",
                                   FUNC_RETURN, pc + 2);
                        if (inside(pc + width)) out += "                    /* fall through */\n";
                        else out += fmt("                    GO(0x%08xu)\n", pc + width);
                        out += fmt("                } else if (fr == %d) {\n", FUNC_CHANGED);
                        out += fmt("                    cpu->r[14] = 0x%08xu;\n", (pc + 2) | 1u);
                        out += fmt("                    GO(0x%08xu)\n", thumb_call_target);
                        out += "                } else {\n                    goto jumped;\n                }\n            }\n";
                    } else {
                    if (done[mode].insert(s.opcode).second)
                        handlers[mode] += fmt("static inline Armv4tExit %s_%x(Armv4tState *cpu, uint32_t pc)\n{\n",
                                              kMode[mode], s.opcode) +
                                          handler(mode == THUMB, s.opcode, "gba_", "A4_NEXT") + "}\n";
                    const bool computed = s.internal.size() > 1;
                    const FixedMemory fixed = port ? fixed_memory(mode, pc, word, constants, rom) : FixedMemory{};
                    if (fixed.active) {
                        std::string guard;
                        if (fixed.base_reg >= 0)
                            guard = fmt("cpu->r[%u] == 0x%xu", unsigned(fixed.base_reg), fixed.base_value);
                        if (fixed.offset_reg >= 0) {
                            if (!guard.empty()) guard += " && ";
                            guard += fmt("cpu->r[%u] == 0x%xu", unsigned(fixed.offset_reg), fixed.offset_value);
                        }
                        if (guard.empty()) guard = "1";
                        out += fmt("            if (%s) {\n", guard.c_str());
                        if (fixed.load) {
                            out += "                uint32_t value = 0;\n";
                            out += fmt("                gba_fixed_access(g, 0x%08xu, %u, 0, &value);\n", fixed.address, fixed.size);
                            out += fmt("                cpu->r[%u] = armv4t_load_value(value, %u, %s, 0x%08xu);\n",
                                       fixed.rd, fixed.size, fixed.sign ? "true" : "false", fixed.address);
                        } else {
                            out += fmt("                uint32_t value = cpu->r[%u];\n", fixed.rd);
                            out += fmt("                gba_fixed_access(g, 0x%08xu, %u, A4_WRITE, &value);\n", fixed.address, fixed.size);
                        }
                        if (!port && !s.internal.empty()) out += fmt("                gba_idle(g, 0x%08xu, %s);\n", pc, computed ? "internal" : "1");
                        out += "            } else {\n";
                    }
                    if (computed && !port) out += "            unsigned internal = " + s.internal + ";\n";
                    out += fmt("            %s_%x(cpu, 0x%08xu);\n", kMode[mode], s.opcode, pc);
                    if (!port && !s.internal.empty())
                        out += fmt("            gba_idle(g, 0x%08xu, %s);\n", pc, computed ? "internal" : "1");
                    if (fixed.active) out += "            }\n";
                    if (s.dynamic) {
                        out += "            gba_refill(g);\n";
                        if (const auto call = calls.find(pc); call != calls.end())
                            out += fmt("            if (cpu->r[15] == 0x%08xu) ", call->second) + go(call->second) + "\n";
                        out += "            goto jumped;\n";
                    }
                    }
                }
                out += "        }\n";
                if (!inside(pc + width) && (conditional || !(s.fixed || s.dynamic)))
                    out += fmt("        GO(0x%08xu)\n", pc + width);
            };
            const uint32_t word = code[mode].at(pc);
            if (const Memory* m = held_by(pc)) {
                const auto versions = variants[mode].find(pc);
                if (versions != variants[mode].end()) {
                    // Fetch once, then select the compiled encoding actually in memory.
                    out += fmt("        switch (gba_load(g->%s + 0x%x, %u)) {\n", m->name, pc - m->base, width);
                    for (uint32_t version : versions->second) {
                        out += fmt("        case 0x%xu:\n", version);
                        emit(version);
                        out += "            break;\n";
                    }
                    out += fmt("        default: EXACT(0x%08xu, %u)\n        }\n", pc, width);
                    continue;
                }
                out += fmt("        CHECK(0x%08xu, %u, 0x%xu, g->%s + 0x%x)\n", pc, width, word, m->name, pc - m->base);
            }
            emit(word);
            if (variants[mode].find(pc) != variants[mode].end()) constants.clear();
            else if (mode == THUMB) track_thumb(constants, pc, word, [&](uint32_t at, unsigned width, uint32_t& v) {
                return width == 4 && rom_word(rom, at, v);
            });
            else track_arm(constants, pc, word, [&](uint32_t at, unsigned width, uint32_t& v) {
                return width == 4 && rom_word(rom, at, v);
            });
        }
        out += fmt("    default: result = AOT_MISS; goto out;\n    }\njumped:\n"
                   "    if (cpu->r[15] - 0x%08xu < 0x%xu && %s(cpu->cpsr & A4_T)) goto entry;\n    goto out;\n"
                   "leave:\n    result = AOT_LEAVE;\nout:\n    g->next_fetch = cpu->r[15];\n"
                   "    g->steps += steps;\n    gba_aot_steps += steps;\n    return result;\n}\n",
                   start, PAGE, mode == ARM ? "!" : "");
    }
    return "/* Generated by m0recomp: do not edit. */\n#include \"gba_aot_code.h\"\n\n" +
           prototypes + handlers[ARM] + handlers[THUMB] + out;
}

const char* const kMAIN = R"GBATPL(
uint64_t gba_aot_steps;
GbaCode *gba_aot_missed;

void gba_aot_changed(GbaBus *g, uint32_t pc, unsigned size)
{
    if (gba_aot_missed) gba_code_add(gba_aot_missed, g);
    gba_fetched(g, pc, size);
}

/* GBA_EXIT_STATS: where the translated code hands back to the dispatcher. */
#ifdef GBA_EXIT_STATS
#include <stdlib.h>
#define EXITS (1u << 20)
static struct { uint32_t pc; uint64_t count; } exits[EXITS];
static uint64_t exit_kind[3], exit_total;

static void exit_count(uint32_t pc, unsigned result)
{
    uint32_t i = (pc * 2654435761u) >> 12;
    exit_kind[result == AOT_AGAIN ? 0 : result == AOT_MISS ? 2 : 1]++;
    exit_total++;
    for (unsigned n = 0; n < 64; n++, i = (i + 1) & (EXITS - 1)) {
        if (!exits[i].count) exits[i].pc = pc;
        if (exits[i].pc == pc) { exits[i].count++; return; }
    }
}

static int exit_order(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)((const char *)a + 8), y = *(const uint64_t *)((const char *)b + 8);
    return x < y ? 1 : x > y ? -1 : 0;
}

static void exit_report(FILE *out)
{
    qsort(exits, EXITS, sizeof exits[0], exit_order);
    fprintf(out, "exits=%llu again=%llu leave=%llu miss=%llu\n", (unsigned long long)exit_total,
            (unsigned long long)exit_kind[0], (unsigned long long)exit_kind[1], (unsigned long long)exit_kind[2]);
    for (unsigned i = 0; i < 32 && exits[i].count; i++)
        fprintf(out, "exit %08x %llu\n", exits[i].pc, (unsigned long long)exits[i].count);
}
#else
#define exit_count(pc, result) ((void)0)
#define exit_report(out) ((void)0)
#endif

void gba_aot_run(GbaBus *g)
{
    Armv4tState *cpu = &g->cpu;
    unsigned result;
    if (cpu->r[15] != g->next_fetch) g->sequential = 0;
    do {
        GbaRegion region = find(g, cpu->r[15], (cpu->cpsr & A4_T) != 0);
        result = region ? region(g) : AOT_MISS;
        exit_count(cpu->r[15], result);
    } while (result == AOT_AGAIN);
    if (gba_aot_missed && result == AOT_MISS) gba_code_add(gba_aot_missed, g);
}

void gba_aot_report(FILE *out, const GbaBus *g)
{
    uint64_t rest = g->steps - gba_aot_steps;
    fprintf(out, "recompiled=%llu interpreted=%llu (%.4f %%)\n", (unsigned long long)gba_aot_steps,
            (unsigned long long)rest, g->steps ? 100.0 * (double)rest / (double)g->steps : 0.0);
    exit_report(out);
}
)GBATPL";

} // namespace

bool gba_recompile(const std::string& map_path, const std::string& image_path, const std::string& output,
                   GbaAotStats& stats, std::string& error, const GbaAotOptions& options) {
    Instructions code[2];
    Variants variants[2];
    std::vector<uint8_t> rom;
    size_t rom_size = 0;
    stats = {};
    if (!load(map_path, image_path, code, variants, rom, rom_size, error)) return false;
    WaitReport waits;
    Owners owner;
    const auto parts = split_regions(code, owner);
    std::map<uint32_t, ArmFunctionPlan> functions, thumb_functions;
    std::string definitions;
    if (options.port) {
        for (const auto& [pc, word] : code[ARM]) {
            const Armv4tArm t = armv4t_arm(word);
            if (t.op != A4_BL) continue;
            uint32_t target = 0;
            if (!direct_target(ARM, pc, word, target) || functions.count(target) ||
                !code[ARM].count(target))
                continue;
            ArmFunctionPlan plan;
            if (!analyze_arm_function(code[ARM], target, plan)) continue;
            functions.emplace(target, std::move(plan));
        }
        for (const auto& [pc, word] : code[THUMB]) {
            const Armv4tThumb high = armv4t_thumb(static_cast<uint16_t>(word));
            if (high.op != T4_BL_HIGH) continue;
            auto low_it = code[THUMB].find(pc + 2);
            if (low_it == code[THUMB].end()) continue;
            const Armv4tThumb low = armv4t_thumb(static_cast<uint16_t>(low_it->second));
            if (low.op != T4_BL_LOW) continue;
            const uint32_t target = (pc + 4 + uint32_t(high.imm) + uint32_t(low.imm)) & ~1u;
            if (thumb_functions.count(target) || !code[THUMB].count(target)) continue;
            ArmFunctionPlan plan;
            if (!analyze_thumb_function(code[THUMB], target, plan)) continue;
            thumb_functions.emplace(target, std::move(plan));
        }
    }
    std::string prototypes;
    for (const auto& [entry, plan] : functions) {
        (void)plan;
        prototypes += fmt("int m0_gba_func_arm_%08x(GbaBus *, unsigned *);\n", entry);
    }
    for (const auto& [entry, plan] : thumb_functions) {
        (void)plan;
        prototypes += fmt("int m0_gba_func_thumb_%08x(GbaBus *, unsigned *);\n", entry);
    }
    if (options.port) {
        for (const auto& [entry, plan] : functions) {
            const std::string guard = gba_function_guard(plan, 4);
            const std::string definition = gba_function_definition(plan, guard, ARM, functions, thumb_functions);
            if (!definition.empty()) definitions += definition;
        }
        for (const auto& [entry, plan] : thumb_functions) {
            const std::string guard = gba_function_guard(plan, 2);
            const std::string definition = gba_function_definition(plan, guard, THUMB, functions, thumb_functions);
            if (!definition.empty()) definitions += definition;
        }
    }
    const fs::path path(output);
    remove_parts(path);
    const auto write = [&](const fs::path& name, const std::string& text) {
        std::ofstream out(name, std::ios::binary);
        out << text;
        out.close();
        if (!out) error = "cannot write " + name.string();
        return bool(out);
    };
    std::string text = "/* Generated by m0recomp: do not edit. */\n#include \"gba_aot_code.h\"\n#include \"gba_aot.h\"\n\n" +
                       prototypes + definitions;
    for (size_t i = 0; i < parts.size(); ++i) {
        const auto name = path.parent_path() / (path.stem().string() + fmt(".part%03zu.c", i));
        if (!write(name, generate_part(waits, code, variants, parts[i], rom, options.port, functions, thumb_functions, prototypes))) return false;
        for (const auto& item : parts[i])
            text += fmt("unsigned region_%s_%08x(GbaBus *);\n", kMode[item.first.second], item.first.first * PAGE);
    }
    std::string find = "\nstatic GbaRegion find(const GbaBus *g, uint32_t pc, unsigned thumb)\n{\n    (void)g;\n";
    for (const Memory& m : {Memory{"rom", ROM, static_cast<uint32_t>(rom_size)}, kHeld[0], kHeld[1], kHeld[2]}) {
        std::string rows[2];
        uint32_t pages = 0;
        for (const auto& [key, to] : owner) {
            const uint32_t at = key.first * PAGE - m.base;
            if (key.first * PAGE < m.base || at >= m.size) continue;
            rows[key.second] += fmt("        [0x%x] = region_%s_%08x,\n", at / PAGE, kMode[to.second], to.first * PAGE);
            pages = std::max(pages, at / PAGE + 1);
        }
        if (!pages) continue;
        text += fmt("\nstatic const GbaRegion %s_pages[2][0x%x] = {\n    {\n", m.name, pages) + rows[ARM] + "    }, {\n" + rows[THUMB] + "    }\n};\n";
        find += fmt("    if (%spc - 0x%08xu < 0x%xu) return %s_pages[thumb][(pc - 0x%08xu) / %u];\n", m.base == BIOS ? "g->bios && " : "", m.base, pages * PAGE, m.name, m.base, PAGE);
    }
    text += find + "    return NULL;\n}\n" + kMAIN;
    text += waits.render(code);
    if (!write(path, text)) return false;
    stats.arm = static_cast<unsigned>(code[ARM].size());
    stats.thumb = static_cast<unsigned>(code[THUMB].size());
    for (const auto& instructions : code)
        for (const auto& item : instructions) {
            const Memory* m = held_by(item.first);
            if (m) ++(m->base == BIOS ? stats.bios : stats.ram);
        }
    stats.parts = static_cast<unsigned>(parts.size());
    return true;
}

} // namespace m0boy
