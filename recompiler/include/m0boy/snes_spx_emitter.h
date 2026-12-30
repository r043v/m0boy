/* The S-SMP driver translation: reads the driver file deepeel's discovery
 * writes (--spx: fingerprint, entry points, code spans with their bytes) and
 * emits snes_smp_gen.c, one C function per region of driver code, with the
 * interpreter's own macro layer (targets/snes/runtime/snes_smp_gen.h).
 * The guard data (per-span fnv1a64) is emitted with the code: the runtime
 * re-checks it before entering, a rewritten driver falls back to the
 * interpreter. */
#ifndef M0BOY_SNES_SPX_EMITTER_H
#define M0BOY_SNES_SPX_EMITTER_H

#include <string>

namespace m0boy::snes {

struct SpxEmitStats {
    unsigned instructions = 0;
    unsigned regions = 0;
    unsigned entries = 0;
    unsigned spans = 0;
    unsigned bytes = 0;
};

/* spx_path: the driver file; header_path: the runtime's snes_smp_gen.h the
 * cycle table is parsed from.  Returns the C source; on failure returns an
 * empty string and fills error. */
std::string emit_spx_code(const std::string& spx_path, const std::string& header_path,
                          SpxEmitStats& stats, std::string& error);

} // namespace m0boy::snes

#endif
