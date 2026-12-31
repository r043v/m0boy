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

/// Guest address window and physical size of a RAM code image.  Guest
/// addresses [base, base + size) map to phys_size bytes mirrored inside the
/// window; the runtime's Z80_RAM_MAP macro implements the same mapping.
struct RamLayout {
    uint16_t base = 0;
    uint32_t size = 0x2000;
    uint32_t phys_size = 0x2000;
};

/// The generated translation unit (`header` is included first); it defines
/// z80_ram_run() (or the header's Z80_RAM_DISPATCH entry) of its runtime.
std::string emit_ram_code(const std::vector<RamInstruction> &executed, const RamLayout &layout,
                          const std::string &header, EmitStats &stats,
                          bool sync_each_instruction = false, bool cache_guards = false,
                          bool stack_guard = true, const std::string &io_out = "sg1000_out",
                          const std::string &io_in = "sg1000_in", unsigned m1_wait = 0, unsigned block_cycles = 0);

/// Compatibility entry for callers whose RAM is at address 0.
std::string emit_ram_code(const std::vector<RamInstruction> &executed, unsigned ram_size,
                          const std::string &header, EmitStats &stats,
                          bool sync_each_instruction = false, bool cache_guards = false,
                          bool stack_guard = true);

} // namespace m0boy::z80tr
