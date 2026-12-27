#pragma once
#include <algorithm>
#include <cstdint>
#include <iomanip>
#include <istream>
#include <map>
#include <ostream>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>
#include "m0boy/deepeel_cov.h"

extern "C" {
#include "saturn.h"
}

namespace saturn_code {

/* A Saturn profile is deepeel's common coverage v1.  Each instruction row
 * carries its logical PC in @, its 16 live bytes in two ~ tokens (big-endian
 * halves), and hits in the usual field.  A sound 68000 row has the sound bit;
 * an entry-only line has kEntered and no code tokens. */
struct Row {
    uint64_t hits = 0;
    uint32_t pc = 0;
    uint8_t code[16] = {};
};

enum : unsigned { kSaturnSound = 0x40, kSaturnDsp = 0x80, kSaturnOpcode = 0x100 };
inline constexpr const char* header = "# deepeel saturn coverage v1";

inline bool code_tokens(const m0boy::deepeel::CovLine& line, uint8_t code[16]) {
    if (line.context.size() != 2) return false;
    for (unsigned i = 0; i < 8; i++) code[i] = (uint8_t)(line.context[0] >> (8u * (7u - i)));
    for (unsigned i = 0; i < 8; i++) code[8 + i] = (uint8_t)(line.context[1] >> (8u * (7u - i)));
    return true;
}

inline uint32_t line_pc(const m0boy::deepeel::CovLine& line) {
    return !line.cpu.empty() ? line.cpu[0] : line.at();
}

inline bool is_profile_header(const std::string& line) {
    std::string h = line;
    if (!h.empty() && h.back() == '\r') h.pop_back();
    return m0boy::deepeel::is_cov_header(h);
}

// The rows of a profile: 16 executed bytes and the logical PC.  Other v1
// lines of the same file (sound 68000, DSP programs, entries) are skipped.
inline std::vector<Row> read_rows(std::istream& in, std::string& error) {
    std::string line;
    std::vector<Row> rows;
    for (unsigned number = 1; std::getline(in, line);) {
        ++number;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (m0boy::deepeel::torn_cov_line(in, line) || line.empty() || line[0] == '#') continue;
        m0boy::deepeel::CovLine l;
        if (!m0boy::deepeel::parse_cov_line(line, l)) {
            error = "line " + std::to_string(number) + " is not deepeel coverage v1";
            return {};
        }
        if (l.flags & ((unsigned)m0boy::deepeel::kData | (unsigned)kSaturnDsp | (unsigned)kSaturnOpcode)) continue;
        if (l.context.empty()) {
            if (l.flags & m0boy::deepeel::kEntered) continue;
            error = "line " + std::to_string(number) + " has no instruction bytes";
            return {};
        }
        if (!(l.flags & m0boy::deepeel::kStart)) {
            error = "line " + std::to_string(number) + " has no instruction start mark";
            return {};
        }
        if (l.flags & kSaturnSound) continue;
        if (l.context.size() == 3) continue;   // the static analysis of the disc, for the port build (saturn_port.h)
        Row row;
        row.pc = line_pc(l);
        row.hits = l.hits;
        if (!code_tokens(l, row.code)) {
            error = "line " + std::to_string(number) + " has no 16 instruction bytes";
            return {};
        }
        rows.push_back(row);
    }
    if (in.bad()) { error = "read error"; return {}; }
    return rows;
}

// A whole profile: the common v1 header, then the rows.
inline std::vector<Row> parse(std::istream& in, std::string& error) {
    std::string line;
    if (!std::getline(in, line)) { error = "empty profile"; return {}; }
    if (!is_profile_header(line)) { error = std::string("the first line is not a deepeel Saturn coverage v1 header"); return {}; }
    return read_rows(in, error);
}

struct Stats {
    size_t runs = 0;          // the functions written
    size_t instructions = 0;  // the instructions they hold, delay slots included
    size_t entries = 0;       // the PCs a run can be entered at
};

namespace detail {

constexpr size_t max_run = 64;

struct Instruction {
    uint32_t pc;
    uint16_t op;
    bool slot;   // the delay slot of the previous instruction
};

// A run: consecutive covered instructions from `pc`, ending after its first control transfer.
struct Run {
    uint32_t pc;
    std::vector<Instruction> ins;
    uint64_t hits = 0;   // summed over its instructions
};

// The HLE services (chain() never chains them) and an odd address: never inside a run.
inline bool excluded(uint32_t pc) { return (pc & 1u) || pc - 0x060006b0u <= 0x17cu; }

inline unsigned opcode(const Row& row) { return row.code[0] << 8 | row.code[1]; }

// The runs of the profile in address order.  A run starts at a covered instruction that no earlier
// run holds; it goes on through sequential instructions and ends after a control transfer (with its
// delay slot, which must be a covered sequential instruction, otherwise the branch is left to the
// interpreter), before an invalid or halting opcode, at 64 instructions, at the HLE services.
inline std::vector<Run> build(const std::vector<Row>& rows) {
    std::map<uint32_t, Row> covered;
    for (const auto& row : rows) {
        const uint32_t a = saturn_bus_address(row.pc);
        if (excluded(row.pc) || (a - SATURN_WRAM_H >= SATURN_WRAM_SIZE && a - SATURN_WRAM_L >= SATURN_WRAM_SIZE)) continue;
        const auto [it, inserted] = covered.emplace(row.pc, row);
        if (!inserted) it->second.hits += row.hits;   // the same address in two rows
    }
    std::vector<Run> runs;
    std::set<uint32_t> held;   // instructions already in a run (its delay slots included)
    for (const auto& [pc, first] : covered) {
        if (held.count(pc)) continue;
        Run run;
        run.pc = pc;
        const Row* here = &first;
        for (;;) {
            const SaturnInsn insn = saturn_decode((uint16_t)opcode(*here));
            if (insn.delay) {
                const auto slot = covered.find(here->pc + 2);
                if (run.ins.size() + 2 > max_run || slot == covered.end() || excluded(slot->first) ||
                    saturn_decode((uint16_t)opcode(slot->second)).kind != SATURN_SEQ) break;
                run.ins.push_back({here->pc, (uint16_t)opcode(*here), false});
                run.ins.push_back({slot->first, (uint16_t)opcode(slot->second), true});
                run.hits += here->hits + slot->second.hits;
                break;
            }
            if (insn.kind == SATURN_INVALID || insn.kind == SATURN_HALT) break;
            run.ins.push_back({here->pc, (uint16_t)opcode(*here), false});
            run.hits += here->hits;
            if (insn.kind != SATURN_SEQ) break;   // BT, BF or TRAPA
            const auto next = covered.find(here->pc + 2);
            if (run.ins.size() >= max_run || next == covered.end() || excluded(next->first)) break;
            here = &next->second;
        }
        for (const auto& ins : run.ins) held.insert(ins.pc);
        if (!run.ins.empty()) runs.push_back(std::move(run));
    }
    return runs;
}

// The work RAM store of a sequential opcode: the address sequential() wrote, evaluated after the
// store (every register it reads is intact: a store changes no register), and its width.
inline bool store(unsigned op, std::string& address, unsigned& width) {
    const unsigned n = (op >> 8) & 15, m = (op >> 4) & 15, low = op & 15;
    const auto reg = [](unsigned index) { return "r[" + std::to_string(index) + "]"; };
    const auto num = [](unsigned value) { return std::to_string(value) + "u"; };
    switch (op >> 12) {
    case 0:
        if (low < 4 || low > 6) return false;
        address = reg(m) + " + " + reg(0);
        width = 1u << (low - 4);
        return true;
    case 1:
        address = reg(n) + " + 4u * " + num(low);
        width = 4;
        return true;
    case 2:
        if (low > 2 && (low < 4 || low > 6)) return false;
        address = reg(n);   // a pre-decrement store: Rn already holds the address
        width = 1u << (low & 3);
        return true;
    case 4:
        if (low != 2 && low != 3 && (op & 0xf0ff) != 0x401b) return false;
        address = reg(n);
        width = (op & 0xf0ff) == 0x401b ? 1 : 4;
        return true;
    case 8:
        if (n > 1) return false;
        address = reg(m) + " + (" + num(low) + " << " + num(n) + ")";
        width = 1u << n;
        return true;
    case 12:
        if (n <= 2) {
            address = "c->gbr + (" + num(op & 255) + " << " + num(n) + ")";
            width = 1u << n;
            return true;
        }
        if (n >= 13) {   // AND.B, XOR.B, OR.B to @(R0,GBR)
            address = "c->gbr + " + num(op & 255);
            width = 1;
            return true;
        }
        return false;
    }
    return false;
}

inline std::string hex(unsigned value, unsigned digits) {
    std::ostringstream out;
    out << "0x" << std::hex << std::setfill('0') << std::setw(digits) << value << "u";
    return out.str();
}

// A byte as a C escape: the guard strings are built from these, never a hex digit after an escape.
inline std::string escaped(unsigned byte) {
    std::ostringstream out;
    out << "\\x" << std::hex << std::setfill('0') << std::setw(2) << byte;
    return out.str();
}

// One instruction of a run as a macro call; the delay slot goes with its branch and gets no case.
inline void instruction(std::ostream& out, const Run& run, size_t at) {
    const Instruction& ins = run.ins[at];
    const unsigned op = ins.op, pc = ins.pc;
    const unsigned flags = saturn_op_flags(op);
    const unsigned ds = flags & 1, mul = flags & 10, xtra = (flags >> 4) & 7;
    const SaturnInsn insn = saturn_decode((uint16_t)op);
    const std::string p = hex(pc, 8), o = hex(op, 4);
    if (insn.kind == SATURN_SEQ) {
        out << (saturn_op_uses_bus(op) ? "GEN_SEQ_BUSY(" : "GEN_SEQ(") << p << ", " << o << ", " << ds << ", " << mul << ", " << xtra << "); ";
        std::string address;
        unsigned width;
        if (store(op, address, width))
            out << "GEN_STORED(" << address << ", " << width << "u, " << hex(pc + 2, 8) << ", " << hex(run.pc + 2u * run.ins.size(), 8) << "); ";
    } else if (insn.kind == SATURN_CONDITIONAL && !insn.delay) {   // BT/S and BF/S are conditional and delayed
        out << "GEN_COND(" << p << ", " << o << "); ";
    } else if (insn.kind == SATURN_TRAP) {
        out << "GEN_TRAPA(" << p << ", " << o << ", " << xtra << "); ";
    } else {
        const Instruction& slot = run.ins[at + 1];
        const std::string s = hex(slot.pc, 8) + ", " + hex(slot.op, 4);
        if (op == 0x002b) {
            out << "GEN_RTE(" << p << ", " << o << ", " << s << "); ";
            return;
        }
        // cond: BT/S or BF/S.  form: 0 BRA/BSR, 1 RTS, 2 JMP/JSR, 3 BRAF/BSRF.  pr: as the interpreter,
        // a call sets PR (BSR, JSR $400B, BSRF $0003).
        const unsigned cond = ((op >> 8) == 0x8d || (op >> 8) == 0x8f) ? 1 : 0;
        const unsigned form = op == 0x000b ? 1 : (op >> 12) == 10 || (op >> 12) == 11 ? 0 : (op >> 12) == 4 ? 2 : 3;
        out << "GEN_DELAYED(" << p << ", " << o << ", " << cond << ", " << form << ", " << (insn.kind == SATURN_CALL ? 1 : 0) << ", " << s
            << ", " << (saturn_op_uses_bus(slot.op) ? 1 : 0) << "); ";
    }
}

}  // namespace detail

// The runs of the profile: hot ones first (the sum of the hits of their instructions, then by address).
inline Stats stats(const std::vector<Row>& rows) {
    Stats out;
    std::vector<detail::Run> runs = detail::build(rows);
    for (const auto& run : runs) {
        out.instructions += run.ins.size();
        for (const auto& ins : run.ins) out.entries += !ins.slot;
    }
    out.runs = runs.size();
    return out;
}

namespace detail {

// A translation unit holds at most this many runs: sh2.c with all of them (13 MB of C) needs more memory than the
// compiler is given on the build machines.  Each part past the first compiles sh2.c again with SATURN_CODE_PART.
constexpr size_t runs_per_part = 150;

}  // namespace detail

// The translation units the recompiled code takes: 1 when the profile fits in one.
inline size_t parts(const std::vector<Row>& rows) { return (detail::build(rows).size() + detail::runs_per_part - 1) / detail::runs_per_part; }

// Writes the recompiled code of sh2.c (SATURN_CODE_HEADER): `#define SATURN_CODE_SPLIT n`, then one function per
// run (hot ones first), then the block table and the entry table blk_run dispatches through.  Nothing when the
// profile holds no run.  sh2.c is compiled once without SATURN_CODE_PART (every run when n is 1) and, when n > 1,
// once more per SATURN_CODE_PART = 1..n holding the runs of one part: every part brings the interpreter the runs
// call, so the program is linked with its duplicate definitions allowed, the first object's prevailing.
// The functions of a part are external, declared before their guard: the table names them all.
inline void emit(std::ostream& out, const std::vector<Row>& rows) {
    std::vector<detail::Run> runs = detail::build(rows);
    if (runs.empty()) return;
    std::vector<size_t> order(runs.size());
    for (size_t i = 0; i < order.size(); i++) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        if (runs[a].hits != runs[b].hits) return runs[a].hits > runs[b].hits;
        return runs[a].pc < runs[b].pc;
    });
    std::vector<size_t> number(runs.size());   // the function of each run
    for (size_t i = 0; i < order.size(); i++) number[order[i]] = i;

    const size_t split = (runs.size() + detail::runs_per_part - 1) / detail::runs_per_part;
    const char* signature = "(Saturn *s, uint32_t max_steps, uint32_t *np, uint32_t *from, int defer, unsigned entry)";
    out << "/* Written by m0recomp from a deepeel Saturn coverage v1 profile. */\n"
        << "#define SATURN_CODE_SPLIT " << split << "\n";
    for (size_t i = 0; i < runs.size(); i++) out << "extern unsigned code_" << i << signature << ";\n";
    for (size_t part = 0; part < split; part++) {
        const size_t end = std::min(runs.size(), (part + 1) * detail::runs_per_part);
        // SATURN_CODE_PART 0 holds every part: the differential bench's duplicated translation unit
        out << "#if defined(SATURN_CODE_PART) && (!SATURN_CODE_PART || SATURN_CODE_PART == " << part + 1 << ")\n";
        if (split == 1) out << "#elif !defined(SATURN_CODE_PART)\n";
        for (size_t i = part * detail::runs_per_part; i < end; i++) {
            const detail::Run& run = runs[order[i]];
            out << "unsigned code_" << i << signature << "\n{\n"
                << "    if (memcmp(work_ram(s, " << detail::hex(run.pc, 8) << ") + 2u * entry, (const unsigned char *)\"";
            for (const auto& ins : run.ins)
                out << detail::escaped(ins.op >> 8) << detail::escaped(ins.op & 255);
            out << "\" + 2u * entry, 2u * (" << run.ins.size() << "u - entry))) return 1;\n"
                << "    GEN_LOCALS;\n    switch (entry) {\n";
            for (size_t at = 0; at < run.ins.size(); at++) {
                if (run.ins[at].slot) continue;
                out << "    case " << at << ": { /* " << detail::hex(run.ins[at].pc, 8) << " "
                    << detail::hex(run.ins[at].op, 4) << " */ ";
                detail::instruction(out, run, at);
                out << "}\n";
            }
            out << "    }\n    GEN_END;\n}\n";
        }
        out << "#endif\n";
    }
    // the tables too: blk_run of every part reads them, an unreferenced static one is dropped
    out << "static const struct CodeBlock code_blocks[] = {\n";
    for (size_t i : order)
        out << "    { " << detail::hex(runs[i].pc, 8) << ", code_" << number[i] << " },\n";
    out << "};\n";
    std::vector<std::pair<uint32_t, uint16_t>> entries;
    for (size_t i = 0; i < runs.size(); i++)
        for (const auto& ins : runs[i].ins) if (!ins.slot) entries.push_back({ins.pc, (uint16_t)number[i]});
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    out << "static const struct { uint32_t pc; uint16_t block; } code_entries[] = {\n";
    for (size_t i = 0; i < entries.size(); i++) {
        if (i % 4 == 0) out << "   ";
        out << " { " << detail::hex(entries[i].first, 8) << ", " << entries[i].second << " },";
        if (i % 4 == 3 || i + 1 == entries.size()) out << "\n";
    }
    out << "};\n";
}

}  // namespace saturn_code
