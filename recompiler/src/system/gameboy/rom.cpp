#include "recompiler/rom.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <iterator>

namespace m0recomp {
namespace {

constexpr CartridgeType cartridge_types[] = {
    {0x00, 0, false, false, false, "ROM ONLY"},
    {0x01, 1, false, false, false, "MBC1"},
    {0x02, 1, true, false, false, "MBC1+RAM"},
    {0x03, 1, true, true, false, "MBC1+RAM+BATTERY"},
    {0x05, 2, true, false, false, "MBC2"},
    {0x06, 2, true, true, false, "MBC2+BATTERY"},
    {0x08, 0, true, false, false, "ROM+RAM"},
    {0x09, 0, true, true, false, "ROM+RAM+BATTERY"},
    {0x0b, -1, false, false, false, "MMM01"},
    {0x0c, -1, true, false, false, "MMM01+RAM"},
    {0x0d, -1, true, true, false, "MMM01+RAM+BATTERY"},
    {0x0f, 3, false, true, true, "MBC3+TIMER+BATTERY"},
    {0x10, 3, true, true, true, "MBC3+TIMER+RAM+BATTERY"},
    {0x11, 3, false, false, false, "MBC3"},
    {0x12, 3, true, false, false, "MBC3+RAM"},
    {0x13, 3, true, true, false, "MBC3+RAM+BATTERY"},
    {0x19, 5, false, false, false, "MBC5"},
    {0x1a, 5, true, false, false, "MBC5+RAM"},
    {0x1b, 5, true, true, false, "MBC5+RAM+BATTERY"},
    {0x1c, 5, false, false, false, "MBC5+RUMBLE"},
    {0x1d, 5, true, false, false, "MBC5+RUMBLE+RAM"},
    {0x1e, 5, true, true, false, "MBC5+RUMBLE+RAM+BATTERY"},
    {0x20, -1, false, false, false, "MBC6"},
    {0x22, -1, true, true, false, "MBC7+SENSOR+RUMBLE+RAM+BATTERY"},
    {0xfc, -1, false, false, false, "POCKET CAMERA"},
    {0xfd, -1, false, false, false, "BANDAI TAMA5"},
    {0xfe, -1, false, false, false, "HuC3"},
    {0xff, -1, true, true, false, "HuC1+RAM+BATTERY"},
};
constexpr CartridgeType unknown_type = {0, -1, false, false, false, "UNKNOWN"};

constexpr std::array<uint8_t, 48> boot_logo = {
    0xce, 0xed, 0x66, 0x66, 0xcc, 0x0d, 0x00, 0x0b, 0x03, 0x73, 0x00, 0x83,
    0x00, 0x0c, 0x00, 0x0d, 0x00, 0x08, 0x11, 0x1f, 0x88, 0x89, 0x00, 0x0e,
    0xdc, 0xcc, 0x6e, 0xe6, 0xdd, 0xdd, 0xd9, 0x99, 0xbb, 0xbb, 0x67, 0x63,
    0x6e, 0x0e, 0xec, 0xcc, 0xdd, 0xdc, 0x99, 0x9f, 0xbb, 0xb9, 0x33, 0x3e,
};

uint16_t bank_count_of(uint8_t code) {
    if (code <= 8) return static_cast<uint16_t>(2u << code);
    switch (code) {
    case 0x52: return 72;
    case 0x53: return 80;
    case 0x54: return 96;
    default: return 0;
    }
}

size_t ram_size_of(uint8_t code) {
    constexpr size_t kib[] = {0, 2, 8, 32, 128, 64};
    return code < std::size(kib) ? kib[code] * 1024 : 0;
}

/* Fixed-width header text: ends at the first NUL, trailing spaces dropped. */
std::string field(const std::vector<uint8_t>& data, size_t at, size_t width) {
    const auto begin = data.begin() + static_cast<std::ptrdiff_t>(at);
    std::string text(begin, std::find(begin, begin + static_cast<std::ptrdiff_t>(width), 0));
    text.erase(text.find_last_not_of(' ') + 1);
    return text;
}

} // namespace

const CartridgeType& cartridge_type(uint8_t code) {
    for (const auto& type : cartridge_types)
        if (type.code == code) return type;
    return unknown_type;
}

std::optional<ROM> ROM::load(const std::filesystem::path& path) {
    ROM rom;
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        rom.error_ = "Failed to open file";
        return rom;
    }
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (!ec) rom.data_.resize(size);
    if (ec || !file.read(reinterpret_cast<char*>(rom.data_.data()), static_cast<std::streamsize>(size))) {
        rom.error_ = "Failed to read file";
        return rom;
    }
    rom.parse();
    return rom;
}

void ROM::parse() {
    if (data_.size() < header_end) {
        error_ = "File too small to be a valid ROM";
        return;
    }
    auto& h = header_;
    const uint8_t cgb = data_[0x143];
    h.is_cgb = cgb == 0x80 || cgb == 0xc0;
    h.is_cgb_only = cgb == 0xc0;
    /* CGB cartridges end the title early, the manufacturer code follows. */
    h.title = field(data_, 0x134, h.is_cgb ? 11 : 16);
    h.new_licensee_code = field(data_, 0x144, 2);
    h.is_sgb = data_[0x146] == 0x03;
    h.cart_type = data_[0x147];
    h.rom_banks = bank_count_of(data_[0x148]);
    /* MBC2 carries 512 half-bytes on chip, whatever $149 says. */
    h.ram_size_bytes = h.type().mbc == 2 ? 512 : ram_size_of(data_[0x149]);
    h.old_licensee_code = data_[0x14b];
    h.version = data_[0x14c];
    h.logo_valid = std::equal(boot_logo.begin(), boot_logo.end(), data_.begin() + 0x104);
    uint8_t checksum = 0;
    for (size_t i = 0x134; i <= 0x14c; ++i) checksum = static_cast<uint8_t>(checksum - data_[i] - 1);
    h.header_checksum_valid = checksum == data_[0x14d];

    if (data_.size() < size_t{h.rom_banks} * 0x4000) {
        error_ = "ROM size smaller than header indicates";
        return;
    }
    valid_ = true;
    if (!h.header_checksum_valid) error_ = "Invalid header checksum";
    else if (!h.logo_valid) error_ = "Invalid Nintendo logo (may be corrupted or not a GB ROM)";
}

uint8_t ROM::read_banked(BankId bank, uint16_t address) const {
    const size_t offset = size_t{bank} * 0x4000 + (address & 0x3fff);
    return address < 0x8000 && offset < data_.size() ? data_[offset] : 0xff;
}

void print_rom_info(const ROM& rom) {
    const auto& h = rom.header();
    std::printf("\nROM Information:\n");
    std::printf("  Title:        %s\n", h.title.c_str());
    std::printf("  MBC Type:     %s\n", h.type().name);
    std::printf("  ROM Size:     %u KB (%u banks)\n", h.rom_banks * 16u, unsigned{h.rom_banks});
    if (h.ram_size_bytes) std::printf("  RAM Size:     %zu KB\n", h.ram_size_bytes / 1024);
    std::printf("  CGB Support:  %s\n", h.is_cgb_only ? "CGB Only" : h.is_cgb ? "CGB Enhanced" : "DMG");
    if (h.is_sgb) std::printf("  SGB Support:  Yes\n");
    std::printf("  ROM Version:  %u\n", unsigned{h.version});
    std::printf("  Logo Valid:   %s\n", h.logo_valid ? "Yes" : "No");
    std::printf("  Checksum:     %s\n", h.header_checksum_valid ? "OK" : "FAIL");
    std::fflush(stdout);
}

} // namespace m0recomp
