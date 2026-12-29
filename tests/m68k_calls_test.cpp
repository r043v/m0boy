// A call, its continuation and its target occupy consecutive entries of one region.
#include "cpu/m68k/emitter.h"
#include <cstdio>
#include <initializer_list>

using namespace m0boy::m68k;

static bool check(std::initializer_list<uint16_t> call, bool fixed = true) {
    std::vector<uint8_t> rom(0x100);
    auto word = [&](uint16_t w) {
        rom.push_back(uint8_t(w >> 8));
        rom.push_back(uint8_t(w));
    };
    for (auto w : call) word(w);
    const auto next = uint32_t(rom.size());
    word(0x4e75);
    word(0x4e75);
    word(0x7001); // MOVEQ #1,D0
    word(0x5240); // ADDQ.W #1,D0
    word(0x2040); // MOVEA.L D0,A0
    rom.resize(0x200);
    for (bool covered : {false, true}) {
        std::set<uint32_t> seeds{0x100, next, next + 4, next + 6, next + 8};
        if (covered) seeds.insert(next + 2);
        for (bool port : {false, true}) for (bool ng : {false, true}) {
            EmitStats stats;
            std::string source;
            if (ng) {
                std::vector<std::string> chunks;
                emit_m68k_banked(rom, seeds, 0x80, stats, chunks, port);
                for (const auto &chunk : chunks) source += chunk;
            } else {
                source = emit_m68k(rom, seeds, stats, port);
            }
            const bool direct = fixed && covered && port;
            const std::string target = ng ? "ng68k_r0" : "r_0";
            if (stats.regions != (covered ? 1u : 2u) || stats.compiled != seeds.size() ||
                (source.find("depth_ + 1u") != std::string::npos) != direct ||
                (source.find("if (!returned_ || m->a[7] != sp_)") != std::string::npos) != direct ||
                (source.find("goto returned;") != std::string::npos) != port ||
                (source.find("m68k_write_low(&reg_0,") != std::string::npos) != port ||
                (source.find("m->a[0] = reg_8;") != std::string::npos) != port ||
                (direct && source.find(target + "(m, 2, depth_ + 1u)") == std::string::npos)) {
                std::fprintf(stderr, "opcode %04x covered=%d port=%d ng=%d regions=%zu compiled=%zu\n",
                             unsigned(*call.begin()), covered, port, ng, stats.regions, stats.compiled);
                return false;
            }
        }
    }
    return true;
}

int main() {
    return !(check({0x6102}) && check({0x6100, 4}) && check({0x4eb8, 0x106}) &&
             check({0x4eb9, 0, 0x108}) && check({0x4eba, 4}) && check({0x4e90}, false));
}
