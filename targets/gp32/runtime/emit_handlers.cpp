// Command-line adapter shared by in-tree and exported builds.
#include "m0boy/gp32_aot.h"
#include <iostream>
#include <limits>
#include <stdexcept>

int main(int argc, char **argv) try {
    m0boy::Gp32AotOptions options;
    std::string map, image, output, error;
    const auto invalid = std::invalid_argument("invalid GP32 recompilation arguments");
    if (argc < 3) throw invalid;
    const std::string first = argv[1];
    if (first == "--compact" || first == "--page-profile") {
        options.compact = true;
        options.profile = first == "--page-profile";
        output = argv[2];
        if (argc == 7 && !options.profile) {
            map = argv[3];
            image = argv[4];
            options.pages = argv[5];
            size_t end;
            auto n = std::stoull(argv[6], &end);
            if (argv[6][end] || n > std::numeric_limits<unsigned>::max()) throw invalid;
            options.page_count = static_cast<unsigned>(n);
        } else if (argc != 3) throw invalid;
    } else {
        if (argc < 4) throw invalid;
        map = argv[1];
        image = argv[2];
        output = argv[3];
        for (int i = 4; i < argc; ) {
            const std::string arg = argv[i];
            if (arg == "--fast" || arg == "--hybrid") { ++i; continue; }
            if (arg == "--port") { options.port = true; ++i; continue; }
            if (arg == "--count") { options.count = true; ++i; continue; }
            if (arg == "--hot") {
                int j = ++i;
                while (j < argc && std::string(argv[j]) != "--share" && std::string(argv[j]) != "--port") {
                    options.measurements.emplace_back(argv[j]);
                    ++j;
                }
                if (options.measurements.empty()) throw invalid;
                if (j < argc && std::string(argv[j]) == "--share") {
                    if (j + 1 >= argc) throw invalid;
                    size_t end;
                    options.share = std::stod(argv[j + 1], &end);
                    if (argv[j + 1][end] || !(options.share >= 0 && options.share <= 100)) throw invalid;
                    j += 2;
                }
                i = j;
                continue;
            }
            throw invalid;
        }
    }
    m0boy::Gp32AotStats stats;
    if (!m0boy::gp32_recompile(map, image, output, stats, error, options))
        throw std::runtime_error(error);
    if (options.compact)
        std::cout << stats.shapes << " instruction shapes, " << stats.pages << " pages recompiled in full\n";
    else
        std::cout << stats.arm << " ARM and " << stats.thumb << " Thumb instructions recompiled in "
                  << stats.parts << " parts\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
