/* The one reader of deepeel's coverage, whatever the console: lines of
 * "bank offset flags hits [run]", bank/offset/flags/run in hexadecimal, hits
 * in decimal.  `hits` is the heat deepeel measured: how often the instruction
 * starting there ran. */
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
    uint32_t at() const { return bank * 0x4000u + (offset & 0x3FFF); } /* ROM offset */
    /* reached by the game itself: not forced, not data */
    bool played() const { return !(flags & (kSpeculative | kData)); }
    /* a recompiler takes it: executed, or only reached by deepeel's static
     * analysis (speculative), and not proven data */
    bool code() const { return (flags & (kExecuted | kSpeculative)) && !(flags & kData); }
};

inline bool parse_cov_line(const std::string& text, CovLine& line) {
    if (text.empty() || text[0] == '#') return false;
    line = CovLine();
    unsigned long long hits = 1;
    const int n = std::sscanf(text.c_str(), "%x %x %x %llu %x", &line.bank, &line.offset, &line.flags, &hits, &line.run);
    if (n < 3) return false;
    line.hits = hits ? hits : 1;
    if (!line.run) line.run = 1;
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

/* "# window UNIT MASK": the 8 KiB ROM unit UNIT was reached at the CPU
 * addresses w * 8 KiB, one bit of MASK per w.  Written for the machines whose
 * mapper an offset cannot tell. */
inline bool parse_cov_window(const std::string& text, unsigned& unit, unsigned& mask) {
    return std::sscanf(text.c_str(), "# window %x %x", &unit, &mask) == 2;
}

/* the instruction heads the coverage holds: executed (natural and forced)
 * and static-only, data left out.  Where the coverage marks instruction
 * starts, an executed byte must have one; a static mark carries none, so
 * every byte of it is offered, as the Game Boy build takes them. */
template <class F> void each_cov_head(std::istream& in, F&& take) {
    std::vector<CovLine> heads;
    bool starts = false;
    each_cov_line(in, [&](const CovLine& l) {
        if (!l.code()) return;
        starts = starts || (l.flags & kStart);
        heads.push_back(l);
    });
    for (const CovLine& l : heads)
        if (!starts || (l.flags & kStart) || !(l.flags & kExecuted)) take(l);
}

} // namespace m0boy::deepeel
