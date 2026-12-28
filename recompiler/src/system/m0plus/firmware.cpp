#include "m0boy/system.h"
#include "../../../../targets/m0plus/runtime/m0_pop.h"

#include <fstream>
#include <iterator>
#include <vector>

namespace m0boy::m0plus {
std::vector<uint8_t> read_firmware(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    if (!bytes.empty())
        bytes.erase(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(m0_pop_offset(bytes.data(), bytes.size())));
    return bytes;
}

namespace {
std::optional<CartridgeInfo> inspect(const std::filesystem::path& path,
                                     SystemId system, uint32_t flash_base,
                                     uint32_t flash_end, uint32_t ram_base,
                                     std::string& error) {
    const std::vector<uint8_t> image = read_firmware(path);
    const size_t size = image.size();
    if (!size) {
        error = "Cannot read M0+ firmware: " + path.string();
        return std::nullopt;
    }
    if (size < 8 || size > flash_end - flash_base) {
        error = "M0+ firmware must contain a vector table and fit below the loader";
        return std::nullopt;
    }
    const uint32_t sp = m0_pop_word(image.data());
    const uint32_t reset = m0_pop_word(image.data() + 4);
    if ((sp & 3u) || sp <= ram_base || sp > ram_base + 32768u) {
        error = "M0+ firmware has an invalid initial stack pointer";
        return std::nullopt;
    }
    if (!(reset & 1u) || (reset & ~1u) < flash_base + 8u ||
        uint64_t(reset & ~1u) + 2u > uint64_t(flash_base) + size) {
        error = "M0+ firmware has a reset vector outside the image or without the Thumb bit";
        return std::nullopt;
    }
    error.clear();
    return CartridgeInfo{system, path.stem().string(), size, 0, "firmware image"};
}
} // namespace

std::optional<CartridgeInfo> inspect_meta(const std::filesystem::path& path, std::string& error) {
    return inspect(path, SystemId::meta, 0x4000, 0x40000, 0x20000000, error);
}

std::optional<CartridgeInfo> inspect_pokitto(const std::filesystem::path& path, std::string& error) {
    return inspect(path, SystemId::pokitto, 0, 0x39000, 0x10000000, error);
}
} // namespace m0boy::m0plus
