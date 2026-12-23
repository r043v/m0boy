#pragma once
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace m0boy::m68k {
struct EmitStats { size_t compiled = 0, regions = 0, entries = 0, idle_loops = 0; };
/* 68000 -> C for the PC runtime (md_full_code.c): the instructions reached
 * from `seeds` (vectors and the coverage profile) through ROM, grouped into
 * regions behind md_full_step_native. */
std::string emit_m68k(const std::vector<uint8_t> &rom, const std::set<uint32_t> &seeds, EmitStats &stats);
/* Single-instruction native entries for an externally scheduled bus. */
std::string emit_m68k_bus(const std::vector<uint8_t> &rom, const std::set<uint32_t> &starts,
                         EmitStats &stats, std::vector<std::string> &chunks);
/* A program that runs in RAM behind an external bus (the sound 68000 of the Saturn): the same regions as emit_m68k,
 * but every instruction first compares its own words with the memory, so a program loaded over it or an instruction
 * it patches goes to the interpreter.  `known` marks the bytes of `image` that are its code or data (empty: all).
 * `read_wait` is what each read bus cycle costs over the 68000's own time.  Writes `static int NAME_run(M68kMachine *)`:
 * 1 when compiled code ran, 0 when the instruction at m->pc is the interpreter's; and `static int NAME_holds(pc, code)`:
 * whether an instruction with these bytes is compiled.  Empty when no seed decodes. */
struct RamProgram {
    std::string name;
    std::vector<uint8_t> image;
    std::vector<bool> known;
    std::set<uint32_t> seeds;
};
std::string emit_m68k_ram(const RamProgram &program, unsigned read_wait, EmitStats &stats);
}
