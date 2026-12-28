#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "m0boy/system.h"
#include "m0boy/target_info.h"

namespace m0boy::wonderswan {

std::optional<CartridgeInfo> inspect(const std::filesystem::path&, std::string&);

/* Project generation, after the Neo Geo Pocket's plan: the cartridge image
 * embedded as C data, the V30MZ runtime, the desktop harness and the PC's
 * SDL2 window. */
struct GenerateOptions {
    TargetId target = TargetId::desktop;
    std::string name;                     /* project prefix, file-safe */
    std::filesystem::path output;         /* project directory */
    std::filesystem::path meta_templates; /* targets/meta (siblings: consoles/, common/) */
    bool interpret = false;
    bool port = false;                    /* --ws-port: no clock counted, time passes at waits; constant ports direct */
    std::vector<std::filesystem::path> coverage; /* deepeel's "bank offset flags hits" lines */
};

struct GenerateStats {
    size_t compiled = 0, covered = 0, regions = 0, entries = 0, waits = 0;
};

bool generate(const std::filesystem::path& cartridge, const GenerateOptions& o,
              GenerateStats& stats, std::string& error);

} // namespace m0boy::wonderswan
