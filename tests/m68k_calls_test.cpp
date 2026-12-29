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
    rom.resize(0x200);
    for (bool covered : {false, true}) {
        std::set<uint32_t> seeds{0x100, next};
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
            if (stats.regions != 1 || stats.compiled != seeds.size() ||
                (source.find("depth_ + 1u") != std::string::npos) != direct ||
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
