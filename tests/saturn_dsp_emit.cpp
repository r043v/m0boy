// Writes port_dsp.c for made-up effect programs: what saturn_dsp_port_test compares with the interpreter.
#include "../recompiler/src/saturn_dsp.h"
#include <fstream>
#include <iostream>

int main(int argc, char **argv) {
    if (argc != 2) { std::cerr << "usage: saturn_dsp_emit FILE\n"; return 1; }
    std::set<saturn_dsp::Program> programs;
    uint32_t x = 0x1234567;
    for (unsigned n = 0; n < 24; n++) {
        saturn_dsp::Program p{};
        const unsigned steps = n < 4 ? 1 + n * 9 : 128;
        for (unsigned i = 0; i < steps * 8; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; p[i] = (uint8_t)(x >> 11); }
        for (unsigned s = 0; s < steps; s++) { p[s * 8] &= 0x7f; p[s * 8 + 2] &= 0xef; p[s * 8 + 6] &= 0xfe; p[s * 8 + 7] &= 0x7f; }
        programs.insert(p);
    }
    std::ofstream out(argv[1]);
    const unsigned count = saturn_dsp::emit(out, programs);
    out.close();
    return out && count == programs.size() ? 0 : 1;
}
