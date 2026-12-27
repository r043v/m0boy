/* TLCS-900H -> C regions for the NGP runtime (targets/ngp/runtime, ngp_gen.c). */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace m0boy::ngp {

struct EmitOptions {
    enum : uint8_t { head = 1, entered = 2 };
    size_t max_instructions = 0; /* 0: every covered instruction */
    std::vector<uint8_t> heads;  /* by cartridge offset: what the coverage holds */
    bool port = false;           /* --ngp-port: true-port mode */
};

struct EmitStats {
    size_t compiled = 0;    /* covered instructions in the regions */
    size_t interpreted = 0; /* of which left to the interpreter */
    size_t regions = 0;     /* C functions */
    size_t entries = 0;     /* addresses the dispatcher enters at */
    size_t reached = 0;     /* instruction heads in the coverage */
    size_t waits = 0;
    std::vector<std::string> wait_rows;
};

/* the generated ngp_gen.c: the regions, the entry table and ngp_gen_run */
std::string emit_code(const std::vector<uint8_t>& rom, const EmitOptions& options, EmitStats& stats);

} // namespace m0boy::ngp
