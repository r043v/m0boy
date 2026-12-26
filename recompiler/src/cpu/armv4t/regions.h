#pragma once
/**
 * @file regions.h
 * @brief Code maps and layout of the recompiled ARMv4T code, common to every machine.
 */
#include "emitter.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <vector>

namespace m0boy::armv4t {

inline constexpr uint32_t PAGE = 1024;
inline constexpr unsigned PART = 2500;   // instructions per generated part

enum Mode { ARM = 0, THUMB = 1 };
inline const char* const kMode[2] = {"arm", "thumb"};
inline constexpr unsigned kWidth[2] = {4, 2};

using Instructions = std::map<uint32_t, uint32_t>;

/** A coverage map: one line per section, plus the image it describes. */
struct CodeMap {
    struct Section { uint64_t offset, length; int mode; std::string word; bool executed; };   // executed: seen running, not only proven reachable
    bool has_image = false, has_bios = false;
    uint32_t base = 0, bios_a = 0, bios_b = 0;
    uint64_t image_size = 0;
    std::string digest;
    std::vector<Section> sections;

    bool read(const std::string& path, std::string& error) {
        std::ifstream map(path);
        if (!map) { error = "cannot read " + path; return false; }
        bool has_base = false;
        std::string line;
        while (std::getline(map, line)) {
            std::istringstream in(line);
            std::vector<std::string> fields;
            for (std::string f; in >> f;) fields.push_back(f);
            if (fields.empty() || fields[0][0] == '#') continue;
            if (fields[0] == "base" && fields.size() > 1) {
                base = static_cast<uint32_t>(std::stoul(fields[1], nullptr, 16));
                has_base = true;
            } else if (fields[0] == "image" && fields.size() > 2) {
                image_size = std::stoull(fields[1]);
                digest = fields[2];
                has_image = true;
            } else if (fields[0] == "bios" && fields.size() > 2) {
                bios_a = static_cast<uint32_t>(std::stoul(fields[1], nullptr, 16));
                bios_b = static_cast<uint32_t>(std::stoul(fields[2], nullptr, 16));
                has_bios = true;
            } else if (fields.size() > 3) {
                // "inferred" sections are mostly padding.
                if (fields[2] != "natural" && fields[2] != "forced" && fields[2] != "static") continue;
                const int mode = fields[3] == "arm" ? ARM : fields[3] == "thumb" ? THUMB : -1;
                if (mode < 0) continue;
                sections.push_back({std::stoull(fields[0], nullptr, 16), std::stoull(fields[1], nullptr, 16),
                                    mode, fields.size() > 4 ? fields[4] : "", fields[2] == "natural"});
            }
        }
        if (!has_base) error = path + ": no base line";
        return has_base;
    }
};

using PageKey = std::pair<uint32_t, int>;   // page number, mode: ordered as Python's (page, "arm"/"thumb")
using PageList = std::vector<std::pair<PageKey, std::vector<uint32_t>>>;

inline bool direct_target(int mode, uint32_t pc, uint32_t opcode, uint32_t& target) {
    if (mode == ARM) {
        const auto t = armv4t_arm(opcode);
        if (t.op != A4_B && t.op != A4_BL) return false;
        target = pc + 8 + t.imm;
    } else {
        const auto t = armv4t_thumb(static_cast<uint16_t>(opcode));
        if (t.op != T4_BRANCH) return false;
        target = pc + 4 + t.imm;
    }
    return true;
}

// Key by branch, since several back edges can share a loop header.
struct WaitReport {
    std::map<std::pair<int, uint32_t>, const char*> sites;

    std::string render(const Instructions code[2]) const {
        std::string text;
        for (int mode : {ARM, THUMB}) {
            for (const auto& [pc, word] : code[mode]) {
                uint32_t target;
                if (!direct_target(mode, pc, word, target) || target > pc ||
                    (mode == ARM && armv4t_arm(word).op == A4_BL)) continue;
                auto it = sites.find({mode, pc});
                text += fmt("/* ARM_WAIT %s %08x -> %08x %s */\n", kMode[mode], pc, target,
                            it == sites.end() ? "unclassified" : it->second);
            }
        }
        return text;
    }
};

// Keep the page table for dynamic entries. Merge pages linked by branches or
// fallthrough into bounded regions, independently for each instruction set.
using Owners = std::map<PageKey, PageKey>;
inline Owners join_regions(std::map<PageKey, std::vector<uint32_t>>& pages, const Instructions code[2]) {
    Owners owner;
    std::map<PageKey, std::vector<PageKey>> members;
    for (const auto& [key, addresses] : pages) {
        owner[key] = key;
        members[key].push_back(key);
    }
    for (int mode = ARM; mode <= THUMB; ++mode) {
        for (const auto& [pc, word] : code[mode]) {
            uint32_t dest = pc + kWidth[mode];
            direct_target(mode, pc, word, dest);
            if (dest / PAGE == pc / PAGE || !code[mode].count(dest)) continue;
            const auto from = owner.at({pc / PAGE, mode}), to = owner.at({dest / PAGE, mode});
            if (from == to || pages.at(from).size() + pages.at(to).size() > 768) continue;
            auto& merged = pages.at(from);
            const auto& other = pages.at(to);
            merged.insert(merged.end(), other.begin(), other.end());
            for (auto key : members.at(to)) {
                owner[key] = from;
                members.at(from).push_back(key);
            }
            members.erase(to);
            pages.erase(to);
        }
    }
    return owner;
}

/** Regions in address order, cut into parts of bounded size. */
inline std::vector<PageList> split_regions(const Instructions code[2], Owners& owner) {
    std::map<PageKey, std::vector<uint32_t>> pages;
    for (int mode = ARM; mode <= THUMB; mode++)
        for (const auto& item : code[mode]) pages[{item.first / PAGE, mode}].push_back(item.first);
    owner = join_regions(pages, code);
    std::vector<PageList> parts;
    size_t size = PART;
    for (auto& [key, addresses] : pages) {
        if (size >= PART) { parts.emplace_back(); size = 0; }
        std::sort(addresses.begin(), addresses.end());
        parts.back().push_back({key, addresses});
        size += addresses.size();
    }
    return parts;
}

/** Drops the OUTPUT.partNNN.c files of an earlier generation. */
inline void remove_parts(const std::filesystem::path& output) {
    std::error_code ec;
    const auto folder = output.parent_path().empty() ? std::filesystem::path(".") : output.parent_path();
    const std::string prefix = output.stem().string() + ".part";
    std::vector<std::filesystem::path> old;
    for (const auto& e : std::filesystem::directory_iterator(folder, ec)) {
        const std::string name = e.path().filename().string();
        if (name.size() == prefix.size() + 5 && name.compare(0, prefix.size(), prefix) == 0 &&
            name.find_first_not_of("0123456789", prefix.size()) == prefix.size() + 3 &&
            name.compare(name.size() - 2, 2, ".c") == 0)
            old.push_back(e.path());
    }
    for (const auto& path : old) std::filesystem::remove(path, ec);
}

} // namespace m0boy::armv4t
