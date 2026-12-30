/* DOS program inspection: a flat LE/DPMI image (an MZ file whose new-header
 * pointer names an "LE" header), a real-mode MZ executable, or a COM file
 * (by its extension). */
#include "m0boy/dos_generator.h"
#include <cctype>
#include <fstream>
#include <sstream>

namespace m0boy::dos {
namespace {
uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
} // namespace

std::optional<CartridgeInfo> inspect(const std::filesystem::path& path, std::string& error) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "Cannot open " + path.string();
        return std::nullopt;
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();
    const std::string data = buffer.str();
    std::string ext = path.extension().string();
    for (char &c : ext) c = (char)std::tolower((unsigned char)c);
    const bool com = ext == ".com";
    if (data.size() < (com ? 1u : 28u) || data.size() > 32u * 1024 * 1024) {
        error = path.string() + ": not a DOS program size (" + std::to_string(data.size()) + " bytes)";
        return std::nullopt;
    }
    const auto *bytes = reinterpret_cast<const uint8_t *>(data.data());
    const char *mapper = "COM";
    if (data.size() >= 2 && bytes[0] == 'M' && bytes[1] == 'Z') {
        const uint32_t header = data.size() >= 64 ? le32(bytes + 60) : 0;
        const bool le = header && header <= data.size() && data.size() - header >= 0x84 &&
                        data.compare(header, 4, "LE\0\0", 4) == 0;
        mapper = le ? "LE" : "MZ";
    } else if (!com) {
        error = path.string() + ": not an MZ executable nor a .com file";
        return std::nullopt;
    }
    CartridgeInfo info;
    info.system = SystemId::dos;
    info.title = path.stem().string();
    info.rom_bytes = data.size();
    info.cartridge_ram_bytes = 0;
    info.mapper = mapper;
    return info;
}

} // namespace m0boy::dos
