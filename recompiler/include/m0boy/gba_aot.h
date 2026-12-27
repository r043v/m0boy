#pragma once
/**
 * @file gba_aot.h
 * @brief Static recompilation of a GBA cartridge from a coverage map.
 *
 * The generated program runs the covered instructions with the cycles of targets/gba/runtime/gba_bus.c:
 * a recompiled cartridge and an interpreted one reach the same state, instruction by instruction.
 */
#include <string>

namespace m0boy {

struct GbaAotOptions { bool port = false; };

struct GbaAotStats { unsigned arm = 0, thumb = 0, ram = 0, bios = 0, parts = 0; };

/** Writes `output` and its `.partNNN.c` files; false with `error` set on failure. */
bool gba_recompile(const std::string& map_path, const std::string& image_path, const std::string& output,
                   GbaAotStats& stats, std::string& error, const GbaAotOptions& options = {});

} // namespace m0boy
