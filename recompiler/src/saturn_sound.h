#pragma once
// The programs of the Saturn's sound 68000 as C (port_sound.c), next to the SH-2 port code (saturn_port.h).  A program
// comes from the disc (a file with 68000 vectors, loaded at 0: SDDRVS.TSK and its kind) or, when a game brings another
// one, from the `M` rows the finished binary writes for what it had to interpret.
#include "saturn_port.h"
#include "system/megadrive/emitter.h"
#include <cstring>

namespace saturn_sound {

using Program = m0boy::megadrive::RamProgram;

inline std::vector<Program> read_disc(const SaturnImage& image) {
    std::vector<Program> out;
    SaturnFile* list = nullptr;
    const unsigned count = saturn_files(&image, &list);
    for (unsigned k = 0; k < count; k++) {
        if (list[k].size < 0x400 || list[k].size > 0x7fff0) continue;
        Program p;
        p.image.resize(list[k].size);
        if (!saturn_file_read(&image, &list[k], 0, p.image.data(), list[k].size)) continue;
        if (saturn_file_kind(p.image.data(), p.image.size()) != SATURN_FILE_M68K) continue;
        if (std::any_of(out.begin(), out.end(), [&](const Program& o) { return o.image == p.image; })) continue;
        for (unsigned v = 1; v < 64; v++) {
            const uint8_t* b = &p.image[4 * v];
            const uint32_t to = (uint32_t)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
            if (to >= 0x100 && !(to & 1) && to + 2 <= p.image.size()) p.seeds.insert(to);
        }
        out.push_back(std::move(p));
    }
    std::free(list);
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

inline m0boy::megadrive::EmitStats emit(std::ostream& out, std::vector<Program> programs) {
    m0boy::megadrive::EmitStats stats;
    out << "/* Written by m0recomp from the sound programs of the disc. */\n#include \"saturn_m68k_native.h\"\n";
    std::string run, holds;
    for (size_t k = 0; k < programs.size(); k++) {
        Program& p = programs[k];
        p.name = "sound" + std::to_string(k);
        const size_t before = stats.compiled;
        out << "\n" << m0boy::megadrive::emit_m68k_ram(p, 2, stats);
        if (stats.compiled == before) continue;
        run += "    if (" + p.name + "_run(m) || m->pc != pc) return 1;\n";
        holds += "    if (" + p.name + "_holds(pc, code)) return 1;\n";
    }
    out << "\nint sat68k_native(MdFull *m) {\n    const uint32_t pc = m->pc;\n    (void)pc;\n" << run << "    return 0;\n}\n"
        << "int sat68k_holds(uint32_t pc, const uint8_t *code) {\n    (void)pc; (void)code;\n" << holds << "    return 0;\n}\n";
    return stats;
}

}  // namespace saturn_sound
