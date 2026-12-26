#include "m0boy/cpu/m6502/decoder.h"
#include "m0boy/cpu/z80/decoder.h"
#include "recompiler/cpu/sm83/sm83.h"
#include <iostream>
#include <stdexcept>
#include <vector>

struct Reader : m0boy::ByteReader {
    std::vector<uint8_t> bytes;
    uint8_t read_banked(m0boy::BankId bank, uint16_t address) const override {
        return bank == 0 && address < bytes.size() ? bytes[address] : 0;
    }
};

static void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

int main() {
    using namespace m0boy::cpu;
    try {
        Reader memory;
        z80::Decoder z(memory);
        auto check = [&](std::vector<uint8_t> bytes, const char* mnemonic,
                         size_t length, unsigned cycles, unsigned taken = 0) {
            memory.bytes = std::move(bytes);
            const auto instruction = z.decode(0);
            if (instruction.mnemonic != mnemonic || instruction.length != length ||
                instruction.cycles != cycles || instruction.cycles_taken != (taken ? taken : cycles)) {
                std::cerr << mnemonic << " -> " << instruction.mnemonic << " length="
                          << instruction.length << " cycles=" << instruction.cycles << "/"
                          << instruction.cycles_taken << '\n';
                throw std::runtime_error("Z80 reference decoding mismatch");
            }
        };
        check({0x31, 0xff, 0xc3}, "LD SP,$C3FF", 3, 10);
        check({0x10, 0xfe}, "DJNZ $0000", 2, 8, 13);
        require(z.decode(0).conditional && z.decode(0).target == 0, "DJNZ flow incorrect");
        check({0x38, 0xfe}, "JR C,$0000", 2, 7, 12);
        check({0xea, 0x34, 0x12}, "JP PE,$1234", 3, 10);
        check({0xcd, 0x34, 0x12}, "CALL $1234", 3, 17);
        require(z.decode(0).flow == z80::Flow::call, "CALL flow missing");
        check({0xe0}, "RET PO", 1, 5, 11);
        check({0xd3, 0x7f}, "OUT ($7F),A", 2, 11);
        check({0xdb, 0xbe}, "IN A,($BE)", 2, 11);
        check({0x08}, "EX AF,AF'", 1, 4);
        check({0xd9}, "EXX", 1, 4);
        check({0xcb, 0x46}, "BIT 0,(HL)", 2, 12);
        check({0xcb, 0x36}, "SLL (HL)", 2, 15);
        require(m0recomp::sm83::decode(memory, 0, 0).disassemble() == "SWAP (HL)",
                "Z80 SLL semantics leaked into SM83 SWAP");
        check({0xed, 0x4b, 0x34, 0x12}, "LD BC,($1234)", 4, 20);
        check({0xed, 0x44}, "NEG", 2, 8);
        check({0xed, 0x4d}, "RETI", 2, 14);
        check({0xed, 0x56}, "IM 1", 2, 8);
        check({0xed, 0xb0}, "LDIR", 2, 16, 21);
        require(z.decode(0).flow == z80::Flow::repeat && z.decode(0).target == 0,
                "Block repeat flow missing");
        check({0xed, 0x00}, "NOP", 2, 8);
        require(z.decode(0).undocumented, "Undefined ED encoding not marked");
        check({0xdd, 0x21, 0x34, 0x12}, "LD IX,$1234", 4, 14);
        check({0xfd, 0x36, 0xfe, 0x42}, "LD (IY-$02),$42", 4, 19);
        check({0xdd, 0x66, 0x02}, "LD H,(IX+$02)", 3, 19);
        check({0xdd, 0x74, 0x02}, "LD (IX+$02),H", 3, 19);
        check({0xdd, 0x44}, "LD B,IXH", 2, 8);
        require(z.decode(0).undocumented, "IXH encoding not marked");
        check({0xdd, 0x76}, "HALT", 2, 8);
        check({0xdd, 0xeb}, "EX DE,HL", 2, 8);
        check({0xfd, 0xe9}, "JP (IY)", 2, 8);
        require(z.decode(0).flow == z80::Flow::jump && !z.decode(0).target,
                "Indirect jump given a static target");
        check({0xdd, 0xcb, 0xff, 0x46}, "BIT 0,(IX-$01)", 4, 20);
        check({0xfd, 0xcb, 0x01, 0xc0}, "SET 0,(IY+$01),B", 4, 23);
        check({0xdd, 0xfd, 0x21, 0x34, 0x12}, "LD IY,$1234", 5, 18);
        check({0xdd, 0xed, 0x6b, 0x34, 0x12}, "LD HL,($1234)", 5, 24);
        check({0xdd, 0xed, 0xb0}, "LDIR", 3, 20, 25);
        require(z.decode(0).target == 1, "Ignored prefix included in repeat target");
        for (unsigned opcode = 0; opcode < 256; ++opcode) {
            const OpcodeFields fields(opcode);
            require((fields.x << 6 | fields.y << 3 | fields.z) == opcode &&
                    fields.p == fields.y / 2 && fields.q == fields.y % 2,
                    "Shared opcode decomposition changed");
            memory.bytes = {0xcb, static_cast<uint8_t>(opcode)};
            const auto sm83 = m0recomp::sm83::decode(memory, 0, 0);
            const std::string operands = sm83.disassemble();
            const std::string reg = register_names8[fields.z];
            require(operands.ends_with(reg) &&
                    (fields.x == 0 || operands.find(std::to_string(fields.y) + ',') != operands.npos),
                    "SM83 CB operands differ from common encoding");
            for (const auto prefix : {0, 0xcb, 0xed, 0xdd, 0xfd}) {
                memory.bytes = prefix ? std::vector<uint8_t>{static_cast<uint8_t>(prefix), static_cast<uint8_t>(opcode), 0, 0, 0}
                                      : std::vector<uint8_t>{static_cast<uint8_t>(opcode), 0, 0, 0};
                const auto decoded = z.decode(0);
                require(!decoded.mnemonic.empty() && decoded.length <= 5 &&
                        decoded.cycles > 0 && decoded.cycles_taken >= decoded.cycles,
                        "Z80 opcode family has an invalid boundary or timing");
            }
        }
        for (unsigned code = 0; code < 8; ++code) {
            memory.bytes = {static_cast<uint8_t>(0x06 | code << 3), 0x42};
            auto sm83 = m0recomp::sm83::decode(memory, 0, 0);
            auto zx = z.decode(0);
            require(sm83.disassemble() == zx.mnemonic && sm83.length == zx.length,
                    "Common LD r,n disassembly differs");
            require(sm83.disassemble().starts_with(std::string("LD ") + register_names8[code]),
                    "Register encoding differs");
            require(zx.cycles == (code == 6 ? 10u : 7u) &&
                    sm83.cycles == (code == 6 ? 12u : 8u), "CPU timings incorrectly shared");
        }
        require(relative_target(0xffff, 2, -2) == 0xffff &&
                relative_target(0xffff, 2, 0) == 1, "Relative target does not wrap");
        memory.bytes.assign(65536, 0xdd);
        bool refused = false;
        try { z.decode(0); } catch (const std::runtime_error&) { refused = true; }
        require(refused, "Prefix-only image loops forever");

        /* 6502: the aaabbbcc table is the truth; spot-check encoding,
         * timing and flow before an emitter ever consumes them. */
        m6502::Decoder m(memory);
        memory.bytes = {0xA9, 0x42};
        auto ins = m.decode(0);
        require(ins.mnemonic == "LDA" && ins.length == 2 && ins.cycles == 2 &&
                    ins.addressing == m6502::Addressing::immediate && ins.immediate == 0x42,
                "LDA #imm decoded incorrectly");
        memory.bytes = {0x8D, 0x34, 0x12};
        ins = m.decode(0);
        require(ins.mnemonic == "STA" && ins.length == 3 && ins.cycles == 4 && ins.target == 0x1234 &&
                    ins.writes_memory && !ins.reads_memory,
                "STA absolute decoded incorrectly");
        memory.bytes = {0x4C, 0x00, 0x80};
        ins = m.decode(0);
        require(ins.mnemonic == "JMP" && ins.flow == m6502::Flow::jump && ins.target == 0x8000,
                "JMP absolute flow incorrect");
        memory.bytes = {0xD0, 0xFC};
        ins = m.decode(0);
        require(ins.mnemonic == "BNE" && ins.flow == m6502::Flow::branch && ins.conditional &&
                    ins.cycles == 2 && ins.cycles_page_cross == 1 && ins.target == 0xFFFE,
                "BNE relative target incorrect"); /* 0 + 2 - 4 wraps to 0xFFFE */
        memory.bytes = {0x20, 0xCD, 0xAB};
        ins = m.decode(0);
        require(ins.mnemonic == "JSR" && ins.flow == m6502::Flow::call && ins.target == 0xABCD,
                "JSR flow incorrect");
        memory.bytes = {0x02}; /* an illegal opcode: flagged, never named */
        ins = m.decode(0);
        require(ins.undocumented && ins.mnemonic[0] == '*' && ins.length == 1,
                "Illegal opcode must stay flagged");
        memory.bytes = {0x80, 0x00}; /* the multi-byte illegal NOPs align a sweep */
        ins = m.decode(0);
        require(ins.undocumented && ins.length == 2, "Illegal NOP #nn length wrong");
        memory.bytes = {0x1C, 0, 0}; /* NOP nnnn,X */
        ins = m.decode(0);
        require(ins.undocumented && ins.length == 3, "Illegal NOP nnnn,X length wrong");
        unsigned documented = 0, jumps = 0;
        for (unsigned opcode = 0; opcode < 256; opcode++) {
            memory.bytes = {static_cast<uint8_t>(opcode), 0, 0, 0};
            const auto entry = m.decode(0);
            require(entry.length >= 1 && entry.length <= 3 && entry.cycles >= 2, "6502 table broken");
            if (!entry.undocumented) documented++;
            if (entry.flow == m6502::Flow::jump) jumps++;
        }
        require(documented == 151, "the 6502 table must hold the 151 documented opcodes");
        require(jumps == 2, "two documented jumps (JMP abs, JMP ind)");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
