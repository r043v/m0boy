#pragma once
// The programs of the Saturn's sound 68000 as C (port_sound.c), next to the SH-2 port code (saturn_port.h).  A program
// comes from the disc (the drivers `deepeel saturn static` writes whole, with their heads) or from the `M` rows of a
// session, both read from the coverage (saturn_port::read).
#include "saturn_port.h"
#include "cpu/m68k/emitter.h"
#include <algorithm>
#include <cstring>

namespace saturn_sound {

using Program = m0boy::m68k::RamProgram;

// The drivers deepeel read from the disc, then what the profiles saw run.
inline std::vector<Program> programs_of(const saturn_port::Profile& profile) {
    std::vector<Program> out;
    for (size_t k = 0; k < profile.drivers.size(); k++) {
        if (profile.drivers[k].empty() || std::any_of(out.begin(), out.end(), [&](const Program& o) { return o.image == profile.drivers[k]; })) continue;
        Program p;
        p.image = profile.drivers[k];
        p.seeds = profile.driver_heads[k];
        out.push_back(std::move(p));
    }
    return out;
}

// Gives each row to the program that has its words, or to one made of rows.
inline void add_rows(std::vector<Program>& programs, const std::vector<saturn_code::Row>& rows) {
    const size_t files = programs.size();
    for (const auto& row : rows) {
        if (row.pc & 1 || row.pc + 16 > 0x7fff0) continue;
        bool held = false;
        for (size_t k = 0; k < files && !held; k++) {
            Program& p = programs[k];
            // the whole instruction may be shorter than the row: what follows it can be patched data
            if (row.pc + 16 <= p.image.size() && !std::memcmp(&p.image[row.pc], row.code, 4)) { p.seeds.insert(row.pc); held = std::equal(row.code, row.code + 10, &p.image[row.pc]); }
        }
        for (size_t k = files; !held; k++) {
            if (k == programs.size()) { programs.emplace_back(); programs[k].image.resize(0x80000); programs[k].known.resize(0x80000); }
            Program& p = programs[k];
            held = true;
            for (unsigned i = 0; i < 10 && held; i++) held = !p.known[row.pc + i] || p.image[row.pc + i] == row.code[i];
            if (!held) continue;
            for (unsigned i = 0; i < 10; i++) { p.known[row.pc + i] = true; p.image[row.pc + i] = row.code[i]; }
            p.seeds.insert(row.pc);
        }
    }
}

inline m0boy::m68k::EmitStats emit(std::ostream& out, std::vector<Program> programs) {
    m0boy::m68k::EmitStats stats;
    out << "/* Written by m0recomp from the sound programs of the disc. */\n#include \"saturn_m68k_native.h\"\n";
    std::string run, holds;
    for (size_t k = 0; k < programs.size(); k++) {
        Program& p = programs[k];
        p.name = "sound" + std::to_string(k);
        const size_t before = stats.compiled;
        out << "\n" << m0boy::m68k::emit_m68k_ram(p, 2, stats);
        if (stats.compiled == before) continue;
        run += "    if (" + p.name + "_run(m) || m->pc != pc) return 1;\n";
        holds += "    if (" + p.name + "_holds(pc, code)) return 1;\n";
    }
    out << "\nint sat68k_native(M68kMachine *m) {\n    const uint32_t pc = m->pc;\n    (void)pc;\n" << run << "    return 0;\n}\n"
        << "int sat68k_holds(uint32_t pc, const uint8_t *code) {\n    (void)pc; (void)code;\n" << holds << "    return 0;\n}\n";
    return stats;
}

}  // namespace saturn_sound
