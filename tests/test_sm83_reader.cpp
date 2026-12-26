// This target links only the CPU library: no GB cartridge parser or mapper.
#include "recompiler/cpu/sm83/sm83.h"
#include <array>
#include <iostream>

struct Reader : m0boy::ByteReader {
    uint8_t read_banked(m0boy::BankId bank, uint16_t address) const override {
        // LD A,n; CB BIT 7,A; JR NZ,-6. Distinct banks test read routing.
        constexpr std::array<uint8_t, 6> bytes{0x3e, 0x42, 0xcb, 0x7f, 0x20, 0xfa};
        return bank == 7 && address < bytes.size() ? bytes[address] : 0;
    }
};

int main() {
    Reader memory;
    using m0recomp::sm83::decode;
    const auto load = decode(memory, 0, 7);
    const auto bit = decode(memory, 2, 7);
    const auto branch = decode(memory, 4, 7);
    const auto other_bank = decode(memory, 0, 0);
    if (load.disassemble() != "LD A,$42" || load.length != 2 || load.cycles != 8 ||
        bit.disassemble() != "BIT 7,A" || bit.length != 2 ||
        branch.disassemble() != "JR NZ,-6" || branch.cycles != 8 || branch.cycles_taken != 12 ||
        other_bank.disassemble() != "NOP") {
        std::cerr << "SM83 byte-reader decoding mismatch\n";
        return 1;
    }
}
