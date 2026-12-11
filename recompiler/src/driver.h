// Process helpers shared by the build library and the m0boy front end.
#pragma once
#include "m0boy/build.h"

#include <filesystem>
#include <string>
#include <vector>

namespace m0build {
namespace fs = std::filesystem;

[[noreturn]] void die(const std::string& m);
void say(const std::string& m);
int run(const std::vector<std::string>& args, std::string* capture = nullptr, bool quiet = false);
bool executable(const fs::path& p);
fs::path find_tool(const char* name, const char* env);
}
