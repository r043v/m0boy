// Direct build of a generated project: the C compiler and nothing else (no CMake, no Ninja).
//
// A generator writes `m0boy.build` next to the project's CMakeLists.txt.  The format is one directive per line,
// '#' starts a comment, paths are relative to the project:
//
//   exe NAME            starts a program (everything below applies to it until the next `exe`)
//   std c11             C standard (default c11)            cxxstd c++17   C++ standard (default c++17)
//   inc DIR             include directory                   def NAME[=VALUE]   preprocessor definition
//   flags FLAG...       compile flags for every source      opt FLAG...    compile flags for the sources that follow
//                       (`opt` alone ends them)             olevel N       -ON for the sources that follow (default 3)
//   src FILE...         sources (.c, .cpp, .cc)             glob DIR/*.EXT   sources of a directory (omit SUBSTR skips)
//   needs WHAT... / end   an optional block: vulkan, glslang, header:NAME; dropped when one is missing
//   ldflags FLAG...     link flags                          lib NAME            -lNAME
//   sdl2           SDL2 headers and libraries
//   strip               link with -s                        lto off        no link-time optimisation for this program
//
// The programs end up in the build directory, the objects in <build>/obj/<program>/.
#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace m0build {

struct DirectOptions {
    unsigned jobs = 1;
    bool lto = true;                 // overridden by `lto off`
    std::string arch = "auto";       // auto, off or a -march value
    std::string pgo = "off";         // off, generate or use
    std::filesystem::path pgo_dir;   // profile directory (pgo != off)
    std::filesystem::path build_dir; // where the programs and objects go
    bool quiet = true;               // compiler lines are not echoed
};

// True when the project has a manifest and a C compiler is found (M0BOY_CC, a toolchain next to the executable, PATH).
bool direct_possible(const std::filesystem::path& project);
// The programs the manifest builds, by name, without building.
std::vector<std::string> direct_programs(const std::filesystem::path& project);
// Builds every program; returns their paths.  Throws std::runtime_error with the compiler's output on failure.
std::vector<std::filesystem::path> direct_build(const std::filesystem::path& project, const DirectOptions& options);
// Runs a program (the training run), output to the log file; returns its exit status.
int direct_run(const std::filesystem::path& program, const std::vector<std::string>& args,
               const std::filesystem::path& cwd, const std::filesystem::path& log);

}  // namespace m0build
