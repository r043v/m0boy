/* 32-bit flat x86 (DOS/4GW LE) -> C regions for targets/dos/runtime.
 * The shared decoder (cpu/x86) supplies the bytes; the emitter translates
 * the covered/static subset, keeps guest registers and flags in C locals,
 * guards each region entry by the original instruction bytes and leaves
 * every other form to dos_x86_execute (the oracle). */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace m0boy::dos {

struct EmitOptions {
    std::vector<uint8_t> memory;     /* loaded flat image indexed by linear address */
    uint32_t entry = 0;              /* guest EIP of the reset entry */
    std::vector<uint32_t> starts;    /* instruction heads seeded by deepeel coverage */
    uint32_t code_start = 0, code_end = 0; /* LE code object, for the static fallback */
    bool trust_starts = false;       /* coverage marks all code bytes: no static walk */
};

struct EmitStats {
    size_t compiled = 0;             /* instructions translated */
    size_t regions = 0;
    size_t entries = 0;              /* guarded entry points */
    size_t reached = 0;              /* instructions decoded by the walk */
};

std::string emit_code(const EmitOptions& options, EmitStats& stats);

} // namespace m0boy::dos
