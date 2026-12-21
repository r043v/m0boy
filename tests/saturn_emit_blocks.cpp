#include "../recompiler/src/saturn_blocks.h"
#include <fstream>

int main(int argc, char **argv) {
    if (argc != 2) return 1;
    std::vector<std::string> rows = {
        "0001000006002000e00a301c40006203000b000900090009",
        "0001000006003102431089026020201889fa000900090009",
        "0001000006003000431089026020201889fa000900090009"
    };
    std::ofstream out(argv[1]);
    saturn_blocks::emit(out, rows);
    out.close();
    return !out;
}
