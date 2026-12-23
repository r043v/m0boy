// m68k_forms_emit IMAGE STARTS DIR: the C both ROM machines get for tests/m68k_forms.py's program
// (DIR/md_forms.c, DIR/ng_forms.c), from the emitter the projects use.
#include "cpu/m68k/emitter.h"
#include <cstdio>
#include <fstream>
#include <iterator>

int main(int argc, char **argv) {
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
