#!/usr/bin/env python3
"""JR/JP/CALL cc and DJNZ whose target is the next instruction are translated, with the interpreter's state.

Synthetic SG-1000 cartridge (Phantasy Star has JR NZ,$+2 on a played path)."""
from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path


def run(*args, **env):
    r = subprocess.run([str(a) for a in args], text=True, capture_output=True,
                       env=dict(os.environ, SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="dummy", **env))
    if r.returncode:
        raise SystemExit(" ".join(map(str, args)) + "\n" + r.stdout + r.stderr)
    return r.stdout


def cartridge() -> bytes:
    rom = bytearray(0x8000)

    def put(at, text):
        data = bytes.fromhex(text)
        rom[at:at + len(data)] = data

    put(0x00, "F3 31 F0 DF C3 00 01")
    put(0x38, "ED 4D")
    put(0x66, "ED 45")
    put(0x100, "3E 01 B7"           # A = 1, NZ
              "20 00 3C"            # JR NZ taken; INC A
              "28 00 3C"            # JR Z not taken
              "C2 0C 01"            # JP NZ,$010C
              "C4 0F 01"            # CALL NZ,$010F: pushes, falls on the next instruction
              "E1"                  # POP HL (the pushed address when taken)
              "06 02 10 00"         # DJNZ to the next instruction
              "22 00 C0 32 02 C0"   # (C000) = HL, (C002) = A
              "18 E3")              # again
    return bytes(rom)


def main():
    cli, work = sys.argv[1], Path(sys.argv[2])
    work.mkdir(parents=True, exist_ok=True)
    rom = work / "next.sg"
    rom.write_bytes(cartridge())
    coverage = work / "next.cov"
    coverage.unlink(missing_ok=True)

    def build(tag, *options):
        out = work / tag
        run(cli, "--system", "sg1000", rom, "--target", "desktop", "--output-prefix", tag, "-o", out, *options)
        run("cmake", "-S", out / "host", "-B", work / (tag + "-build"), "-DCMAKE_BUILD_TYPE=Release")
        run("cmake", "--build", work / (tag + "-build"))
        return work / (tag + "-build") / (tag + "_host"), out

    seed, _ = build("seed")
    run(seed, "--frames", "3", M0_COVERAGE=str(coverage))
    host, _ = build("branches", "--coverage", coverage, "--meta-precise")
    for frames in ("1", "2", "30"):
        def last(*extra):
            return run(host, "--frames", frames, *extra).splitlines()[-1]
        native, reference = last(), last("--interp")
        strip = lambda line: " ".join(w for w in line.split() if not w.startswith(("compiled=", "interpreted=")))
        assert strip(native) == strip(reference), f"after {frames} frames: {native} != {reference}"
        assert "interpreted=0" in native, f"a branch is left to the interpreter: {native}"
    print("z80 branch to next ok")


if __name__ == "__main__":
    main()
