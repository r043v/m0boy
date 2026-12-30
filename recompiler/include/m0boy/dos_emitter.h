/* 32-bit flat x86 (DOS/4GW LE) -> C regions for targets/dos/runtime.
 * The shared decoder (cpu/x86) supplies the bytes; the emitter translates
 * only the instruction heads deepeel's coverage names, keeps guest registers
 * and flags in C locals, guards each region entry by the original instruction
 * bytes and leaves every other form to dos_x86_execute (the oracle). */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace m0boy::dos {

struct EmitOptions {
    std::vector<uint8_t> memory;     /* loaded flat image indexed by linear address */
    std::vector<uint32_t> starts;    /* instruction heads named by deepeel coverage */
    bool real16 = false;             /* real-mode MZ/COM instead of flat LE */
};

struct EmitStats {
    size_t compiled = 0;             /* instructions translated */
    size_t regions = 0;
    size_t entries = 0;              /* guarded entry points */
    size_t reached = 0;              /* instruction heads read from coverage */
};

std::string emit_code(const EmitOptions& options, EmitStats& stats);

} // namespace m0boy::dos
