#pragma once
#include "m0boy/system.h"
#include <filesystem>
#include <string>

namespace m0boy::pico8 {

struct GenerateOptions {
    std::filesystem::path output, meta_templates;
    std::string name;
    std::string sd_name;          ///< 8.3 base of NAME.BIN and NAME.ST8; empty: derived from name
    TargetId target;
    unsigned heap_bytes = 0;      ///< 0: the runtime's default
    std::string compiler = "gcc"; ///< firmware compiler: gcc or clang
    bool precise = false;         ///< generic translation, no specialization (--meta-precise)
    bool own_chain = false;       ///< p8n (--p8n), the only chain of a build without femto8
};

// Compiles the cartridge's Lua to C (p8c or p8n) and writes a META firmware project
// or a host harness project.
bool generate(const std::filesystem::path& cartridge, const GenerateOptions&, std::string& error);

} // namespace m0boy::pico8
