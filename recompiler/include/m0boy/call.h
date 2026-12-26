#pragma once

#include <string>

/* A guest subroutine call with a static target as a host C call, shared by
 * the 6502-family emitters (NES, PC Engine): the guest's JSR calls the
 * target's region, and the guest's RTS, which leaves that region, returns
 * in C.  The caller then checks what the dispatcher would have checked
 * before entering the return site — the popped address, the mapping,
 * nothing pending, budget left — and continues there; anything else goes up
 * to the dispatcher with the CPU's state already stored.  An RTS with no
 * host frame under it (the slice ended inside the subroutine) reaches the
 * dispatcher as before.
 *
 * A call inside one region needs no host frame: it stays a goto, and the
 * region's RTS switches on the popped address over its own return sites,
 * under the same checks. */
namespace m0 {

/* the host frames a chain of guest calls may take; past it, a call is a
 * plain transfer */
inline const char* call_depth_define() {
    return "#ifndef M0_CALL_DEPTH\n"
           "#ifdef __arm__\n"
           "#define M0_CALL_DEPTH 8u\n"
           "#else\n"
           "#define M0_CALL_DEPTH 64u\n"
           "#endif\n"
           "#endif\n";
}

struct HostCall {
    std::string depth;   /* the generated depth counter */
    std::string pending; /* "" or " && ..." : what forbids entering the target without the dispatcher */
    std::string save, callee, resumed, reload, resume;
};

/* C statements ending in `}`: what follows them is the plain transfer */
inline std::string host_call(const HostCall& c) {
    return "if (budget > 0 && " + c.depth + " < M0_CALL_DEPTH" + c.pending + ") { " + c.save + "; " + c.depth +
           "++; budget = " + c.callee + "; " + c.depth + "--; if (budget > 0 && " + c.resumed + ") { " + c.reload +
           "; " + c.resume + " } return budget; }";
}

} // namespace m0
