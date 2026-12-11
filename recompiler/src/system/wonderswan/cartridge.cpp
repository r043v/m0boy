/* WonderSwan cartridge inspection.  The last 16 bytes are the footer: a far
 * jump to the entry (0xEA), the maintenance and developer ids, the colour
 * flag (-9), the cartridge number, the version, the size code (-6), the save
 * device (-5), the flags (-4), the mapper (-3) and the checksum. */
#include "m0boy/ws_generator.h"
#include <fstream>
#include <sstream>

namespace m0boy::wonderswan {

std::optional<CartridgeInfo> inspect(const std::filesystem::path& path, std::string& error) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "Cannot open " + path.string();
        return std::nullopt;
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();
    const std::string data = buffer.str();
    if (data.size() < 0x10000 || data.size() % 0x10000 || data.size() > 64u * 1024 * 1024) {
        error = path.string() + ": a WonderSwan cartridge is a whole number of 64 KiB banks (" +
                std::to_string(data.size()) + " bytes)";
        return std::nullopt;
    }
    const auto* tail = reinterpret_cast<const uint8_t*>(data.data()) + data.size() - 16;
    if (tail[0] != 0xEA) {
        error = path.string() + ": the footer does not start with a far jump (0xEA)";
        return std::nullopt;
    }
    CartridgeInfo info;
    info.system = SystemId::wonderswan;
    info.title = path.stem().string();
    info.rom_bytes = data.size();
    static const size_t sram[] = {0, 8, 32, 128, 256, 512};
    const uint8_t save = tail[11];
    info.cartridge_ram_bytes = save >= 1 && save <= 5 ? sram[save] * 1024 : 0;
    info.mapper = tail[13] ? "2003" : "2001";
    info.colour = tail[7] != 0;
    return info;
}

} // namespace m0boy::wonderswan
