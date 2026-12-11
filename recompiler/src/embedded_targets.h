#pragma once
#include <filesystem>

namespace m0boy {
// targets/ as carried by the library; empty when it cannot be written out.
std::filesystem::path embedded_targets_dir();
}
