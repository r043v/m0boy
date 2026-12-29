#!/usr/bin/env python3
"""SNES events against block boundaries: H/V interrupts, NMI, HDMA and APU port accesses.

Synthetic LoROM.  A loop of drifting length counts, reads $4212 and $2140 and writes $2141 under HDMA, while an
H/V timer interrupt whose position moves and the NMI fire across it.  The interrupt handler writes the address it
interrupted to WRAM, so one interrupt taken an instruction late changes the fingerprint.  Compared with --interp:
precise and fast projects, from the reported coverage and from half of it."""
from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

ENV = dict(os.environ, SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="dummy")


def run(*args):
    r = subprocess.run([str(a) for a in args], env=ENV, text=True, capture_output=True)
    if r.returncode:
        raise RuntimeError(" ".join(map(str, args)) + "\n" + r.stdout + r.stderr)
    return r.stdout


def card():
    rom = bytearray([0xEA] * 0x8000)

    def put(at, *parts):
        data = bytes.fromhex(" ".join(parts))
        rom[at:at + len(data)] = data
        return at + len(data)

    loop = put(0, "78 18 fb c2 10 e2 20",              # SEI; native; 16-bit X, 8-bit A
               "a2 ff 1f 9a",                          # stack at $1FFF
               "a9 0f 8d 00 21",                       # display on
               "9c 00 43 9c 01 43 9c 02 43 a9 81 8d 03 43 9c 04 43 a9 01 8d 0c 42",   # HDMA to $2100
               "a9 40 8d 07 42 9c 08 42 85 24",        # HTIME
               "a9 30 8d 09 42 9c 0a 42 85 25",        # VTIME
               "64 10 64 12 64 13 a2 00 00 86 20",
               "a9 b0 8d 00 42 58")                    # NMI + H/V interrupt, CLI
    end = put(loop, "e6 10", "ad 40 21 65 12 85 12", "a5 10 8d 41 21", "ad 12 42 65 13 85 13",
              "a5 10 29 1f 85 22 64 23 a6 22 ca 10 fd")     # a delay of 1..32 turns
    put(end, "80", f"{(loop - (end + 2)) & 0xff:02x}")
    rom[0x100:0x105] = bytes([0x20, 0x0F, 0x20, 0x07, 0x00])   # the HDMA table
    put(0x200, "48 da ad 11 42",                       # IRQ: PHA, PHX, acknowledge
        "a6 20 a3 05 9d 00 02 a3 06 9d 00 03 e8 e0 00 01 d0 03 a2 00 00 86 20",   # interrupted PC to WRAM
        "a5 24 18 69 1d 85 24 8d 07 42",               # move HTIME
        "a5 25 18 69 07 29 7f 85 25 8d 09 42",         # move VTIME
        "fa 68 40")
    put(0x280, "48 ad 10 42 e6 26 68 40")              # NMI
    rom[0x7FD5] = 0x20
    for at, target in ((0x7FEA, 0x8280), (0x7FEE, 0x8200), (0x7FFC, 0x8000)):
        rom[at:at + 2] = target.to_bytes(2, "little")
    return bytes(rom)


def project(cli, rom, work, name, *options):
    out = work / name
    run(cli, "--system", "snes", rom, "--target", "desktop", "--output-prefix", name, "-o", out, *options)
    run("cmake", "-G", "Ninja", "-S", out / "host", "-B", work / (name + "-build"), "-DCMAKE_BUILD_TYPE=Release")
    run("cmake", "--build", work / (name + "-build"))
    return work / (name + "-build") / (name + "_host"), out


def main():
    cli, work = sys.argv[1], Path(sys.argv[2])
    work.mkdir(parents=True, exist_ok=True)
    rom = work / "events.sfc"
    rom.write_bytes(card())
    seed, _ = project(cli, rom, work, "seed", "--nes-interp")
    coverage = work / "events.cov"
    coverage.unlink(missing_ok=True)
    run(seed, "--frames", "30", "--interp", "--coverage", coverage)
    lines = coverage.read_text().splitlines(keepends=True)
    # a head is its row plus the comment lines that follow it
    header, records = lines[0], []
    for line in lines[1:]:
        if line.startswith("#") and records:
            records[-1] += line
        else:
            records.append(line)
    thin = work / "thin.cov"
    thin.write_text(header + "".join(records[::2]))
    seen = set()
    for name, options in (("precise", ["--meta-precise", "--coverage", coverage]),
                          ("fast", ["--coverage", coverage]),
                          ("thinned", ["--coverage", thin])):
        host, out = project(cli, rom, work, name, *options)
        assert "0x0080" in "".join(f.read_text() for f in (out / "src").glob("snes_gen*.c")).lower(), \
            f"{name}: nothing was translated"
        for frames in ("1", "2", "3", "7", "30", "120"):
            native = run(host, "--frames", frames)
            reference = run(host, "--frames", frames, "--interp")
            assert native == reference, f"{name} after {frames} frames:\n{native}interpreter:\n{reference}"
            seen.add(reference)
    assert len(seen) > 3, f"the program does not evolve: {seen}"
    print("snes fidelity ok")


if __name__ == "__main__":
    main()
