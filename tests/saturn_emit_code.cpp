// Writes the recompiled code of a deepeel Saturn coverage v1 profile (the saturn_code.inc of a Saturn
// project) from the same emitter m0recomp uses, so the tests compile what the generator writes.
#include "../recompiler/src/saturn_code.h"
#include <fstream>
#include <iostream>

int main(int argc, char **argv) {
    if (argc < 2 || argc > 3) {
        std::cerr << "usage: saturn_emit_code ROWS_FILE [OUT]\n";
        return 1;
    }
    std::ifstream input(argv[1]);
    std::string error;
    const std::vector<saturn_code::Row> rows = saturn_code::parse(input, error);
    if (!error.empty()) {
        std::cerr << argv[1] << ": " << error << "\n";
        return 1;
    }
    const saturn_code::Stats stats = saturn_code::stats(rows);
    if (argc == 3) {
        std::ofstream out(argv[2]);
        saturn_code::emit(out, rows);
        out.close();
        if (!out) {
            std::cerr << argv[2] << ": cannot write\n";
            return 1;
        }
    } else saturn_code::emit(std::cout, rows);
    std::cerr << "runs " << stats.runs << ", instructions " << stats.instructions << ", entries " << stats.entries << "\n";
    return 0;
}
