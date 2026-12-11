// Processes, the same on Linux and Windows: what the build driver, the target unpacking and the library entry
// points use instead of fork/exec/popen/setenv/readlink spelled per system.
#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace m0proc {

struct Spec {
    std::vector<std::string> argv;       // argv[0] is looked up in PATH when it has no directory
    std::filesystem::path cwd;           // empty: inherited
    std::filesystem::path log;           // stdout and stderr go to this file
    bool quiet = false;                  // stdout and stderr dropped (no log)
};

// Runs the program and waits for it; its stdout is appended to *capture when given (stderr stays the caller's).
// Returns the exit status, 127 when it cannot start, 128 when it did not exit normally.
int run(const Spec& spec, std::string* capture = nullptr);

// Runs fn(argc, argv) in a process of its own (the generators keep process-wide state and may exit()): a fork on
// POSIX, the same executable started again with `--m0recomp-child` on Windows (see m0recomp_child).
int run_in_child(int (*fn)(int, char**), const std::string& label, const std::vector<std::string>& args, std::string* capture);

std::filesystem::path self_exe();
inline std::filesystem::path self_dir() { return self_exe().parent_path(); }
bool runnable(const std::filesystem::path& p);
std::filesystem::path on_path(const std::string& name);   // `.exe` is added on Windows
void set_env(const char* name, const std::string& value, bool overwrite = true);
int process_id();
char path_separator();                                      // the PATH separator
std::string exe_name(const std::string& base);             // base + ".exe" on Windows

}  // namespace m0proc

// The hosts call this first in main(): when the process was started by run_in_child it runs the entry point and returns
// its status, otherwise -1.
extern "C" int m0recomp_child(int argc, char** argv);
