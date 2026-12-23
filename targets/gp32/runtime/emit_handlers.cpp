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
        int i = 4;
        if (i < argc && (std::string(argv[i]) == "--fast" || std::string(argv[i]) == "--hybrid")) ++i;
        if (i < argc && std::string(argv[i]) == "--local-alu") {
            options.local_alu = true;
            ++i;
        }
        if (i < argc && std::string(argv[i]) == "--count") {
            options.count = true;
            ++i;
        } else if (i < argc && std::string(argv[i]) == "--hot") {
            for (++i; i < argc && std::string(argv[i]) != "--share"; ++i)
                options.measurements.emplace_back(argv[i]);
            if (options.measurements.empty()) throw invalid;
            if (i + 2 == argc) {
                size_t end;
                options.share = std::stod(argv[i+1], &end);
                if (argv[i+1][end] || !(options.share >= 0 && options.share <= 100)) throw invalid;
                i += 2;
            }
        }
        if (i != argc) throw invalid;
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
