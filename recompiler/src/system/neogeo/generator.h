#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace m0boy::neogeo {
/* Writes a native PC project of the cartridge into `output`: the runtimes from
 * `targets` plus the C compiled from deepeel's .cov. */
bool generate(const std::filesystem::path& targets, const std::filesystem::path& cart,
              const std::vector<std::filesystem::path>& coverage,
              const std::filesystem::path& output, std::string& error, bool port = false, const std::filesystem::path& bios = {});
}
