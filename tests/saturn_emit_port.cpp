// Writes the port code of deepeel Saturn coverage v1 profiles into a directory (recompiler/src/saturn_port.h).
#include "../recompiler/src/saturn_port.h"
#include "../recompiler/src/saturn_sound.h"
#include <fstream>
#include <iostream>
#include <memory>

int main(int argc, char **argv) {
    if (argc < 3) {
        std::cerr << "usage: saturn_emit_port OUT_DIR PROFILE...\n";
        return 1;
    }
    saturn_port::Profile profile;
    for (int i = 2; i < argc; i++) {
        std::ifstream input(argv[i]);
        std::string error;
        saturn_port::read(input, profile, error);
        if (!error.empty()) { std::cerr << argv[i] << ": " << error << "\n"; return 1; }
    }
    saturn_port::add_written(profile);
    std::vector<std::unique_ptr<std::ofstream>> files;
    const auto stats = saturn_port::emit(profile, [&](const std::string& name) -> std::ostream& {
        files.push_back(std::make_unique<std::ofstream>(std::string(argv[1]) + "/" + name));
        return *files.back();
    });
    std::vector<saturn_sound::Program> sound = saturn_sound::programs_of(profile);
    saturn_sound::add_rows(sound, profile.sound);
    files.push_back(std::make_unique<std::ofstream>(std::string(argv[1]) + "/port_sound.c"));
    const auto drivers = saturn_sound::emit(*files.back(), sound);
    files.push_back(std::make_unique<std::ofstream>(std::string(argv[1]) + "/port_dsp.c"));
    std::cerr << "effect programs " << saturn_dsp::emit(*files.back(), profile.dsp) << "\n";
    std::cerr << "sound: programs " << sound.size() << ", regions " << drivers.regions << ", instructions " << drivers.compiled << "\n";
    for (auto& file : files) { file->close(); if (!*file) { std::cerr << "cannot write in " << argv[1] << "\n"; return 1; } }
    if (!profile.edits.empty()) std::cerr << "edits " << stats.edits << " of " << profile.edits.size() << "\n";
    std::cerr << "images " << stats.images << ", regions " << stats.regions << ", instructions " << stats.instructions
              << ", entries " << stats.entries << ", parts " << stats.parts << ", patched " << stats.patches << ", only explored " << stats.explored
              << ", direct calls " << stats.direct << "\n";
    return 0;
}
