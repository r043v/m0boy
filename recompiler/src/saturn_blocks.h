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

inline void emit(std::ostream& out, std::vector<std::string>& rows) {
    std::sort(rows.rbegin(), rows.rend()); // fixed-width, hit count first
    std::set<unsigned> emitted;
    if (rows.empty()) return;
    const auto minimum = std::max(10000ul, std::stoul(rows.front().substr(0, 8), nullptr, 16) / 16);
    for (const auto& row : rows) {
        if (std::stoul(row.substr(0, 8), nullptr, 16) < minimum) break;
        const uint32_t pc = std::stoul(row.substr(8, 8), nullptr, 16);
        if ((pc & 1) || (pc & 0xfffff) > 0xffff0 || pc - 0x060006a2u <= 0x18au) continue;
        const auto bytes = row.substr(16);
        // A timer poll resumes after MOV.B. Trace TST / BT back / DT /
        // BT forward (untaken). The forward BT makes wait_loop reject
        // the head. Link the exact FTCSR read when its operands are stable.
        if ((std::stoul(bytes.substr(0, 4), nullptr, 16) & 0xf0ff) == 0x4010 &&
            bytes.substr(4, 4) == "8902" && bytes.substr(12, 4) == "2018" &&
            bytes.substr(16, 4) == "89fa" && emitted.insert(pc + 6).second) {
            unsigned counter = std::stoul(bytes.substr(1, 1), nullptr, 16);
            out << "case " << pc + 6 << "u:\n"
                << "    if (max_steps < 4 || !trace_ready(s, defer, 3 + SH2_COND_TAKE, &wait) || (r[0] & r[1]) || r["
                << counter << "] == 1 || memcmp(work_ram(s, pc) - 6, \"";
            for (unsigned j = 0; j < 10; ++j) out << "\\x" << bytes.substr(2*j, 2);
            out << "\", 10)) break;\n";
            if (bytes.substr(8, 4) == "6020" && counter > 2)
                out << "    if (max_steps >= 5 && r[2] == 0xfffffe11u && !s->in_dmac && !bus_uncached_read && !s->block_sample) {\n"
                    << "        *done += trace_poll(s, max_steps, from, " << counter << ", wait); return;\n    }\n";
            out << "    if (s->code_seen) s->code_seen[0x2018] = s->code_seen[0x89fa] = "
                << "s->code_seen[0x" << bytes.substr(0, 4) << "] = s->code_seen[0x8902] = 1;\n"
                << "    --r[" << counter << "]; set_t(c, 0);\n"
                << "    n = 4; cost = 3 + SH2_COND_TAKE; next_pc = pc - 2;\n    break;\n";
            if (emitted.size() == 32) break;
        }
        std::ostringstream body;
        unsigned n = 0;
        for (; n < 8; ++n) {
            auto line = statement(std::stoul(bytes.substr(4*n, 4), nullptr, 16));
            if (line.empty()) break;
            body << "    " << line << "\n";
        }
        if (n < 3 || !emitted.insert(pc).second) continue;
        out << "case 0x" << row.substr(8, 8) << "u:\n"
            << "    if (max_steps < " << n << " || !trace_ready(s, defer, " << n << ", &wait) || memcmp(work_ram(s, pc), \"";
        for (unsigned j = 0; j < 2*n; ++j) out << "\\x" << bytes.substr(2*j, 2);
        out << "\", " << 2*n << ")) break;\n    if (s->code_seen) ";
        std::set<std::string> seen;
        for (unsigned j = 0; j < n; ++j) {
            const auto word = bytes.substr(4*j, 4);
            if (seen.insert(word).second) out << "s->code_seen[0x" << word << "] = ";
        }
        out << "1;\n" << body.str()
            << "    cost = n = " << n << "; next_pc = pc + 2*n;\n    break;\n";
        if (emitted.size() == 32) break;
    }
}
}
