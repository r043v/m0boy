/* The 6502 and HuC6280 side of the common loop analyser: the loop a backward
 * branch closes, described for m0boy/pattern_loop.h. */
#pragma once
#include <functional>

#include "m0boy/cpu/m6502/translator.h"
#include "m0boy/pattern_loop.h"

namespace m0boy::m6502tr {

/* what the machine holds at a fixed (or base, when indexed) operand address */
using NatureOf = std::function<m0::patterns::Nature(const Ins&, uint16_t address)>;

bool idle_lap(const View& view, const Ins& jump, const std::function<uint64_t(uint16_t)>& context,
              const NatureOf& nature);

/* `head_ctx`: the context of the branch target. False when the branch does not
 * close a straight run of instructions. */
bool loop_of(const View& view, const Ins& branch, uint64_t head_ctx, const NatureOf& nature, m0::patterns::Loop& out);

}  // namespace m0boy::m6502tr
