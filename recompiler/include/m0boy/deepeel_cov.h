/* The one reader of deepeel's coverage, whatever the console: lines of
 * "bank offset flags hits [run]", bank/offset/flags/run in hexadecimal, hits
 * in decimal.  `hits` is the heat deepeel measured: how often the instruction
 * starting there ran.
 *
 * Optional tokens may end a line, after those fields, any number of times;
 * readers that do not know them ignore them:
 *   @ADDR  a CPU address (hex) the byte was reached at
 *   ~CTX   a context (hex, up to 64 bits) it was reached in: bank, MPR, flags
 */
#pragma once
#include <cstdint>
#include <cstdio>
#include <istream>
#include <string>
#include <vector>

namespace m0boy::deepeel {

enum : unsigned { kExecuted = 1, kEntered = 2, kSpeculative = 4, kData = 8, kSuspect = 16, kStart = 32 /* an instruction starts here */ };

struct CovLine {
    unsigned bank = 0, offset = 0, flags = 0;
    uint64_t hits = 1; /* 1 when the line gives none */
    unsigned run = 1;  /* bytes a proven-data line stands for (compact form) */
    std::vector<uint32_t> cpu;     /* the @ tokens (up to 32-bit CPU addresses) */
    std::vector<uint64_t> context; /* the ~ tokens (up to 64-bit contexts) */
    uint32_t at() const { return bank * 0x4000u + (offset & 0x3FFF); } /* ROM offset */
    /* reached by the game itself: not forced, not data */
    bool played() const { return !(flags & (kSpeculative | kData)); }
    /* a recompiler takes it: run by the game, even when its bytes are also
     * read (checksum, sample fetch); or only forced or static (speculative)
     * and not proven data */
    bool code() const {
        if ((flags & (kExecuted | kSpeculative)) == kExecuted) return true;
        return (flags & (kExecuted | kSpeculative)) && !(flags & kData);
    }
};

/* A line a writer had not finished (no final newline) or a hole left in the
 * file (NUL bytes): what a coverage read while it is written holds at its end.
 * The reader says so and leaves it. */
inline bool torn_cov_line(const std::istream& in, const std::string& text) {
    const bool torn = in.eof() || text.find('\0') != std::string::npos;
    if (torn) std::fprintf(stderr, "coverage: warning: an incomplete line is ignored (%zu bytes)\n", text.size());
    return torn;
}

inline bool parse_cov_line(const std::string& text, CovLine& line) {
    if (text.empty() || text[0] == '#') return false;
    line = CovLine();
    unsigned long long hits = 1;
    const int n = std::sscanf(text.c_str(), "%x %x %x %llu %x", &line.bank, &line.offset, &line.flags, &hits, &line.run);
    if (n < 3) return false;
    line.hits = hits ? hits : 1;
    if (!line.run) line.run = 1;
    for (size_t i = text.find_first_of("@~"); i != std::string::npos; i = text.find_first_of("@~", i + 1)) {
        unsigned long long value = 0;
        if (std::sscanf(text.c_str() + i + 1, "%llx", &value) == 1) {
            if (text[i] == '@') line.cpu.push_back(uint32_t(value));
            else line.context.push_back(uint64_t(value));
        }
    }
    return true;
}

template <class F> void each_cov_line(std::istream& in, F&& take) {
    std::string text;
    CovLine line;
    while (std::getline(in, text))
        if (parse_cov_line(text, line)) take(line);
}

/* the first line of a coverage deepeel wrote: "# deepeel <console> coverage v1 ..." */
inline bool is_cov_header(const std::string& first) {
    return first.rfind("# deepeel ", 0) == 0 && first.find(" coverage v1") != std::string::npos;
}

/* An instruction run from RAM (the Z80 sound CPUs) travels in a v1 line
 * whose ~ token carries its bytes, bit 63 set and the length in bits 32-34.
 * The @ token carries the RAM address. */
inline bool ram_insn(const CovLine& line, uint16_t& addr, std::vector<uint8_t>& bytes) {
    if (line.context.size() != 1 || line.cpu.empty()) return false;
    const uint64_t ctx = line.context[0];
    if (!(ctx >> 63)) return false;
    const unsigned len = (unsigned)((ctx >> 32) & 7u);
    if (len < 1 || len > 4) return false;
    addr = uint16_t(line.cpu[0]);
    bytes.resize(len);
    for (unsigned k = 0; k < len; k++) bytes[k] = uint8_t((ctx >> (8u * k)) & 0xffu);
    return true;
}

/* the instruction heads the coverage holds: executed (natural and forced)
 * and static-only, data left out.  Only lines carrying kStart are heads: the
 * recompiler never guesses a head from every byte of a static mark, and a
 * coverage without start marks contributes no heads at all. */
template <class F> void each_cov_head(std::istream& in, F&& take) {
    each_cov_line(in, [&](const CovLine& l) {
        if (l.code() && (l.flags & kStart)) take(l);
    });
}

} // namespace m0boy::deepeel
