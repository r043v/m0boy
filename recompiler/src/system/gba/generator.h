#pragma once
/* The project of a Game Boy Advance cartridge: the machine of targets/gba,
 * the cartridge, and its code compiled to C when coverage maps are given. */
#include <filesystem>
#include <string>
#include <vector>

namespace m0boy::gba {
/* maps: written by deepeel or by `m0_gba --code`; none keeps an interpreted project. */
bool generate(const std::filesystem::path& targets, const std::filesystem::path& rom,
              const std::vector<std::filesystem::path>& maps, const std::filesystem::path& output,
              bool window, std::string& error, bool port = false);
}
