// The copy of targets/ carried inside libm0recomp, unpacked once per version
// under the user's cache.
#include "embedded_targets.h"
#include <cstdlib>
#include <fstream>
#include <string>
#include <zlib.h>
#include <cstring>
#include "proc.h"

extern const char M0BOY_TARGETS_KEY[];
extern const unsigned char M0BOY_TARGETS[];
extern const unsigned long M0BOY_TARGETS_SIZE;

namespace fs = std::filesystem;

namespace m0boy {
namespace {
// A gzip'd ustar archive (what embed_targets.cmake packs) read with zlib: no `cmake -E tar` needed.
bool unpack(const fs::path& into) {
    const unsigned char* bytes = M0BOY_TARGETS;
    const fs::path archive = into / "targets.tar.gz";
    {
        std::ofstream out(archive, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes), static_cast<std::streamsize>(M0BOY_TARGETS_SIZE));
        if (!out) return false;
    }
    gzFile gz = gzopen(archive.string().c_str(), "rb");
    if (!gz) return false;
    bool ok = true;
    std::string long_name;
    for (;;) {
        char head[512];
        const int got = gzread(gz, head, 512);
        if (got != 512) { ok = got == 0; break; }
        if (head[0] == 0) break;   // the end marker
        std::string name(head, strnlen(head, 100));
        if (std::memcmp(head + 257, "ustar", 5) == 0 && head[345]) name = std::string(head + 345, strnlen(head + 345, 155)) + "/" + name;
        if (!long_name.empty()) { name = long_name; long_name.clear(); }
        const unsigned long size = std::strtoul(std::string(head + 124, 12).c_str(), nullptr, 8);
        const char type = head[156];
        std::string data(size, '\0');
        const unsigned long padded = (size + 511) / 512 * 512;
        if (padded) {
            std::string block(padded, '\0');
            if (gzread(gz, block.data(), (unsigned)padded) != (int)padded) { ok = false; break; }
            data.assign(block, 0, size);
        }
        if (type == 'L') { long_name.assign(data.c_str()); continue; }   // GNU long name
        if (type == 'x' || type == 'g') continue;                        // pax headers: names are plain here
        if (name.compare(0, 2, "./") == 0) name.erase(0, 2);
        if (name.empty() || name.find("..") != std::string::npos) continue;
        const fs::path target = into / name;
        std::error_code ec;
        if (type == '5') { fs::create_directories(target, ec); continue; }
        if (type != '0' && type != 0) continue;
        fs::create_directories(target.parent_path(), ec);
        std::ofstream out(target, std::ios::binary);
        out.write(data.data(), static_cast<std::streamsize>(size));
        if (!out) { ok = false; break; }
    }
    gzclose(gz);
    std::error_code error;
    fs::remove(archive, error);
    return ok;
}
}  // namespace

fs::path embedded_targets_dir() {
    const char* cache = std::getenv("XDG_CACHE_HOME");
    const char* home = std::getenv("HOME");
    if (!home || !*home) home = std::getenv("USERPROFILE");
    const char* local = std::getenv("LOCALAPPDATA");   // Windows
    if ((!cache || !*cache) && (!home || !*home) && (!local || !*local)) return {};
    const fs::path base = (cache && *cache ? fs::path(cache) : local && *local ? fs::path(local) : fs::path(home) / ".cache") / "m0boy";
    const fs::path dir = base / (std::string("src-") + M0BOY_TARGETS_KEY);
    std::error_code error;
    if (fs::is_directory(dir / "targets", error)) return dir / "targets";
    // unpack aside and rename: two builds started together never see half a tree
    const fs::path partial = dir.string() + "." + std::to_string(m0proc::process_id());
    fs::create_directories(partial, error);
    if (error || !unpack(partial)) return {};
    fs::rename(partial, dir, error);
    if (error) fs::remove_all(partial, error);
    return fs::is_directory(dir / "targets", error) ? dir / "targets" : fs::path();
}
}  // namespace m0boy
