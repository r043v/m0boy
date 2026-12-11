// The copy of targets/ carried inside libm0recomp, unpacked once per version
// under the user's cache.
#include "embedded_targets.h"
#include <cstdlib>
#include <fstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

extern const char M0BOY_TARGETS_KEY[];
extern const unsigned char M0BOY_TARGETS[];
extern const unsigned long M0BOY_TARGETS_SIZE;

namespace fs = std::filesystem;

namespace m0boy {
namespace {
bool unpack(const fs::path& into) {
    const fs::path archive = into / "targets.tar.gz";
    std::ofstream out(archive, std::ios::binary);
    out.write(reinterpret_cast<const char*>(M0BOY_TARGETS), static_cast<std::streamsize>(M0BOY_TARGETS_SIZE));
    out.close();
    if (!out) return false;
    const pid_t child = fork();
    if (child == 0) {
        if (chdir(into.c_str()) == 0) execlp("cmake", "cmake", "-E", "tar", "xzf", "targets.tar.gz", (char*)nullptr);
        _exit(127);
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child) return false;
    std::error_code error;
    fs::remove(archive, error);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
}  // namespace

fs::path embedded_targets_dir() {
    const char* cache = std::getenv("XDG_CACHE_HOME");
    const char* home = std::getenv("HOME");
    if ((!cache || !*cache) && (!home || !*home)) return {};
    const fs::path base = (cache && *cache ? fs::path(cache) : fs::path(home) / ".cache") / "m0boy";
    const fs::path dir = base / (std::string("src-") + M0BOY_TARGETS_KEY);
    std::error_code error;
    if (fs::is_directory(dir / "targets", error)) return dir / "targets";
    // unpack aside and rename: two builds started together never see half a tree
    const fs::path partial = dir.string() + "." + std::to_string(getpid());
    fs::create_directories(partial, error);
    if (error || !unpack(partial)) return {};
    fs::rename(partial, dir, error);
    if (error) fs::remove_all(partial, error);
    return fs::is_directory(dir / "targets", error) ? dir / "targets" : fs::path();
}
}  // namespace m0boy
