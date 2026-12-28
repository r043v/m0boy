#pragma once
/* Z80 sound CPU of the Neo Geo: platform of the shared Z80 translator
 * (m0boy/cpu/z80/translate.h).  The sound ROMs M and SM1 are reached through
 * the fixed window below 8000 (M or SM1 according to the system register) and
 * the four banked M windows above it. */
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace m0boy::neogeo {

struct RomView {
    const uint8_t* bytes = nullptr;
    size_t size = 0;
};

/* one instruction start the coverage holds in M or SM1: physical offset,
 * optional CPU addresses deepeel recorded for it, and the profile heat */
struct SoundCovLine {
    uint32_t off = 0;
    std::vector<uint32_t> cpu;
    uint64_t hits = 1;
};

struct Z80EmitStats {
    size_t compiled = 0, covered = 0, speculative = 0, regions = 0, entries = 0;
    size_t native = 0, generic = 0;
    size_t ram_compiled = 0, ram_regions = 0, ram_patched = 0;
    size_t ram_variant_omissions = 0, ram_page_omissions = 0;
};

/* the generated sound.c: the regions, the lookup and ng_z80_sound_run */
std::string emit_z80(RomView m, RomView sm1, const std::vector<SoundCovLine>& m_lines,
                     const std::vector<SoundCovLine>& sm1_lines, Z80EmitStats& stats);

} // namespace m0boy::neogeo
