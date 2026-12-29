#!/usr/bin/env python3
"""Waits on a RAM byte the interrupt handler changes: BIT n,(IY+d) / JR Z, BIT n,(HL) / JR NZ, CP (HL) / JR Z.

Synthetic SG-1000 cartridge.  The recompiled laps before the next event are spent at once; the state must stay the
interpreter's at every frame count."""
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

    put(0x00, "F3 31 F0 DF ED 56 C3 00 01")             # DI; SP; IM 1; JP $0100
    put(0x38, "F5 DB BF 3A 00 C0 F6 01 E6 FD 32 00 C0 FD 34 02 F1 FB ED 4D")   # ack, set bit 0, clear bit 1
    put(0x66, "ED 45")
    put(0x100, "3E E0 D3 BF 3E 81 D3 BF"                # VDP: display and frame interrupt on
              "FD 21 00 C0 21 00 C0 FB"                 # IY = HL = $C000; EI
              "FD CB 00 86"                             # loop: RES 0,(IY+0)
              "FD CB 00 46 28 FA"                       # BIT 0,(IY+0); JR Z,-6
              "34 FD 34 01"                             # INC (HL); INC (IY+1)
              "CB CE"                                   # SET 1,(HL)
              "CB 4E 20 FC"                             # BIT 1,(HL); JR NZ,-4
              "FD 34 03"                                # INC (IY+3)
              "21 02 C0 7E BE 28 FD 21 00 C0"           # CP (HL) on the handler's counter until it moves
              "18 DD")                                  # JR loop
    assert rom[0x110:0x112] == bytes([0xFD, 0xCB]) and rom[0x131:0x133] == bytes([0x18, 0xDD])
    return bytes(rom)


def main():
    cli, work = sys.argv[1], Path(sys.argv[2])
    work.mkdir(parents=True, exist_ok=True)
    rom = work / "wait.sg"
    rom.write_bytes(cartridge())
    coverage = work / "wait.cov"
    coverage.unlink(missing_ok=True)

    def build(tag, *options):
        out = work / tag
        run(cli, "--system", "sg1000", rom, "--target", "desktop", "--output-prefix", tag, "-o", out, *options)
        run("cmake", "-S", out / "host", "-B", work / (tag + "-build"), "-DCMAKE_BUILD_TYPE=Release")
        run("cmake", "--build", work / (tag + "-build"))
        return work / (tag + "-build") / (tag + "_host"), out

    seed, _ = build("seed")
    run(seed, "--frames", "30", M0_COVERAGE=str(coverage))
    host, out = build("waits", "--coverage", coverage, "--meta-precise")
    code = "".join(f.read_text() for f in (out / "src").glob("sg_gen*.c"))
    assert code.count("!!(Z.f & F_Z)) SG_IDLE") == 3, "the three waits must be recognised"
    seen = set()
    for frames in ("1", "2", "3", "7", "30", "120"):
        def state(*extra):
            line = run(host, "--frames", frames, *extra).splitlines()[-1]
            return " ".join(w for w in line.split() if not w.startswith(("compiled=", "interpreted=")))
        native, reference = state(), state("--interp")
        assert native == reference, f"after {frames} frames: {native} != interpreter {reference}"
        seen.add(reference)
    assert len(seen) > 3, f"the program does not evolve: {seen}"
    print("z80 flag wait ok")


if __name__ == "__main__":
    main()
