// The files of a disc nobody has run yet (saturn_static.h): their address comes from their own pointers, and their
// code from the functions those name, prologue or not.
#include "saturn_static.h"
#include <cstdio>
#undef assert
#define assert(x) do { if (!(x)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)

static void word(std::vector<uint8_t>& b, unsigned v) { b.push_back((uint8_t)(v >> 8)); b.push_back((uint8_t)v); }

int main() {
    const uint32_t base = 0x060c0000;
    std::vector<uint8_t> bytes;
    std::vector<uint32_t> functions;
    unsigned random = 1;
    for (unsigned k = 0; k < 24; k++) {
        functions.push_back(base + (uint32_t)bytes.size());
        if (k % 3 != 2) { word(bytes, 0x2fe6); word(bytes, 0x4f22); }   // the others are leaves
        for (unsigned n = 0; n < 5 + (random = random * 1103515245u + 12345u) / 65536 % 23; n++) word(bytes, 0x7001 + n);
        if (k % 3 != 2) { word(bytes, 0x4f26); word(bytes, 0x000b); word(bytes, 0x6ef6); }
        else { word(bytes, 0x000b); word(bytes, 0xe000); }
        while (bytes.size() & 3) word(bytes, 0);
    }
    const size_t table = bytes.size();
    for (unsigned k = 0; k < 23; k++) { word(bytes, functions[k] >> 16); word(bytes, functions[k] & 0xffff); }   // nothing names the last

    saturn_static::File code, data;
    code.name = "CODE"; code.bytes = bytes;
    data.name = "DATA";
    for (unsigned k = 0; k < 30000; k++) word(data.bytes, (random = random * 1103515245u + 12345u) >> 16);
    std::vector<saturn_static::File> files{code, data};
    saturn_static::explore(files, {});
    assert(files.size() == 1 && files[0].name == "CODE" && files[0].base == base);
    for (unsigned k = 0; k < 23; k++) assert(files[0].code.count(functions[k]));
    assert(files[0].code.count(functions[23]));           // a leaf without a name: it starts where the previous one ends
    assert(!files[0].code.count(base + (uint32_t)table));  // and the pointers are data

    // the first program of the disc: its address and its first instruction are given
    std::vector<uint8_t> first;
    for (unsigned op : {0xe001u, 0xa001u, 0x0009u, 0x0000u, 0x000bu, 0x0009u}) word(first, op);
    saturn_static::File boot;
    boot.bytes = first; boot.given = boot.start = 0x06004000;
    files = {boot};
    saturn_static::explore(files, {});
    assert(files.size() == 1 && files[0].code.size() == 5 && !files[0].code.count(0x06004006));
    // a branch into the delay slot of another one goes on after it; a program that turns its own BT into a BF
    std::vector<uint8_t> self;
    for (unsigned op : {0xe58bu, 0xd004u, 0x2050u, 0x4e10u, 0x8901u, 0x0009u, 0xaffcu, 0x7104u, 0x000bu, 0x0009u, 0x0600u, 0x4008u}) word(self, op);
    boot.bytes = self;
    files = {boot};
    saturn_static::explore(files, {});
    assert(files[0].code.count(0x06004010));
    assert(files[0].written.size() == 1 && files[0].written[0x06004008] == std::set<uint16_t>{0x8b01});
    // the same store at an address an unknown index moves says nothing
    self[4] = 0x30; self[5] = 0x1c;      // ADD R1,R0 before it
    self.insert(self.begin() + 6, {0x20, 0x50});
    boot.bytes = self;
    files = {boot};
    saturn_static::explore(files, {});
    assert(files[0].written.empty());

    // pointers in a row that decode as instructions (0603 is BSRF R6) stay data, and what they name is found
    std::vector<uint8_t> states;
    for (unsigned op : {0xd001u, 0x000bu, 0x0009u, 0x0000u, 0x0600u, 0x4010u}) word(states, op);
    for (unsigned k = 0; k < 6; k++) { word(states, 0x0600); word(states, 0x4030 + 12 * k); }
    word(states, 0x000b); word(states, 0x0009);
    while (states.size() < 0x30) word(states, 0xffff);
    for (unsigned k = 0; k < 6; k++) { for (unsigned op : {0xe001u, 0x7001u, 0x7002u, 0x000bu, 0x0009u}) word(states, op); word(states, 0xffff); }
    boot.bytes = states;
    files = {boot};
    saturn_static::explore(files, {});
    for (unsigned k = 0; k < 6; k++) assert(files[0].code.count(0x06004030 + 12 * k) && !files[0].code.count(0x06004010 + 4 * k));
    std::puts("saturn static: ok");
    return 0;
}
