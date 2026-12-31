#!/usr/bin/env python3
"""Static recompilation of a GP32 application from a deepeel coverage map.

usage: recompile.py MAP.code IMAGE.bin OUTPUT.c [--fast | --hybrid] [--count | --hot COUNTS... [--share PERCENT]]
       recompile.py --compact OUTPUT.c [MAP.code IMAGE.bin PAGES.txt COUNT]
       recompile.py --page-profile OUTPUT.c

Every covered instruction becomes C code specialized for its opcode: the
generated files include the interpreter, and the compiler folds the decoding
away.  The pages are spread over OUTPUT.partNNN.c files, which keeps the
memory needed by one compilation bounded.  Each instruction still fetches its opcode and compares it with the
recompiled one, so code that was patched, unpacked elsewhere or never covered
runs in the interpreter with the same behaviour.

Only the instructions a program spends its time in deserve inline code, which
takes about 500 bytes each.  --count makes a build which counts executions into
the file named by M0_GP32_COUNTS.  --hot reads such files and inlines the most
executed instructions, up to PERCENT of all executions (default 99.5); every
other one stays recompiled but calls one shared step with its own function,
three times smaller.  Without these options all instructions are inlined.

--fast and --hybrid are compatibility aliases for instruction-precise execution.

--compact needs no map: it generates one function per instruction shape (the
opcode bits that select an operation), dispatched from one loop.  It covers
every instruction of any application in a few hundred kilobytes.  With a map,
the COUNT first pages of PAGES.txt (one hexadecimal page address per line,
hottest first) are also recompiled in full.

--page-profile is the compact form instrumented to write such a list, to the
file named by M0_GP32_PAGES when the program exits.
"""
import os
import sys
import shlex
import subprocess
import tempfile
from pathlib import Path

def emitter():
    """Build the same C++ driver in the source tree and in exported projects."""
    runtime = Path(__file__).resolve().parent
    root = runtime.parents[1]
    compiler = (root if (root / "recompiler").is_dir() else root.parent) / "recompiler"
    if not hasattr(emitter, "directory"):
        emitter.directory = tempfile.TemporaryDirectory()
        emitter.binary = Path(emitter.directory.name) / "emit"
        subprocess.run([*shlex.split(os.environ.get("CXX", "c++")), "-std=c++17",
                        "-I", compiler / "src", "-I", compiler / "include",
                        "-I", root / "common/runtime", compiler / "src/system/gp32_aot.cpp",
                        compiler / "src/patterns/loop.cpp", runtime / "emit_handlers.cpp", "-o", emitter.binary], check=True)
    return emitter.binary


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    sys.exit(subprocess.call([emitter(), *sys.argv[1:]]))
