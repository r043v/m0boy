#pragma once
// Chained Z80 code, for any platform whose code sits in a fixed ROM window at
// address 0.  One C function per 256-byte page; compiled instructions follow
// each other by goto until cpu->cycles reaches `stop`.  Ports, EI, HALT and
// RETN/RETI are left out: the platform runtime steps them one by one, so the
// interrupt state cannot change inside a chain.  Wait loops are recognised here
// and skipped at run time (z80_chain.h).
#include <cstdint>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <vector>
extern "C" {
#include "z80.h"
}

namespace m0boy::z80chain {

struct Rom {
    const uint8_t *bytes;
    size_t size;
};

inline uint8_t read(void *user, uint16_t address)
{
    const auto &rom = *static_cast<const Rom *>(user);
    return address < rom.size ? rom.bytes[address] : 0xff;
}

inline bool chainable(const z80_decoded_t &d)
{
    const unsigned x = d.opcode >> 6, y = (d.opcode >> 3) & 7, z = d.opcode & 7;
    if (d.group == 0) return d.opcode != 0xd3 && d.opcode != 0xdb && d.opcode != 0xfb && d.opcode != 0x76;
    if (d.group != 2) return true;
    if (x == 1 && (z == 0 || z == 1 || z == 5)) return false; // IN, OUT, RETN/RETI
    return !(x == 2 && y >= 4 && (z == 2 || z == 3));         // INI/OUTI and their repeats
}

// Cycles of a taken branch that may close a wait loop, 0 for anything else.
inline unsigned branch_cycles(const z80_decoded_t &d)
{
    if (d.group || d.index) return 0;
    if (d.opcode == 0x18 || (d.opcode & 0xe7) == 0x20) return 12; // JR, JR cc
    if (d.opcode == 0xc3 || (d.opcode & 0xc7) == 0xc2) return 10; // JP, JP cc
    return 0;
}

// Cycles of an instruction a wait loop may hold: it reads memory into A or the
// flags and doing it twice changes nothing.  0 for anything else.
inline unsigned test_cycles(const z80_decoded_t &d)
{
    if (d.index) return 0;
    if (d.group == 1) return (d.opcode >> 6) == 1 ? ((d.opcode & 7) == 6 ? 12 : 8) : 0; // BIT
    if (d.group) return 0;
    switch (d.opcode) {
    case 0x7e: return 7;              // LD A,(HL)
    case 0x3a: return 13;             // LD A,(nn)
    case 0xa7: case 0xb7: return 4;   // AND A, OR A
    case 0xe6: case 0xfe: return 7;   // AND n, CP n
    default: return 0;
    }
}

inline uint16_t target(uint16_t pc, const z80_decoded_t &d)
{
    const uint16_t next = uint16_t(pc + d.length);
    if (d.group == 0) {
        if (d.opcode == 0x10 || d.opcode == 0x18 || (d.opcode & 0xe7) == 0x20) return uint16_t(next + int8_t(d.immediate));
        if (d.opcode == 0xc3 || d.opcode == 0xcd || (d.opcode & 0xc7) == 0xc2 || (d.opcode & 0xc7) == 0xc4) return d.immediate;
        if ((d.opcode & 0xc7) == 0xc7) return d.opcode & 0x38;
    }
    if (d.group == 2 && d.opcode >= 0xb0 && d.opcode <= 0xbb && (d.opcode & 7) < 2) return pc; // LDIR, CPIR...
    return next;
}

struct Loop {
    uint16_t head;
    unsigned period, length, refresh;
};

// `name` is the entry point: unsigned name(z80_t *cpu, uint64_t stop), which
// returns the number of instructions run.  Returns the C files; `preamble`
// (bus macros and includes) starts each of them.
inline std::vector<std::string> emit(const std::string &name, Rom rom, const std::function<bool(size_t)> &covered,
                                     const std::string &preamble, size_t &count)
{
    if (rom.size > 0x10000) rom.size = 0x10000;
    std::map<uint16_t, z80_decoded_t> code;
    z80_t cpu{};
    cpu.user = &rom;
    cpu.read = read;
    for (size_t pc = 0; pc < rom.size; ++pc) {
        if (!covered(pc)) continue;
        cpu.pc = uint16_t(pc);
        z80_decoded_t d;
        if (z80_decode(&cpu, &d) && pc + d.length <= rom.size && chainable(d)) code.emplace(uint16_t(pc), d);
    }
    std::map<uint16_t, Loop> loops; // by the address of the closing branch
    std::map<uint16_t, bool> heads;
    for (const auto &[tail, d] : code) {
        const unsigned taken = branch_cycles(d);
        const uint16_t head = target(tail, d);
        if (!taken || head > tail || tail - head > 16 || (head >> 8) != (tail >> 8)) continue;
        Loop loop{head, taken, 1, d.refresh};
        uint16_t at = head;
        while (at < tail) {
            const auto it = code.find(at);
            if (it == code.end() || !test_cycles(it->second)) break;
            loop.period += test_cycles(it->second);
            loop.refresh += it->second.refresh;
            ++loop.length;
            at = uint16_t(at + it->second.length);
        }
        if (at != tail) continue;
        loops.emplace(tail, loop);
        heads[head] = true;
    }

    std::vector<std::string> files;
    std::map<unsigned, bool> pages;
    std::ostringstream body;
    auto flush = [&] {
        if (body.str().empty()) return;
        files.push_back(preamble + body.str());
        body.str("");
    };
    unsigned in_file = 0;
    for (auto it = code.begin(); it != code.end();) {
        const unsigned page = it->first >> 8;
        pages[page] = true;
        auto end = it;
        while (end != code.end() && (end->first >> 8) == page) ++end;
        // Labels that something jumps to: the others would only cost warnings.
        std::map<uint16_t, bool> labels;
        for (auto i = it; i != end; ++i)
            for (uint16_t to : {uint16_t(i->first + i->second.length), target(i->first, i->second)})
                if ((to >> 8) == page && code.count(to)) labels[to] = true;
        body << "unsigned " << name << "_" << page << "(z80_t *cpu, uint64_t stop)\n{\n    unsigned n = 0;\n";
        for (auto i = it; i != end; ++i)
            if (heads.count(i->first))
                body << "    uint64_t mark_" << i->first << " = 0;\n    unsigned from_" << i->first << " = 0;\n";
        body << "    for (;;) switch (cpu->pc) {\n";
        for (; it != end; ++it) {
            const uint16_t pc = it->first;
            const z80_decoded_t &d = it->second;
            body << "    case " << pc << ":\n";
            if (labels.count(pc)) body << "    at_" << pc << ":;\n";
            if (heads.count(pc)) body << "        mark_" << pc << " = cpu->cycles;\n        from_" << pc << " = n;\n";
            body << "        { const z80_decoded_t d = {" << d.immediate << ", " << d.length << ", " << unsigned(d.opcode)
                 << ", " << unsigned(d.index) << ", " << unsigned(d.group) << ", " << unsigned(d.displacement) << ", "
                 << unsigned(d.refresh) << ", " << d.extra_cycles << "}; cpu->cycles += z80_execute(cpu, &d); }\n"
                 << "        ++n;\n";
            if (const auto loop = loops.find(pc); loop != loops.end()) {
                const Loop &l = loop->second;
                body << "        if (cpu->pc == " << l.head << " && cpu->cycles - mark_" << l.head << " == " << l.period
                     << " && n - from_" << l.head << " == " << l.length << ")\n"
                     << "            z80_skip_laps(cpu, stop, &n, " << l.period << ", " << l.length << ", " << l.refresh
                     << ");\n";
            }
            body << "        if (cpu->cycles >= stop) return n;\n";
            const uint16_t next = uint16_t(pc + d.length), to = target(pc, d);
            if ((next >> 8) == page && code.count(next)) body << "        if (cpu->pc == " << next << ") goto at_" << next << ";\n";
            if (to != next && (to >> 8) == page && code.count(to))
                body << "        if (cpu->pc == " << to << ") goto at_" << to << ";\n";
            body << "        continue;\n";
            ++count;
        }
        body << "    default: return n;\n    }\n}\n";
        if (++in_file == 16) {
            flush();
            in_file = 0;
        }
    }
    flush();

    std::ostringstream entry;
    entry << preamble;
    for (const auto &[page, used] : pages) entry << "unsigned " << name << "_" << page << "(z80_t *cpu, uint64_t stop);\n";
    entry << "unsigned " << name << "(z80_t *cpu, uint64_t stop)\n{\n    unsigned total = 0, n;\n"
             "    do {\n        switch (cpu->pc >> 8) {\n";
    for (const auto &[page, used] : pages)
        entry << "        case " << page << ": n = " << name << "_" << page << "(cpu, stop); break;\n";
    entry << "        default: n = 0; break;\n        }\n        total += n;\n"
             "    } while (n && cpu->cycles < stop);\n    return total;\n}\n";
    files.push_back(entry.str());
    return files;
}

} // namespace m0boy::z80chain
