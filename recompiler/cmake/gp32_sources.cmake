# The recompiler sources a GP32 project carries, relative to the checkout.  The
# one list behind the project writer (src/main.cpp), the embedded copy and its
# dependencies; embed_targets.cmake refuses an include that leaves it.
set(M0BOY_GP32_SOURCES
    "recompiler/src/cpu/armv4t/emitter.h"
    "recompiler/src/cpu/armv4t/patterns.h"
    "recompiler/src/cpu/armv4t/poll.h"
    "recompiler/src/patterns/loop.cpp"
    "recompiler/include/m0boy/pattern_loop.h"
    "recompiler/include/m0boy/patterns.h"
    "recompiler/src/cpu/armv4t/functions.h"
    "recompiler/src/cpu/armv4t/regions.h"
    "recompiler/src/system/gp32_aot.cpp"
    "recompiler/src/system/gp32_aot_templates.inc"
    "recompiler/include/m0boy/gp32_aot.h")
