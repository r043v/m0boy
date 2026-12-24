#include "m0boy/system.h"

#include <array>
#include <fstream>

namespace m0boy::gp32 {

namespace {

// A GXB is the raw memory image: a branch over the header, then the load
// address, the end of the read-only part, the start and the end of the bss.
template <typename Word>
bool is_program(const Word& word, uint64_t size) {
    constexpr uint32_t base = 0x0c000000, ram = 8 * 1024 * 1024, header = 28;
    if (size > ram || word(4) != base || (word(0) & 0xff000000u) != 0xea000000u)
        return false;
    const uint32_t target = 8 + ((word(0) & 0xffffffu) << 2);
    const uint32_t code_end = word(8), bss = word(12), end = word(16);
    return target >= header && target <= size - 4 && code_end >= base &&
           code_end - base <= size && bss >= code_end && end >= bss && end <= base + ram;
}

} // namespace

std::optional<CartridgeInfo> inspect(const std::filesystem::path& path, std::string& error) {
    constexpr size_t info_size = 1108;
    constexpr size_t payload_offset = 12 + 32 + 32 + 16 + 1024;
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    std::ifstream file(path, std::ios::binary);
    std::array<uint8_t, payload_offset + 8> header{};
    file.read(reinterpret_cast<char*>(header.data()), header.size());
    if (ec || file.gcount() < 28) { // a bare program may be shorter than the FXE header
        error = "Cannot read GP32 application header";
        return std::nullopt;
    }

    const auto le32 = [&](size_t offset) {
        return uint32_t(header[offset]) | uint32_t(header[offset + 1]) << 8 |
               uint32_t(header[offset + 2]) << 16 | uint32_t(header[offset + 3]) << 24;
    };
    // Neither a bare program nor a package names itself: the file name does.
    const auto named = [&](const char* kind) {
        return CartridgeInfo{SystemId::gp32, path.stem().string(), static_cast<size_t>(size), 0, kind};
    };
    if (is_program(le32, size))
        return named("GXB");
    if (le32(0) == 0x204b505a) // "ZPK ": the runtime loader checks its contents
        return named("ZPK");

    const auto payload_size = le32(payload_offset);
    const auto key_size = le32(payload_offset + 4);
    if (size < header.size() || le32(0) != 0x20657866 || le32(8) != info_size || payload_size < 32 ||
        key_size == 0 || uint64_t(payload_size) + key_size > size - header.size()) {
        error = "Expected a GP32 FXE, GXB or ZPK application (invalid header or truncated payload)";
        return std::nullopt;
    }

    std::string title;
    for (size_t i = 12; i < 44 && header[i]; ++i)
        title += header[i] >= 32 && header[i] != 127 ? char(header[i]) : '?';
    if (title.empty())
        title = path.stem().string();

    return CartridgeInfo{SystemId::gp32, title, static_cast<size_t>(size), 0, "FXE"};
}

} // namespace m0boy::gp32
