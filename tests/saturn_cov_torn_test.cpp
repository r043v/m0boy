// A coverage read while a run still writes it: the unfinished end is left, the rest is taken.
#include "saturn_code.h"
#include <cstdio>
#include <sstream>

int main() {
    const std::string head = "# deepeel saturn coverage v1: bank offset flags hits @address ~context\n";
    const std::string row = "1800 2e00 21 1 @06002e00 ~a00e0009466f7220 ~4a4150414e2e2020\n";
    const std::string torn[] = {row.substr(0, 20), std::string(64, '\0'), std::string(64, '\0') + "\n", "1800 2e02 21 1 @06002e02 ~0009"};
    for (const std::string& tail : torn) {
        std::istringstream in(head + row + tail);
        std::string error;
        const auto rows = saturn_code::parse(in, error);
        if (!error.empty() || rows.size() != 1) {
            std::fprintf(stderr, "torn tail of %zu bytes: %zu rows, %s\n", tail.size(), rows.size(), error.c_str());
            return 1;
        }
    }
    return 0;
}
