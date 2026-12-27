/* DOS program inspection.  The recompiler handles flat LE/DPMI images: an MZ
 * file whose new-header pointer names an "LE" header.  Other MZ/COM files
 * remain explorable by deepeel's real-mode DOS profile but have no flat
 * image to translate. */
#include "m0boy/dos_generator.h"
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
    if (data.size() < 64 || data.size() > 32u * 1024 * 1024) {
        error = path.string() + ": a DOS program is 64 bytes to 32 MiB (" +
                std::to_string(data.size()) + " bytes)";
        return std::nullopt;
    }
    const auto *bytes = reinterpret_cast<const uint8_t *>(data.data());
    if (bytes[0] != 'M' || bytes[1] != 'Z') {
        error = path.string() + ": not an MZ executable";
        return std::nullopt;
    }
    const uint32_t header = le32(bytes + 60);
    if (header > data.size() || data.size() - header < 0x84 ||
        data.compare(header, 4, "LE\0\0", 4) != 0) {
        error = path.string() + ": not a flat LE/DPMI image (MZ with an LE header)";
        return std::nullopt;
    }
    CartridgeInfo info;
    info.system = SystemId::dos;
    info.title = path.stem().string();
    info.rom_bytes = data.size();
    info.cartridge_ram_bytes = 0;
    info.mapper = "LE";
    return info;
}

} // namespace m0boy::dos
