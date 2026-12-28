#!/usr/bin/env python3
"""--rtcode compiles the instruction starts deepeel names, no more.

Each rtcode v1 line names one instruction the explorer saw execute from RAM.
m0recomp must take that line's pc as the sole instruction head: it must not
walk the line's bytes with op_length to invent further heads.  Contiguous
lines still merge into one variant and compile both supplied heads.
"""
import argparse
import pathlib
import re
import subprocess
import tempfile

NINTENDO_LOGO = bytes([
    0xCE, 0xED, 0x66, 0x66, 0xCC, 0x0D, 0x00, 0x0B, 0x03, 0x73, 0x00, 0x83,
    0x00, 0x0C, 0x00, 0x0D, 0x00, 0x08, 0x11, 0x1F, 0x88, 0x89, 0x00, 0x0E,
    0xDC, 0xCC, 0x6E, 0xE6, 0xDD, 0xDD, 0xD9, 0x99, 0xBB, 0xBB, 0x67, 0x63,
    0x6E, 0x0E, 0xEC, 0xCC, 0xDD, 0xDC, 0x99, 0x9F, 0xBB, 0xB9, 0x33, 0x3E,
])


def write_rom(path):
    rom = bytearray(0x8000)
    rom[0x104:0x134] = NINTENDO_LOGO
    rom[0x134:0x143] = b"RTCODE HEADS   "[:16]
    rom[0x143] = 0x00
    rom[0x147] = 0x00
    rom[0x148] = 0x00
    rom[0x149] = 0x00
    rom[0x100:0x104] = bytes([0x00, 0xC3, 0x50, 0x01])
    rom[0x150:0x153] = bytes([0x76, 0x18, 0xFE])
    rom[0x14D] = (-sum(rom[0x134:0x14D]) - 25) & 0xFF
    path.write_bytes(rom)


def run(m0recomp, rom, out, rtcode):
    done = subprocess.run([str(m0recomp), str(rom), "--target", "pc",
                           "--output-prefix", "rtc", "-o", str(out),
                           "--rtcode", str(rtcode)],
                          text=True, capture_output=True)
    if done.returncode:
        raise SystemExit("m0recomp failed:\n" + done.stdout + done.stderr)
    text = done.stdout + done.stderr
    m = re.search(r"compiled:\s+(\d+) instructions", text)
    if not m:
        raise SystemExit("missing compiled count:\n" + text)
    code = "".join(p.read_text() for p in sorted((out / "src").glob("*_gen.c")))
    return int(m.group(1)), code


def table_addrs(code, name):
    m = re.search(r"static const uint16_t " + re.escape(name) + r"_addr\[\][^{]*\{([^}]*)\}", code)
    if not m:
        raise SystemExit(f"{name}_addr table missing")
    return {int(v, 16) for v in re.findall(r"0x[0-9a-fA-F]+", m.group(1))}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--m0recomp", required=True)
    args = ap.parse_args()
    m0recomp = pathlib.Path(args.m0recomp).resolve()
    with tempfile.TemporaryDirectory(prefix="gb_rtcode_") as tmp:
        root = pathlib.Path(tmp)
        rom = root / "rtcode.gb"
        write_rom(rom)

        # One line whose bytes happen to contain two instructions: only its
        # pc was named by deepeel, so only that pc is a head.
        one = root / "one.rt"
        one.write_text(
            "# deepeel rtcode v1 (gb): pc bytes hits rom_index(-1=unattached) producer(-1=none)\n"
            "c000 3e4218fe 5 -1 -1\n")
        count, code = run(m0recomp, rom, root / "one_out", one)
        if count != 1:
            raise SystemExit(f"one rtcode line compiled {count} instructions, expected 1")
        if table_addrs(code, "v0") != {0xC000}:
            raise SystemExit(f"unexpected variant 0 heads: {sorted(map(hex, table_addrs(code, 'v0')))}")
        if "/* 0x18fe */" in code:
            raise SystemExit("m0recomp walked inside an rtcode line: 0x18fe became a head")

        # Two contiguous lines merge into one variant, and both supplied
        # starts are compiled (neither is dropped nor invented).
        two = root / "two.rt"
        two.write_text(
            "# deepeel rtcode v1 (gb): pc bytes hits rom_index(-1=unattached) producer(-1=none)\n"
            "c020 3e42 5 -1 -1\n"
            "c022 18fe 5 -1 -1\n")
        count, code = run(m0recomp, rom, root / "two_out", two)
        if count != 2:
            raise SystemExit(f"two contiguous rtcode lines compiled {count} instructions, expected 2")
        if table_addrs(code, "v0") != {0xC020, 0xC022}:
            raise SystemExit(f"unexpected merged heads: {sorted(map(hex, table_addrs(code, 'v0')))}")
        print("rtcode heads ok: one line -> its pc only; two contiguous lines -> both supplied starts")


if __name__ == "__main__":
    main()
