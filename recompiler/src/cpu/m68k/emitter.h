#pragma once
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace m0boy::m68k {
struct EmitStats { size_t compiled = 0, regions = 0, entries = 0, idle_loops = 0, waits = 0;
    std::vector<std::string> wait_rows; };
/* 68000 -> C for the PC runtime (md_full_code.c): the instructions reached
 * from `seeds` (the coverage profile's instruction heads) through ROM, grouped into
 * regions behind md_full_step_native. */
struct RamProgram;
std::string emit_m68k(const std::vector<uint8_t> &rom, const std::set<uint32_t> &seeds, EmitStats &stats,
                      bool port = false, const RamProgram *ram = nullptr);
/* One view of the Neo Geo's P ROM window ($200000-$2FFFFF): the ROM offset the bank register selects, the bytes shown
 * there and the instruction heads (CPU addresses inside the window) the coverage holds for them. */
struct M68kBank {
    uint32_t offset = 0;
    std::vector<uint8_t> bytes;
    std::set<uint32_t> seeds;
};
/* The Neo Geo's program: the same regions, spread over the files in `chunks`; the result holds `int ng68k_native(m)`,
 * which finds them by address.  `rom` is what the CPU sees from address 0 and nothing below `first` is compiled.  Each
 * entry of `banks` is translated on its own and dispatched only while ng68k_bank() names it; without `banks` the window
 * is what `rom` holds there, and the caller checks that it is still the one mapped at m->pc.  Counts instructions as the
 * interpreter does. */
std::string emit_m68k_banked(const std::vector<uint8_t> &rom, const std::set<uint32_t> &seeds, uint32_t first,
                             EmitStats &stats, std::vector<std::string> &chunks, bool port = false,
                             const std::vector<M68kBank> &banks = {});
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
    uint32_t base = 0; // CPU address of image[0], seeds are absolute
};
std::string emit_m68k_ram(const RamProgram &program, unsigned read_wait, EmitStats &stats);
}
