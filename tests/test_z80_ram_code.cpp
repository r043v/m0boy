/* RAM code translation at its limits: nothing observed, and more images of one
 * address than the sixteen pages hold. */
#include "m0boy/cpu/z80/ram_code.h"

#include <cstdio>
#include <string>
#include <vector>

using namespace m0boy::z80tr;

int main()
{
    int failed = 0;
    auto expect = [&](bool ok, const char *what) {
        if (!ok) { std::fprintf(stderr, "z80_ram_code: %s\n", what); failed = 1; }
    };
    EmitStats empty;
    const std::string none = emit_ram_code({}, 0x2000u, "x.h", empty);
    expect(!none.empty(), "an empty coverage still gives a unit");
    expect(empty.ram_page_omissions == 0, "an empty coverage omits nothing");

    /* twenty different one-byte instructions at the same address */
    const uint8_t ops[20] = {0x04, 0x05, 0x0c, 0x0d, 0x14, 0x15, 0x1c, 0x1d, 0x24, 0x25,
                             0x2c, 0x2d, 0x3c, 0x3d, 0x80, 0x81, 0x82, 0x83, 0x84, 0x85};
    std::vector<RamInstruction> run;
    for (uint8_t op : ops) run.push_back({0x0100, {op}});
    EmitStats full;
    emit_ram_code(run, 0x2000u, "x.h", full);
    expect(full.ram_page_omissions == 4, "the instructions past sixteen pages are counted");
    if (full.ram_page_omissions != 4)
        std::fprintf(stderr, "omitted %zu\n", full.ram_page_omissions);
    return failed;
}
