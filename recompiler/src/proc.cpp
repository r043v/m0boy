#include <algorithm>
#include "proc.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "m0boy/m0recomp.h"

namespace fs = std::filesystem;

namespace m0proc {

#ifdef _WIN32
namespace {
std::string quote_arg(const std::string& a) {
    if (!a.empty() && a.find_first_of(" \t\"") == std::string::npos) return a;
    std::string out = "\"";
    for (size_t i = 0; i < a.size(); i++) {
        size_t slashes = 0;
        while (i < a.size() && a[i] == '\\') { slashes++; i++; }
        if (i == a.size()) { out.append(slashes * 2, '\\'); break; }
        if (a[i] == '"') { out.append(slashes * 2 + 1, '\\'); out += '"'; }
        else { out.append(slashes, '\\'); out += a[i]; }
    }
    return out + "\"";
}
}  // namespace

int run(const Spec& spec, std::string* capture) {
    std::string cmd;
    for (const auto& a : spec.argv) cmd += (cmd.empty() ? "" : " ") + quote_arg(a);
    std::vector<char> line(cmd.begin(), cmd.end());
    line.push_back(0);
    SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, TRUE};
    HANDLE out = INVALID_HANDLE_VALUE, read_end = nullptr;
    if (!spec.log.empty()) out = CreateFileA(spec.log.string().c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    else if (spec.quiet) out = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    else if (capture) {
        if (!CreatePipe(&read_end, &out, &sa, 0)) return 127;
        SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);
    }
    STARTUPINFOA si = {};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = out != INVALID_HANDLE_VALUE ? out : GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = (capture && !spec.quiet && spec.log.empty()) || out == INVALID_HANDLE_VALUE ? GetStdHandle(STD_ERROR_HANDLE) : out;
    PROCESS_INFORMATION pi = {};
    const std::string dir = spec.cwd.empty() ? std::string() : spec.cwd.string();
    const BOOL ok = CreateProcessA(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, dir.empty() ? nullptr : dir.c_str(), &si, &pi);
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    if (!ok) { if (read_end) CloseHandle(read_end); return 127; }
    if (read_end) {
        char buf[4096];
        DWORD n;
        while (ReadFile(read_end, buf, sizeof buf, &n, nullptr) && n) capture->append(buf, n);
        CloseHandle(read_end);
        // text-mode children write CRLF; callers parse lines, so hand them LF only
        capture->erase(std::remove(capture->begin(), capture->end(), '\r'), capture->end());
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 128;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)code;
}

int run_in_child(int (*fn)(int, char**), const std::string& label, const std::vector<std::string>& args, std::string* capture) {
    (void)fn;   // always m0recomp_main: the child starts it by name
    Spec s;
    s.argv = {self_exe().string(), "--m0recomp-child", label};
    s.argv.insert(s.argv.end(), args.begin(), args.end());
    return run(s, capture);
}

fs::path self_exe() {
    char buf[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameA(nullptr, buf, sizeof buf);
    return n ? fs::path(std::string(buf, n)) : fs::path();
}

bool runnable(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec);
}

void set_env(const char* name, const std::string& value, bool overwrite) {
    if (!overwrite && getenv(name)) return;
    _putenv_s(name, value.c_str());
}
std::string exe_name(const std::string& base) { return base + ".exe"; }
char path_separator() { return ';'; }
int process_id() { return (int)GetCurrentProcessId(); }
#else
int run(const Spec& spec, std::string* capture) {
    std::vector<char*> av;
    for (const auto& a : spec.argv) av.push_back(const_cast<char*>(a.c_str()));
    av.push_back(nullptr);
    int pipefd[2] = {-1, -1};
    const bool to_pipe = capture && spec.log.empty() && !spec.quiet;
    if (to_pipe && pipe(pipefd) != 0) return 127;
    fflush(nullptr);
    const pid_t pid = fork();
    if (pid < 0) return 127;
    if (pid == 0) {
        if (to_pipe) { dup2(pipefd[1], 1); close(pipefd[0]); close(pipefd[1]); }
        else if (!spec.log.empty() || spec.quiet) {
            const int fd = open(spec.log.empty() ? "/dev/null" : spec.log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
        }
        if (!spec.cwd.empty() && chdir(spec.cwd.c_str()) != 0) _exit(127);
        execvp(av[0], av.data());
        _exit(127);
    }
    if (to_pipe) {
        close(pipefd[1]);
        char buf[4096];
        ssize_t n;
        while ((n = read(pipefd[0], buf, sizeof buf)) > 0) capture->append(buf, (size_t)n);
        close(pipefd[0]);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
}

int run_in_child(int (*fn)(int, char**), const std::string& label, const std::vector<std::string>& args, std::string* capture) {
    std::vector<std::string> all = args;
    all.insert(all.begin(), label);
    std::vector<char*> av;
    for (auto& a : all) av.push_back(const_cast<char*>(a.c_str()));
    av.push_back(nullptr);
    int pipefd[2] = {-1, -1};
    if (capture && pipe(pipefd) != 0) return 127;
    fflush(nullptr);
    const pid_t pid = fork();
    if (pid < 0) return 127;
    if (pid == 0) {
        if (capture) { dup2(pipefd[1], 1); close(pipefd[0]); close(pipefd[1]); }
        const int rc = fn((int)all.size(), av.data());
        fflush(nullptr);
        _exit(rc);
    }
    if (capture) {
        close(pipefd[1]);
        char buf[4096];
        ssize_t n;
        while ((n = read(pipefd[0], buf, sizeof buf)) > 0) capture->append(buf, (size_t)n);
        close(pipefd[0]);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
}

fs::path self_exe() {
    std::error_code ec;
    const fs::path p = fs::read_symlink("/proc/self/exe", ec);
    return ec ? fs::path() : p;
}

bool runnable(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec) && access(p.string().c_str(), X_OK) == 0;
}

void set_env(const char* name, const std::string& value, bool overwrite) { setenv(name, value.c_str(), overwrite ? 1 : 0); }
std::string exe_name(const std::string& base) { return base; }
char path_separator() { return ':'; }
int process_id() { return (int)getpid(); }
#endif

fs::path on_path(const std::string& name) {
    if (const char* path = getenv("PATH")) {
        std::stringstream ss(path);
        std::string d;
        while (std::getline(ss, d, path_separator()))
            if (!d.empty() && runnable(fs::path(d) / exe_name(name))) return fs::path(d) / exe_name(name);
    }
    return {};
}

}  // namespace m0proc

extern "C" int m0recomp_child(int argc, char** argv) {
    if (argc < 3 || std::strcmp(argv[1], "--m0recomp-child") != 0) return -1;
    return m0recomp_main(argc - 2, argv + 2);
}
