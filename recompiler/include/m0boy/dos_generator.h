#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "m0boy/system.h"
#include "m0boy/target_info.h"

namespace m0boy::dos {

std::optional<CartridgeInfo> inspect(const std::filesystem::path&, std::string&);

/* Flat 32-bit DOS/4GW LE program.  The generator loads the LE objects,
 * reads deepeel's coverage (`--coverage`, the v1 format through
 * m0boy/deepeel_cov.h), emits C regions when native is selected and keeps
 * the shared dos_x86 interpreter as fallback and --interp oracle. */
struct GenerateOptions {
    TargetId target = TargetId::desktop;
    std::string name;
    std::filesystem::path output;
    std::filesystem::path meta_templates;
    bool interpret = false;
    std::vector<std::filesystem::path> coverage;
};

struct GenerateStats {
    size_t compiled = 0, covered = 0, regions = 0, entries = 0;
};

bool generate(const std::filesystem::path& program, const GenerateOptions& o,
              GenerateStats& stats, std::string& error);

} // namespace m0boy::dos
