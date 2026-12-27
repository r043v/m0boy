// Writes the port code of deepeel Saturn coverage v1 profiles into a directory (recompiler/src/saturn_port.h).
#include "../recompiler/src/saturn_port.h"
#include "../recompiler/src/saturn_sound.h"
#include <fstream>
#include <iostream>
#include <memory>

int main(int argc, char **argv) {
    if (argc < 3) {
        std::cerr << "usage: saturn_emit_port OUT_DIR [--disc IMAGE] [--bios IMAGE] PROFILE...\n";
        return 1;
    }
    saturn_port::Profile profile;
    std::vector<saturn_sound::Program> sound;
    const char* disc = nullptr;
    std::vector<const char*> consoles;
    for (int i = 2; i < argc; i++) {
        if (std::string(argv[i]) == "--disc" && i + 1 < argc) { disc = argv[++i]; continue; }
        if (std::string(argv[i]) == "--bios" && i + 1 < argc) { consoles.push_back(argv[++i]); continue; }
        std::ifstream input(argv[i]);
        std::string error;
        saturn_port::read(input, profile, error);
        if (!error.empty()) { std::cerr << argv[i] << ": " << error << "\n"; return 1; }
    }
    if (disc) {
        SaturnImage image{};
        char error[256];
        if (!saturn_image_open(&image, disc, 0, 0, error, sizeof error)) { std::cerr << error << "\n"; return 1; }
        const auto disc_files = saturn_disc::read(image);
        profile.disc = saturn_static::read_disc(disc_files);
        sound = saturn_sound::read_disc(disc_files);
        saturn_dsp::read_disc(disc_files, profile.dsp);
        saturn_image_close(&image);
    }
    try {
        for (const char* bios : consoles) profile.disc.push_back(saturn_static::read_bios(bios));
    } catch (const std::exception& e) { std::cerr << e.what() << "\n"; return 1; }
    if (!profile.disc.empty()) {
        saturn_static::explore(profile.disc, profile.rows);
        saturn_port::add_written(profile);
        for (const auto& f : profile.disc)
            std::cerr << f.name << " at " << std::hex << f.base << std::dec << ": " << f.bytes.size() << " bytes, " << f.votes << " rows, " << f.pointers
                      << " pointers, " << f.executed << " instructions executed, " << f.code.size() << " found\n";
    }
    std::vector<std::unique_ptr<std::ofstream>> files;
    const auto stats = saturn_port::emit(profile, [&](const std::string& name) -> std::ostream& {
        files.push_back(std::make_unique<std::ofstream>(std::string(argv[1]) + "/" + name));
        return *files.back();
    });
    saturn_sound::add_rows(sound, profile.sound);
    files.push_back(std::make_unique<std::ofstream>(std::string(argv[1]) + "/port_sound.c"));
    const auto drivers = saturn_sound::emit(*files.back(), sound);
    files.push_back(std::make_unique<std::ofstream>(std::string(argv[1]) + "/port_dsp.c"));
    std::cerr << "effect programs " << saturn_dsp::emit(*files.back(), profile.dsp) << "\n";
    std::cerr << "sound: programs " << sound.size() << ", regions " << drivers.regions << ", instructions " << drivers.compiled << "\n";
    for (auto& file : files) { file->close(); if (!*file) { std::cerr << "cannot write in " << argv[1] << "\n"; return 1; } }
    if (!profile.edits.empty()) std::cerr << "edits " << stats.edits << " of " << profile.edits.size() << "\n";
    std::cerr << "images " << stats.images << ", regions " << stats.regions << ", instructions " << stats.instructions
              << ", entries " << stats.entries << ", parts " << stats.parts << ", patched " << stats.patches << ", only explored " << stats.explored << "\n";
    return 0;
}
