#pragma once
/**
 * @file gp32_aot.h
 * @brief Static recompilation of a GP32 application from a deepeel coverage map, in C++ (no Python).
 *
 * Every covered instruction becomes C code specialized for its opcode: the generated files include the
 * interpreter (arm920t.c) and the compiler folds the decoding away.  The pages are spread over
 * OUTPUT.partNNN.c files, which bounds the memory one compilation needs.  Each instruction still fetches its
 * opcode and compares it with the recompiled one, so patched, unpacked or uncovered code runs in the
 * interpreter with the same behaviour.  This is the default mode of targets/gp32/runtime/recompile.py.
 */
#include <string>

namespace m0boy {

struct Gp32AotStats {
    unsigned arm = 0, thumb = 0, parts = 0;
};

/** Writes `output` (the main file) and its `.partNNN.c` files; false with `error` set on failure. */
bool gp32_recompile(const std::string& map_path, const std::string& image_path, const std::string& output,
                    Gp32AotStats& stats, std::string& error);

} // namespace m0boy
