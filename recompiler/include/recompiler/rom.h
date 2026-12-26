#pragma once
// Game Boy cartridge image and header (layout: Pan Docs, "The Cartridge Header").
#include "m0boy/memory.h"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace m0recomp {

using m0boy::BankId;

/* What the byte at $147 says the cartridge holds. */
struct CartridgeType {
    uint8_t code;
    int8_t mbc;  // mapper family the gbl runtime implements (0 = none), -1: unsupported
    bool ram, battery, rtc;
    const char* name;
};

const CartridgeType& cartridge_type(uint8_t code);

struct ROMHeader {
    std::string title;
    std::string new_licensee_code;
    uint8_t old_licensee_code = 0;
    uint8_t cart_type = 0;
    uint8_t version = 0;
    size_t ram_size_bytes = 0;   // cartridge RAM
    uint16_t rom_banks = 0;      // 16 KiB banks, 0 for an unknown size code
    bool is_cgb = false;         // $143 bit 7 set for the two CGB values
    bool is_cgb_only = false;
    bool is_sgb = false;
    bool logo_valid = false;
    bool header_checksum_valid = false;

    const CartridgeType& type() const { return cartridge_type(cart_type); }
};

class ROM : public m0boy::ByteReader {
public:
    static constexpr size_t header_end = 0x150;

    /* Always returns an image; check is_valid().  error() also reports the
     * checks a usable image fails (logo, header checksum). */
    static std::optional<ROM> load(const std::filesystem::path& path);

    const uint8_t* data() const { return data_.data(); }
    size_t size() const { return data_.size(); }
    uint8_t read_banked(BankId bank, uint16_t address) const override;

    const ROMHeader& header() const { return header_; }
    uint16_t bank_count() const { return header_.rom_banks; }
    bool is_valid() const { return valid_; }
    const std::string& error() const { return error_; }

private:
    void parse();

    std::vector<uint8_t> data_;
    ROMHeader header_;
    bool valid_ = false;
    std::string error_;
};

void print_rom_info(const ROM& rom);

} // namespace m0recomp
