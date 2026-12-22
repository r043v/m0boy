#pragma once
#include <algorithm>
#include <cstdint>
#include <ostream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace saturn_blocks {

// Only single-cycle register operations without memory or IRQ effects.
inline std::string statement(unsigned op) {
    const auto reg = [](unsigned i) { return "r[" + std::to_string(i & 15) + "]"; };
    const auto a = reg(op >> 8), b = reg(op >> 4);
    const auto imm = std::to_string((op & 255) ^ 128) + "u - 128u";
    if (op == 9) return "/* nop */";
    if (op >> 12 == 14) return a + " = " + imm + ";";
    if (op >> 12 == 7) return a + " += " + imm + ";";
    switch (op & 0xf00f) {
    case 0x600d: return a + " = " + b + " & 65535u;";
    case 0x6003: return a + " = " + b + ";";
    case 0x300c: return a + " += " + b + ";";
    case 0x3008: return a + " -= " + b + ";";
    case 0x3000: return "set_t(c, " + a + " == " + b + ");";
    case 0x2008: return "set_t(c, !(" + a + " & " + b + "));";
    case 0x2009: return a + " &= " + b + ";";
    case 0x200a: return a + " ^= " + b + ";";
    case 0x200b: return a + " |= " + b + ";";
    }
    switch (op & 0xf0ff) {
    case 0x4010: return "set_t(c, --" + a + " == 0);";
    case 0x4000: return "set_t(c, " + a + " >> 31); " + a + " <<= 1;";
    case 0x4008: return a + " <<= 2;";
    case 0x4018: return a + " <<= 8;";
    case 0x4028: return a + " <<= 16;";
    }
    return {};
}

inline void emit(std::ostream& out, std::vector<std::string>& rows, unsigned limit = 0) {
    if (rows.empty()) return;
    uint64_t minimum = 1;
    if (!limit) {
        std::sort(rows.rbegin(), rows.rend());
        minimum = std::max(10000ul, std::stoul(rows.front().substr(0, 8), nullptr, 16) / 16);
    }
    // Rank only supported traces. Source bytes approximate code size;
    // a hot unsupported loop should never raise the admission threshold.
    struct Candidate {
        uint32_t pc;
        uint64_t steps;
        std::string source;
    };
    std::vector<Candidate> candidates;
    for (const auto& row : rows) {
        const uint64_t hits = std::stoul(row.substr(0, 8), nullptr, 16);
        if (hits < minimum) continue;
        std::ostringstream code;
        const uint32_t pc = std::stoul(row.substr(8, 8), nullptr, 16);
        if ((pc & 1) || (pc & 0xfffff) > 0xffff0 || pc - 0x060006a2u <= 0x18au) continue;
        const auto bytes = row.substr(16);
        // A timer poll resumes after MOV.B. Trace TST / BT back / DT /
        // BT forward (untaken). The forward BT makes wait_loop reject
        // the head. Link the exact FTCSR read when its operands are stable.
        if ((std::stoul(bytes.substr(0, 4), nullptr, 16) & 0xf0ff) == 0x4010 &&
            bytes.substr(4, 4) == "8902" && bytes.substr(12, 4) == "2018" &&
            bytes.substr(16, 4) == "89fa") {
            unsigned counter = std::stoul(bytes.substr(1, 1), nullptr, 16);
            code << "case " << pc + 6 << "u:\n"
                << "    TRACE_ADD(candidates, 1); TRACE_ADD(potential, 4);\n"
                << "    if (max_steps < 4) { TRACE_ADD(budget, 1); break; }\n"
                << "    if (!trace_ready(s, defer, 3 + SH2_COND_TAKE, &wait)) break;\n"
                << "    if ((r[0] & r[1]) || r["
                << counter << "] == 1) { TRACE_ADD(operands, 1); break; }\n"
                << "    if (memcmp(work_ram(s, pc) - 6, \"";
            for (unsigned j = 0; j < 10; ++j) code << "\\x" << bytes.substr(2*j, 2);
            code << "\", 10)) { TRACE_ADD(changed, 1); break; }\n";
            if (bytes.substr(8, 4) == "6020" && counter > 2)
                code << "    if (max_steps >= 5 && r[2] == 0xfffffe11u && !s->in_dmac && !bus_uncached_read && !s->block_sample) {\n"
                    << "        *done += trace_poll(s, max_steps, from, " << counter << ", wait); return 1;\n    }\n";
            code << "    if (s->code_seen) s->code_seen[0x2018] = s->code_seen[0x89fa] = "
                << "s->code_seen[0x" << bytes.substr(0, 4) << "] = s->code_seen[0x8902] = 1;\n"
                << "    --r[" << counter << "]; set_t(c, 0);\n"
                << "    n = 4; cost = 3 + SH2_COND_TAKE; next_pc = pc - 2;\n    break;\n";
            candidates.push_back({pc + 6, 4 * hits, code.str()});
            continue;
        }
        std::ostringstream body;
        unsigned n = 0;
        for (; n < 8; ++n) {
            auto line = statement(std::stoul(bytes.substr(4*n, 4), nullptr, 16));
            if (line.empty()) break;
            body << "    " << line << "\n";
        }
        if (n < 3) continue;
        code << "case 0x" << row.substr(8, 8) << "u:\n"
            << "    TRACE_ADD(candidates, 1); TRACE_ADD(potential, " << n << ");\n"
            << "    if (max_steps < " << n << ") { TRACE_ADD(budget, 1); break; }\n"
            << "    if (!trace_ready(s, defer, " << n << ", &wait)) break;\n"
            << "    if (memcmp(work_ram(s, pc), \"";
        for (unsigned j = 0; j < 2*n; ++j) code << "\\x" << bytes.substr(2*j, 2);
        code << "\", " << 2*n << ")) { TRACE_ADD(changed, 1); break; }\n    if (s->code_seen) ";
        std::set<std::string> seen;
        for (unsigned j = 0; j < n; ++j) {
            const auto word = bytes.substr(4*j, 4);
            if (seen.insert(word).second) code << "s->code_seen[0x" << word << "] = ";
        }
        code << "1;\n" << body.str()
            << "    cost = n = " << n << "; next_pc = pc + 2*n;\n    break;\n";
        candidates.push_back({pc, n * hits, code.str()});
    }
    if (limit) std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        const auto lhs = a.steps * b.source.size(), rhs = b.steps * a.source.size();
        if (lhs != rhs) return lhs > rhs;
        if (a.steps != b.steps) return a.steps > b.steps;
        return a.source < b.source;
    });
    std::set<uint32_t> emitted;
    for (const auto& candidate : candidates) {
        if (emitted.size() >= (limit ? limit : 32)) break;
        if (emitted.insert(candidate.pc).second) out << candidate.source;
    }
}
}
