/* V30MZ -> C for the WonderSwan runtime (targets/wonderswan/runtime,
 * ws_gen.c).  The decoder is the shared 16-bit x86 one (cpu/x86/). */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace m0boy::wonderswan {

struct EmitOptions {
    size_t max_instructions = 0; /* 0: every instruction the walk reaches */
    std::vector<bool> executed;  /* by cartridge image offset */
    std::vector<uint32_t> starts; /* instruction starts named by a profile */
    bool port = false;            /* true-port mode: waits advance time, no cycle counting */
};

struct EmitStats {
    size_t compiled = 0;  /* translated instructions */
    size_t regions = 0;
    size_t entries = 0;   /* labelled entries (branch targets, calls, seeds) */
    size_t reached = 0;   /* instructions decoded by the walk */
    size_t waits = 0, spins = 0; /* recognised wait loops and self-jump spins */
};

std::string emit_code(const std::vector<uint8_t>& rom, const EmitOptions& options, EmitStats& stats);

} // namespace m0boy::wonderswan
