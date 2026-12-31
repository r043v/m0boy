/* Common base of the loop-pattern detectors (docs/PLAN-MOTIFS-COMMUNS.fr.md).
 * For now: the switch `m0recomp --no-pattern=<type>` turns a pattern off, to
 * bisect a divergence down to it. */
#pragma once
#include <cstdio>
#include <set>
#include <string>

namespace m0 {

/* the types a detector may be asked to skip */
inline constexpr const char* pattern_types[] = {"wait_forever", "wait_event", "wait_timed",
                                        "delay",        "wait_counted", "may_wait"};

inline std::set<std::string>& patterns_off() {
    static std::set<std::string> off;
    return off;
}
inline bool pattern_on(const char* type) { return !patterns_off().count(type); }

/* The safety net of a port, which counts no cycle: a backward jump that no
 * detector took still has to end the slice after a while, or a loop waiting
 * for the machine spins forever. It does not depend on any pattern, so that
 * turning one off cannot hang the game. 1024 laps: more than any 8-bit
 * counted loop. The caller declares `static unsigned spin_`. */
inline std::string port_spin_action(const std::string& action) {
    return "if (++spin_ >= 1024u) { spin_ = 0; " + action + " }";
}

inline std::string port_spin(unsigned target, const char* before_wait = "") {
    char pc[32];
    std::snprintf(pc, sizeof pc, "pc_ = 0x%04X; ", target);
    return port_spin_action(std::string(pc) + before_wait + "goto portwait;");
}

}  // namespace m0
