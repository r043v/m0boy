#pragma once
/* Z80 code the program uploads to RAM (sound drivers): translated from the
 * instructions a session executed, each region guarded by its own bytes
 * (targets/common/runtime/z80_ram.h); anything else is the interpreter's. */
#include "m0boy/cpu/z80/translate.h"

namespace m0boy::z80tr {

/// One executed instruction: its address and bytes.
struct RamInstruction {
    uint16_t address;
    std::vector<uint8_t> bytes;
};

/// The generated translation unit (`header` is included first); it defines
/// z80_ram_run() of z80_ram.h.  RAM is at address 0, ram_size bytes.
std::string emit_ram_code(const std::vector<RamInstruction> &executed, unsigned ram_size, const std::string &header,
                          EmitStats &stats, bool sync_each_instruction = false, bool cache_guards = false,
                          bool stack_guard = true);

} // namespace m0boy::z80tr
