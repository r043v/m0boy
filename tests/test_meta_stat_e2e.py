#!/usr/bin/env python3
"""A mode 0 STAT interrupt on every visible line.

The handler returns during HBlank, so RETI recomputes the next event there:
the runtime once scheduled it at the end of its line batch and lost the
interrupts of up to seven lines, in the interpreter too. 60 frames must count
144 interrupts a frame, and the compiled build must end like --interp."""

import argparse
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from gb_port_fixture import NINTENDO_LOGO


def run(cmd):
    return subprocess.check_output(cmd, text=True, stderr=subprocess.STDOUT, timeout=600)


def make_rom() -> bytes:
    rom = bytearray(0x8000)
    # STAT vector: count in $C000/$C001
    handler = bytes([0xF5,                    # push af
                     0xFA, 0x00, 0xC0, 0x3C, 0xEA, 0x00, 0xC0,
                     0x20, 0x07,              # jr nz over the high byte
                     0xFA, 0x01, 0xC0, 0x3C, 0xEA, 0x01, 0xC0,
                     0xF1, 0xD9])             # pop af / reti
    rom[0x48:0x48 + len(handler)] = handler
    rom[0x100:0x104] = bytes([0x00, 0xC3, 0x50, 0x01])
    code = bytes([0xF3, 0x31, 0xF0, 0xDF,     # di / ld sp,$DFF0
                  0x3E, 0x08, 0xE0, 0x41,     # STAT: mode 0 source
                  0x3E, 0x02, 0xE0, 0xFF,     # IE: STAT
                  0xAF, 0xE0, 0x0F,           # IF = 0
                  0xFB, 0x18, 0xFE])          # ei / park
    rom[0x150:0x150 + len(code)] = code
    rom[0x104:0x134] = NINTENDO_LOGO  # the boot program refuses a cartridge without it
    rom[0x134:0x140] = b"GBL STAT E2E"
    rom[0x14D] = (-sum(rom[0x134:0x14D]) - 25) & 0xFF
    return bytes(rom)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--m0recomp", required=True)
    args = ap.parse_args()
    tmp = Path(tempfile.mkdtemp(prefix="gbl_stat_e2e_"))
    try:
        rom = tmp / "stat.gb"
        rom.write_bytes(make_rom())
        project = tmp / "project"
        run([args.m0recomp, str(rom), "--target", "pc", "--meta-precise", "-o", str(project),
             "--output-prefix", "stat"])
        build = project / "host" / "build"
        run(["cmake", "-G", "Ninja", "-S", str(project / "host"), "-B", str(build)])
        run(["ninja", "-C", str(build), "stat_host"])
        ends = []
        for i, extra in enumerate(([], ["--interp"])):
            wram = tmp / f"wram{i}.bin"
            out = run([str(build / "stat_host"), "--frames", "60", "--dump-wram", str(wram)] + extra)
            data = wram.read_bytes()
            count = struct.unpack_from("<H", data)[0]
            if not 144 * 58 <= count <= 144 * 61:
                raise SystemExit(f"{count} STAT interrupts in 60 frames {extra}:\n{out}")
            ends.append((count, out.split("run_hash ")[1].split()[0]))
        if ends[0] != ends[1]:
            raise SystemExit(f"compiled and interpreted differ: {ends}")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print("PASS")


if __name__ == "__main__":
    sys.exit(main())
