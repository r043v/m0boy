#pragma once
// SM83 (Game Boy CPU) instruction decoding: length, timing and text.
#include "m0boy/cpu/encoding.h"
#include <cstdint>
#include <string>

namespace m0recomp::sm83 {

struct Instruction {
    uint16_t address = 0;
    m0boy::BankId bank = 0;
    uint8_t opcode = 0;
    uint8_t cb = 0;            // second byte when opcode is $CB
    uint16_t operand = 0;      // immediate or address following the opcode
    uint8_t length = 1;        // bytes
    uint8_t cycles = 4;        // clock cycles, branch not taken
    uint8_t cycles_taken = 0;  // clock cycles of a taken branch, 0 if unconditional

    std::string disassemble() const;
};

Instruction decode(const m0boy::ByteReader& memory, uint16_t address, m0boy::BankId bank);

} // namespace m0recomp::sm83
