// Writes the port code of saturn-code-v1 profiles into a directory (recompiler/src/saturn_port.h).
#include "../recompiler/src/saturn_port.h"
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
    std::vector<std::unique_ptr<std::ofstream>> files;
    const auto stats = saturn_port::emit(profile, [&](const std::string& name) -> std::ostream& {
        files.push_back(std::make_unique<std::ofstream>(std::string(argv[1]) + "/" + name));
        return *files.back();
    });
    for (auto& file : files) { file->close(); if (!*file) { std::cerr << "cannot write in " << argv[1] << "\n"; return 1; } }
    std::cerr << "images " << stats.images << ", regions " << stats.regions << ", instructions " << stats.instructions
              << ", entries " << stats.entries << ", parts " << stats.parts << "\n";
    return 0;
}
