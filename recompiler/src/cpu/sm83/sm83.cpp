// One table row per opcode pattern; the text template also gives the operand size.
#include "recompiler/cpu/sm83/sm83.h"
#include <array>
#include <cstdio>
#include <string_view>

namespace m0recomp::sm83 {
namespace {

/* An opcode matches a row when (opcode & mask) == match; the first row wins.
 * Template fields: %r register in bits 3-5, %s register in bits 0-2,
 * %p BC/DE/HL/SP, %q BC/DE/HL/AF, %c condition, %v RST vector,
 * %n byte, %e signed byte, %w word.
 * "memory" is the cycle count when a register field selects (HL). */
struct Row {
    uint8_t mask, match;
    const char* text;
    uint8_t cycles, memory, taken;
};

constexpr Row main_rows[] = {
    {0xff, 0x00, "NOP", 4, 0, 0},
    {0xff, 0x08, "LD (%w),SP", 20, 0, 0},
    {0xff, 0x10, "STOP", 4, 0, 0},
    {0xff, 0x18, "JR %e", 12, 0, 0},
    {0xe7, 0x20, "JR %c,%e", 8, 0, 12},
    {0xcf, 0x01, "LD %p,%w", 12, 0, 0},
    {0xcf, 0x09, "ADD HL,%p", 8, 0, 0},
    {0xff, 0x02, "LD (BC),A", 8, 0, 0},
    {0xff, 0x12, "LD (DE),A", 8, 0, 0},
    {0xff, 0x22, "LD (HL+),A", 8, 0, 0},
    {0xff, 0x32, "LD (HL-),A", 8, 0, 0},
    {0xff, 0x0a, "LD A,(BC)", 8, 0, 0},
    {0xff, 0x1a, "LD A,(DE)", 8, 0, 0},
    {0xff, 0x2a, "LD A,(HL+)", 8, 0, 0},
    {0xff, 0x3a, "LD A,(HL-)", 8, 0, 0},
    {0xcf, 0x03, "INC %p", 8, 0, 0},
    {0xcf, 0x0b, "DEC %p", 8, 0, 0},
    {0xc7, 0x04, "INC %r", 4, 12, 0},
    {0xc7, 0x05, "DEC %r", 4, 12, 0},
    {0xc7, 0x06, "LD %r,%n", 8, 12, 0},
    {0xff, 0x07, "RLCA", 4, 0, 0},
    {0xff, 0x0f, "RRCA", 4, 0, 0},
    {0xff, 0x17, "RLA", 4, 0, 0},
    {0xff, 0x1f, "RRA", 4, 0, 0},
    {0xff, 0x27, "DAA", 4, 0, 0},
    {0xff, 0x2f, "CPL", 4, 0, 0},
    {0xff, 0x37, "SCF", 4, 0, 0},
    {0xff, 0x3f, "CCF", 4, 0, 0},
    {0xff, 0x76, "HALT", 4, 0, 0},
    {0xc0, 0x40, "LD %r,%s", 4, 8, 0},
    {0xf8, 0x80, "ADD A,%s", 4, 8, 0},
    {0xf8, 0x88, "ADC A,%s", 4, 8, 0},
    {0xf8, 0x90, "SUB %s", 4, 8, 0},
    {0xf8, 0x98, "SBC A,%s", 4, 8, 0},
    {0xf8, 0xa0, "AND %s", 4, 8, 0},
    {0xf8, 0xa8, "XOR %s", 4, 8, 0},
    {0xf8, 0xb0, "OR %s", 4, 8, 0},
    {0xf8, 0xb8, "CP %s", 4, 8, 0},
    {0xe7, 0xc0, "RET %c", 8, 0, 20},
    {0xff, 0xe0, "LDH ($FF00+%n),A", 12, 0, 0},
    {0xff, 0xf0, "LDH A,($FF00+%n)", 12, 0, 0},
    {0xff, 0xe8, "ADD SP,%e", 16, 0, 0},
    {0xff, 0xf8, "LD HL,SP+%e", 12, 0, 0},
    {0xcf, 0xc1, "POP %q", 12, 0, 0},
    {0xff, 0xc9, "RET", 16, 0, 0},
    {0xff, 0xd9, "RETI", 16, 0, 0},
    {0xff, 0xe9, "JP HL", 4, 0, 0},
    {0xff, 0xf9, "LD SP,HL", 8, 0, 0},
    {0xe7, 0xc2, "JP %c,%w", 12, 0, 16},
    {0xff, 0xe2, "LDH (C),A", 8, 0, 0},
    {0xff, 0xf2, "LDH A,(C)", 8, 0, 0},
    {0xff, 0xea, "LD (%w),A", 16, 0, 0},
    {0xff, 0xfa, "LD A,(%w)", 16, 0, 0},
    {0xff, 0xc3, "JP %w", 16, 0, 0},
    {0xff, 0xf3, "DI", 4, 0, 0},
    {0xff, 0xfb, "EI", 4, 0, 0},
    {0xe7, 0xc4, "CALL %c,%w", 12, 0, 24},
    {0xcf, 0xc5, "PUSH %q", 16, 0, 0},
    {0xff, 0xcd, "CALL %w", 24, 0, 0},
    {0xff, 0xc6, "ADD A,%n", 8, 0, 0},
    {0xff, 0xce, "ADC A,%n", 8, 0, 0},
    {0xff, 0xd6, "SUB %n", 8, 0, 0},
    {0xff, 0xde, "SBC A,%n", 8, 0, 0},
    {0xff, 0xe6, "AND %n", 8, 0, 0},
    {0xff, 0xee, "XOR %n", 8, 0, 0},
    {0xff, 0xf6, "OR %n", 8, 0, 0},
    {0xff, 0xfe, "CP %n", 8, 0, 0},
    {0xc7, 0xc7, "RST %v", 16, 0, 0},
    {0x00, 0x00, "???", 4, 0, 0},  // holes of the map ($CB never gets here)
};

constexpr std::array<const char*, 8> shift_names = {
    "RLC", "RRC", "RL", "RR", "SLA", "SRA", "SWAP", "SRL"};

const Row& row_of(uint8_t opcode) {
    const Row* row = main_rows;
    while ((opcode & row->mask) != row->match) ++row;
    return *row;
}

std::string number(const char* format, int value) {
    char text[8];
    std::snprintf(text, sizeof text, format, value);
    return text;
}

} // namespace

Instruction decode(const m0boy::ByteReader& memory, uint16_t address, m0boy::BankId bank) {
    Instruction in;
    in.address = address;
    in.bank = bank;
    const auto byte = [&](int offset) {
        return memory.read_banked(bank, static_cast<uint16_t>(address + offset));
    };
    in.opcode = byte(0);

    if (in.opcode == 0xcb) {
        in.cb = byte(1);
        in.length = 2;
        const bool at_hl = (in.cb & 7) == 6;
        const bool bit_test = (in.cb >> 6) == 1;
        in.cycles = at_hl ? (bit_test ? 12 : 16) : 8;
        return in;
    }

    const Row& row = row_of(in.opcode);
    const std::string_view text = row.text;
    const m0boy::cpu::OpcodeFields fields(in.opcode);
    const bool at_hl = (text.find("%r") != text.npos && fields.y == 6) ||
                       (text.find("%s") != text.npos && fields.z == 6);
    in.cycles = at_hl ? row.memory : row.cycles;
    in.cycles_taken = row.taken;

    if (text.find("%w") != text.npos) {
        in.length = 3;
        in.operand = m0boy::cpu::read_u16(memory, bank, static_cast<uint16_t>(address + 1));
    } else if (text.find("%n") != text.npos || text.find("%e") != text.npos || in.opcode == 0x10) {
        in.length = 2;  // STOP skips the byte after it
        in.operand = byte(1);
    }
    return in;
}

std::string Instruction::disassemble() const {
    using m0boy::cpu::register_names8;
    if (opcode == 0xcb) {
        const m0boy::cpu::OpcodeFields fields(cb);
        const char* reg = register_names8[fields.z];
        if (fields.x == 0) return std::string(shift_names[fields.y]) + ' ' + reg;
        constexpr const char* bit_ops[] = {"", "BIT ", "RES ", "SET "};
        return bit_ops[fields.x] + std::to_string(fields.y) + ',' + reg;
    }

    constexpr const char* pairs[] = {"BC", "DE", "HL", "SP"};
    constexpr const char* stacked[] = {"BC", "DE", "HL", "AF"};
    constexpr const char* conditions[] = {"NZ", "Z", "NC", "C"};
    const m0boy::cpu::OpcodeFields fields(opcode);
    std::string out;
    for (const char* p = row_of(opcode).text; *p; ++p) {
        if (*p != '%') {
            out += *p;
            continue;
        }
        switch (*++p) {
        case 'r': out += register_names8[fields.y]; break;
        case 's': out += register_names8[fields.z]; break;
        case 'p': out += pairs[fields.p]; break;
        case 'q': out += stacked[fields.p]; break;
        case 'c': out += conditions[fields.y & 3]; break;
        case 'v': out += number("$%02x", opcode & 0x38); break;
        case 'n': out += number("$%02x", operand); break;
        case 'e': out += std::to_string(static_cast<int8_t>(operand)); break;
        case 'w': out += number("$%04x", operand); break;
        }
    }
    return out;
}

} // namespace m0recomp::sm83
