#include "m0boy/system.h"
#include "saturn_image.h"

#include <cstring>
#include <fstream>

namespace m0boy::saturn {

bool has_header(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    for (const std::streamoff offset : {0, 16, 24}) {
        char header[16];
        file.clear();
        if (file.seekg(offset) && file.read(header, sizeof header) &&
            std::memcmp(header, "SEGA SEGASATURN ", sizeof header) == 0) return true;
    }
    return false;
}

std::optional<CartridgeInfo> inspect(const std::filesystem::path& path, std::string& error)
{
    SaturnImage image{};
    char reason[512];
    const std::string filename = path.string();
    if (!saturn_image_open(&image, filename.c_str(), 0, 0, reason, sizeof reason)) {
        error = reason;
        return std::nullopt;
    }
    const char* title_ptr = reinterpret_cast<const char*>(image.bytes + SATURN_IP - image.base + 0x60);
    std::string title(title_ptr, 0x70);
    saturn_image_close(&image);
    const auto end = title.find_last_not_of(std::string_view(" \0", 2));
    title.erase(end == std::string::npos ? 0 : end + 1);
    std::error_code ec;
    auto size = std::filesystem::file_size(path, ec);
    if (ec || size > SIZE_MAX) {
        error = "Cannot determine Saturn image size";
        return std::nullopt;
    }
    return CartridgeInfo{SystemId::saturn, title, static_cast<size_t>(size), 0, "CD-ROM"};
}

} // namespace m0boy::saturn
