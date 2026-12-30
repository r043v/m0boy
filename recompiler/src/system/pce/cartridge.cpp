#include "m0boy/system.h"
#include "../../../../targets/pce/runtime/huc6280.h"
#include <cstring>
#include <fstream>
#include <vector>

namespace m0boy::pce {

/* PC Engine HuCard images: usually raw (a multiple of 128 KiB, the CPU sees
 * the first 128 KiB unbanked and the rest through the HuC6280's TAM pages);
 * some collections prepend a 128-byte header — a file that is 128 bytes past
 * a multiple of 128 KiB carries one.  The format carries no title: the stem
 * of the file name is the best we have. */
bool is_cd_image(const uint8_t* data, size_t size) {
    size_t bytes = size;
    if (bytes % 2048 == 16 && !std::memcmp(data + bytes - 16, "DPPCECD1", 8)) bytes -= 16;
    return bytes >= 3 * 2048 && bytes % 2048 == 0 &&
           !std::memcmp(data + 2048 + 32, "PC Engine CD-ROM SYSTEM", 23);
}

std::optional<CartridgeInfo> inspect(const std::filesystem::path& path, std::string& error) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "Cannot read " + path.string();
        return std::nullopt;
    }
    file.seekg(0, std::ios::end);
    const size_t file_bytes = size_t(file.tellg());
    if (file_bytes < 0x2000) {
        error = "PC Engine image too small: " + path.string();
        return std::nullopt;
    }
    std::vector<uint8_t> raw(file_bytes);
    file.seekg(0);
    file.read(reinterpret_cast<char*>(raw.data()), std::streamsize(file_bytes));
    const bool cd = size_t(file.gcount()) == file_bytes && is_cd_image(raw.data(), raw.size());
    const size_t header = cd ? 0 : pce_header_bytes(file_bytes);
    const size_t rom_bytes = file_bytes - header;
    if (rom_bytes < 0x2000) {
        error = "PC Engine image too small: " + path.string();
        return std::nullopt;
    }
    CartridgeInfo cartridge;
    cartridge.system = SystemId::pce;
    cartridge.title = path.stem().string();
    cartridge.rom_bytes = rom_bytes;
    cartridge.cartridge_ram_bytes = 0;
    cartridge.mapper = cd ? "CD-ROM2" : rom_bytes > 0x20000 ? "banked (TAM)" : "unbanked";
    return cartridge;
}
} // namespace m0boy::pce
