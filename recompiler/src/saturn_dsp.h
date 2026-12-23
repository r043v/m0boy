#pragma once
// The programs of the SCSP's effect DSP as C (port_dsp.c).  They are data the sound driver writes into the chip: they
// come from the disc (the effect files of the Sega driver, alone or inside a sound bank, PRS or not) or from a row of
// the profile (`D` and its 1 KiB, written by the finished binary for what it had to interpret).
// Each kept step becomes a call of the runtime's own step (saturn_scsp_dsp_ops.h) with constant operands.
#include "saturn_files.h"
#include "saturn_scsp_dsp_ops.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <ostream>
#include <set>
#include <string>
#include <vector>

namespace saturn_dsp {

using Program = std::array<uint8_t, 0x400>;

inline bool parse(const std::string& line, Program& program) {
    if (line.size() != 2 + 2 * program.size() || line.compare(0, 2, "D ") != 0) return false;
    if (line.find_first_not_of("0123456789abcdef", 2) != std::string::npos) return false;
    for (size_t i = 0; i < program.size(); i++) program[i] = (uint8_t)std::stoul(line.substr(2 + 2 * i, 2), nullptr, 16);
    return true;
}

inline void read_disc(const SaturnImage& image, std::set<Program>& programs) {
    SaturnFile* list = nullptr;
    const unsigned count = saturn_files(&image, &list);
    for (unsigned k = 0; k < count; k++) {
        if (!list[k].size || list[k].size > 8u << 20) continue;
        std::vector<uint8_t> bytes(list[k].size);
        if (!saturn_file_read(&image, &list[k], 0, bytes.data(), list[k].size)) continue;
        if (saturn_file_kind(bytes.data(), bytes.size()) == SATURN_FILE_PRS) {
            std::vector<uint8_t> whole(saturn_prs(bytes.data(), bytes.size(), nullptr, 0));
            saturn_prs(bytes.data(), bytes.size(), whole.data(), whole.size());
            bytes = std::move(whole);
        }
        for (size_t at = 0; (at = saturn_effect_find(bytes.data(), bytes.size(), at)) < bytes.size(); at += SATURN_EFFECT_SIZE) {
            Program program;
            std::copy_n(&bytes[at + SATURN_EFFECT_PROGRAM], program.size(), program.begin());
            programs.insert(program);
        }
    }
    std::free(list);
}

inline unsigned emit(std::ostream& out, const std::set<Program>& programs) {
    out << "/* Written by m0recomp from the effect programs of the profiles. */\n#include \"saturn_scsp_dsp_ops.h\"\n";
    unsigned count = 0;
    std::string table;
    for (const Program& program : programs) {
        DspOp op[128];
        const unsigned steps = saturn_dsp_decode(program.data(), op);
        if (!steps) continue;
        const std::string name = "dsp" + std::to_string(count++);
        out << "\nstatic const uint8_t " << name << "_code[1024] = {";
        for (size_t i = 0; i < program.size(); i++) out << (i % 32 ? "" : "\n    ") << (unsigned)program[i] << ",";
        out << "\n};\nstatic void " << name << "(Saturn *s, SaturnScspDsp *d)\n{\n    DspRun r;\n    dsp_begin(s, d, &r);\n";
        for (unsigned i = 0; i < steps; i++) {
            const DspOp& o = op[i];
            char line[256];
            std::snprintf(line, sizeof line, "    dsp_step(d, &r, (DspOp){0x%04x, 0x%03x, 0x%03x, %u, %u, %u, %u, %u, %u, %u, %u, %u, %u, %u});\n",
                          o.flags, o.coef, o.masa, o.tra, o.twa, o.ysel, o.ira, o.iwa, o.ewa, o.shift, o.table, o.nofl, o.adreb, o.nxadr);
            out << line;
        }
        out << "    dsp_end(d, &r);\n}\n";
        table += "    {" + name + "_code, " + name + "},\n";
    }
    out << "\nconst SaturnDspCode saturn_dsp_code[] = {\n" << table << "    {0, 0}\n};\nconst unsigned saturn_dsp_code_count = " << count << ";\n";
    return count;
}

}  // namespace saturn_dsp
