// Process helpers shared by the build library and the m0boy front end.
#pragma once
#include "m0boy/build.h"

#include <filesystem>
#include <string>
#include <vector>

namespace m0build {
namespace fs = std::filesystem;
using EntryFn = int (*)(int, char**);

[[noreturn]] void die(const std::string& m);
void say(const std::string& m);
int run(const std::vector<std::string>& args, std::string* capture = nullptr, bool quiet = false);
// A library entry point (m0recomp_main, deepeel_main) in a forked child.
int run_fn(EntryFn fn, const std::string& label, std::vector<std::string> args, std::string* capture = nullptr);
bool executable(const fs::path& p);
fs::path find_tool(const char* name, const char* env);
}
