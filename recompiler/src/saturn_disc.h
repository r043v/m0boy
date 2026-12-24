#pragma once
// The files of a Saturn disc, read once for everything that looks for code in them: the SH-2 programs
// (saturn_static.h), the sound drivers (saturn_sound.h) and the effect programs (saturn_dsp.h).
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include "saturn_files.h"
}

namespace saturn_disc {

// Calls job(0) .. job(count - 1) on the processors there are.  A job writes only what is its own, so that the result
// does not depend on their order.
template <class Job> void each(size_t count, const Job& job) {
    std::atomic<size_t> next{0};
    const auto work = [&] { for (size_t k; (k = next++) < count;) job(k); };
    std::vector<std::thread> pool;
    const size_t threads = std::min<size_t>({count, std::max(1u, std::thread::hardware_concurrency()), 8});
    for (size_t t = 1; t < threads; t++) pool.emplace_back(work);
    work();
    for (auto& t : pool) t.join();
}

struct File {
    std::string path;
    std::vector<uint8_t> bytes;                 // decompressed when `kind` is PRS
    SaturnFileKind kind = SATURN_FILE_UNKNOWN;  // of the file as it is on the disc
    uint32_t boot = 0;                          // where the header of the disc loads it, for the first program
};

inline std::vector<File> read(const SaturnImage& image) {
    std::vector<File> out;
    SaturnFile* list = nullptr;
    const unsigned count = saturn_files(&image, &list);
    for (unsigned k = 0; k < count; k++) {
        if (!list[k].size || list[k].size > 8u << 20) continue;
        File f;
        f.path = list[k].path;
        f.bytes.resize(list[k].size);
        if (!saturn_file_read(&image, &list[k], 0, f.bytes.data(), list[k].size)) continue;
        if (image.count == 2 && image.segments[1].file_offset == (uint64_t)list[k].lba * image.sector_size + image.sector_header)
            f.boot = image.segments[1].addr;
        out.push_back(std::move(f));
    }
    std::free(list);
    each(out.size(), [&](size_t k) {
        File& f = out[k];
        f.kind = saturn_file_kind(f.bytes.data(), f.bytes.size());
        if (f.kind != SATURN_FILE_PRS) return;
        std::vector<uint8_t> whole(saturn_prs(f.bytes.data(), f.bytes.size(), nullptr, 0));
        saturn_prs(f.bytes.data(), f.bytes.size(), whole.data(), whole.size());
        f.bytes = std::move(whole);
    });
    return out;
}

}  // namespace saturn_disc
