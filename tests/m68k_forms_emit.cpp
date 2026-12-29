// m68k_forms_emit IMAGE STARTS DIR: the C both ROM machines get for tests/m68k_forms.py's program
// (DIR/md_forms.c, DIR/ng_forms.c), from the emitter the projects use.
#include "cpu/m68k/emitter.h"
#include "ng_wake_image.h"
#include <cstdio>
#include <fstream>
#include <iterator>

int main(int argc, char **argv) {
    if (argc == 3 && std::string(argv[1]) == "--ng-wake") {
        std::vector<uint8_t> image(512);
        ng_wake_image(image.data());
        m0boy::m68k::EmitStats stats;
        std::vector<std::string> chunks;
        const auto index = m0boy::m68k::emit_m68k_banked(image, {0x100, 0x110, 0x118}, 0x80, stats, chunks);
        std::ofstream out(argv[2]);
        for (const auto &chunk : chunks) out << chunk << "\n";
        out << index;
        return !out;
    }
    if (argc == 2) {
        std::vector<uint8_t> image(512);
        image[0x100] = 0x60; image[0x101] = 0xfe;
        image[0x110] = 0x4e; image[0x111] = 0x73;
        m0boy::m68k::EmitStats stats;
        std::ofstream out(argv[1]);
        out << m0boy::m68k::emit_m68k(image, {0x100, 0x110}, stats);
        return !out;
    }
    if (argc != 4) return 2;
    std::ifstream image(argv[1], std::ios::binary), list(argv[2]);
    const std::vector<uint8_t> rom((std::istreambuf_iterator<char>(image)), {});
    std::set<uint32_t> seeds;
    for (uint32_t at; list >> std::hex >> at;) seeds.insert(at);
    if (rom.empty() || seeds.empty()) return 1;
    const std::string dir = argv[3];
    m0boy::m68k::EmitStats md, ng;
    std::ofstream(dir + "/md_forms.c") << m0boy::m68k::emit_m68k(rom, seeds, md);
    std::vector<std::string> chunks;
    const std::string index = m0boy::m68k::emit_m68k_banked(rom, seeds, 0x80, ng, chunks);
    std::ofstream out(dir + "/ng_forms.c");
    for (const std::string &chunk : chunks) out << chunk << "\n";
    out << index;
    std::printf("compiled: Mega Drive %zu, Neo Geo %zu\n", md.compiled, ng.compiled);
    return !out;
}
