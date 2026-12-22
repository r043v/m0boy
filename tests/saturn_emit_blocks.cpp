#include "../recompiler/src/saturn_blocks.h"
#include <fstream>

int main(int argc, char **argv) {
    if (argc != 2) return 1;
    std::vector<std::string> rows = {
        "0001000006002000e00a301c40006203000b000900090009",
        "0001000006003102431089026020201889fa000900090009",
        "0001000006003000431089026020201889fa000900090009"
    };
    // An unsupported hot site must not crowd out the register trace.
    rows.push_back("ffffffff06004000000b0009000900090009000900090009");
    std::ostringstream ranked;
    saturn_blocks::emit(ranked, rows, 1);
    const auto text = ranked.str();
    if (text.find("case 0x06002000u:") != 0 || text.find("case ", 1) != std::string::npos) return 1;
    rows.pop_back();
    std::ofstream out(argv[1]);
    saturn_blocks::emit(out, rows);
    out.close();
    return !out;
}
