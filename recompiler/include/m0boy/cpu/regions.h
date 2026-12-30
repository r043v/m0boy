/* Region planning shared by the 6502 family and the 65C816: runs of
 * neighbouring instructions become one function; long runs get budget checks.
 * Key has pc and ctx; Ins has label, region, local and global. */
#ifndef M0BOY_CPU_REGIONS_H
#define M0BOY_CPU_REGIONS_H

#include <algorithm>
#include <cstddef>
#include <map>
#include <vector>

namespace m0boy {

/* Context first, then pc: the map's (pc, ctx) order would interleave the
 * instances of one span and shatter the runs.  joins(run_end, key) says
 * whether key continues the run that ends on run_end. */
template <class Key, class Ins, class Joins>
void form_regions(std::map<Key, Ins>& ins, std::vector<std::vector<Key>>& regions, Joins joins) {
    const size_t cap = 256;
    std::vector<Key> order;
    order.reserve(ins.size());
    for (const auto& [key, in] : ins) order.push_back(key);
    std::sort(order.begin(), order.end(), [](const Key& a, const Key& b) {
        return a.ctx != b.ctx ? a.ctx < b.ctx : a.pc < b.pc;
    });
    for (const Key& key : order) {
        Ins& in = ins.at(key);
        if (regions.empty() || regions.back().size() >= cap || !joins(regions.back().back(), key)) {
            regions.emplace_back();
            in.label = true;
        }
        in.region = int(regions.size() - 1);
        regions.back().push_back(key);
    }
}

/* Fast builds: a budget check (hence a label) at least every `interval`. */
template <class Key, class Ins, class Weight>
void place_checks(std::map<Key, Ins>& ins, const std::vector<std::vector<Key>>& regions,
                  unsigned interval, Weight weight) {
    for (const auto& r : regions) {
        unsigned run = 0;
        for (const Key& k : r) {
            Ins& in = ins.at(k);
            if (in.label) run = 0;
            if (run > interval) {
                in.label = true;
                run = 0;
            }
            run += weight(in);
        }
    }
}

/* Entry numbers: local within a region, global in map order. */
template <class Key, class Ins>
void number_entries(std::map<Key, Ins>& ins, const std::vector<std::vector<Key>>& regions) {
    for (const auto& r : regions) {
        unsigned local = 0;
        for (const Key& k : r) {
            Ins& in = ins.at(k);
            if (in.label) in.local = local++;
        }
    }
    unsigned global = 0;
    for (auto& [key, in] : ins)
        if (in.label) in.global = global++;
}

} // namespace m0boy

#endif
