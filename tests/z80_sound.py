#!/usr/bin/env python3
"""Z3 checks of the three sound Z80s (Mega Drive, NGP, Neo Geo), synthetic cartridges only.

For each driver the project is first generated with no coverage (everything falls back to the interpreter and is
reported), then with what was reported: the fingerprints (state, and audio where the host prints it) must match
--interp both times.

  overlay   the driver rewrites a RAM routine (A, B, then A again): each version is its own page, no miss remains
  saturate  twenty versions of the routine, more than the page limit: the extra ones stay interpreted
  banks     Neo Geo only: two M-ROM banks run different code at the same PC
  commands  Neo Geo and NGP: the main CPU sends sound commands, the Z80 takes them by NMI and answers
"""
from __future__ import annotations

import argparse
import shutil
import sys
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from z80_diff import (SPECS, build_md_rom, build_neogeo_cart, build_ngp_rom, build_project, cov_lines,  # noqa: E402
                      filter_miss, run_host, summary, write_cov)

# one-byte opcodes, all different: each makes a routine "op; RET" with its own head byte
OPS = [0x04, 0x05, 0x0C, 0x0D, 0x14, 0x15, 0x1C, 0x1D, 0x24, 0x25, 0x2C, 0x2D, 0x3C, 0x3D, 0x07, 0x0F, 0x17, 0x1F,
       0x2F, 0x37]
PAGE_LIMIT = 16
PSG = {"megadrive": 0x7F11, "ngp": 0x4001, "neogeo": None}


class Asm:
    def __init__(self):
        self.code = bytearray()

    def emit(self, *b):
        self.code.extend(x & 0xFF for x in b)

    def word(self, op, value):
        self.emit(op, value, value >> 8)


def driver(target, versions):
    """Run each version of the routine once, logging the registers after it."""
    routine, log, stack = (0xF900, 0xFA00, 0xFFF0) if target == "neogeo" else (0x0600, 0x1000, 0x1FF0)
    if target == "ngp":
        log, stack = 0x0800, 0x0FF0
    a = Asm()
    a.emit(0xF3)                                  # DI
    a.word(0x31, stack)                           # LD SP
    for i, op in enumerate(versions):
        a.emit(0x3E, op)                          # LD A,op
        a.word(0x32, routine)                     # LD (routine),A
        a.emit(0x3E, 0xC9)                        # LD A,RET
        a.word(0x32, routine + 1)
        a.word(0x01, 0x1234)                      # LD BC
        a.word(0x11, 0x5678)                      # LD DE
        a.word(0x21, 0x9ABC)                      # LD HL
        a.emit(0x3E, 0x80 + i)                    # LD A,i
        a.word(0xCD, routine)                     # CALL
        a.word(0x32, log + 8 * i)                 # LD (log),A
        a.word(0x22, log + 8 * i + 1)             # LD (log),HL
        a.emit(0xED, 0x43, log + 8 * i + 3, (log + 8 * i + 3) >> 8)   # LD (log),BC
        a.emit(0xED, 0x53, log + 8 * i + 5, (log + 8 * i + 5) >> 8)   # LD (log),DE
        if PSG[target]:
            a.word(0x32, PSG[target])             # the result is audible
    a.emit(0x18, 0xFE)                            # JR $
    return bytes(a.code)


def banked_cart(path: Path):
    """Neo Geo M-ROM of 128 KiB: the same PC in the $8000 window holds other code in banks 2 and 3."""
    m = bytearray(0x20000)
    a = Asm()
    a.emit(0xF3)
    a.word(0x31, 0xFFF0)
    for i, bank in enumerate((2, 3, 2)):
        a.emit(0x3E, bank, 0xDB, 0x0B)            # LD A,bank; IN A,(0B): $8000-$BFFF
        a.word(0xCD, 0x8000)
        a.word(0x32, 0xFA00 + i)
    a.emit(0x18, 0xFE)
    m[:len(a.code)] = a.code
    m[0x8000:0x8003] = bytes((0x3E, 0x22, 0xC9))  # bank 2: LD A,22; RET
    m[0xC000:0xC003] = bytes((0x3E, 0x33, 0xC9))  # bank 3
    build_neogeo_cart(path, bytes(0x100))         # the 68000 side
    with zipfile.ZipFile(path) as z:
        p1 = z.read("game-p1.bin")
    with zipfile.ZipFile(path, "w", zipfile.ZIP_STORED) as z:
        z.writestr("game-p1.bin", p1)
        z.writestr("game-m1.bin", bytes(m))


COMMANDS = 8


def neogeo_commands(path: Path):
    """The 68000 writes eight commands to $320000 and keeps each answer; the Z80 NMI adds $10 to the command."""
    z = Asm()
    z.emit(0x31, 0xF0, 0xFF, 0xD3, 0x08, 0x18, 0xFE)      # LD SP; OUT (08): NMI on; JR $
    z.code.extend(bytes(0x66 - len(z.code)))
    z.emit(0xF5, 0xDB, 0x00, 0xC6, 0x10, 0xD3, 0x0C, 0x32, 0x00, 0xFA, 0xF1, 0xED, 0x45)
    build_neogeo_cart(path, bytes(z.code))
    with zipfile.ZipFile(path) as old:
        swapped, m1 = old.read("game-p1.bin"), old.read("game-m1.bin")
    p = bytearray(swapped[i ^ 1] for i in range(len(swapped)))
    words = lambda at, *w: p.__setitem__(slice(at, at + 2 * len(w)), b"".join(x.to_bytes(2, "big") for x in w))
    words(0x122, 0x4EF9, 0x0000, 0x0200)                   # jmp $200
    words(0x200, 0x7E00 | (COMMANDS - 1), 0x41F9, 0x0010, 0x0000,          # moveq #n,d7; lea $100000,a0
          0x13C7, 0x0032, 0x0000, 0x303C, 0x0200, 0x51C8, 0xFFFE,          # move.b d7,$320000; wait
          0x10F9, 0x0032, 0x0000, 0x51CF, 0xFFEA, 0x60FE)                  # move.b $320000,(a0)+; loop
    with zipfile.ZipFile(path, "w", zipfile.ZIP_STORED) as new:
        new.writestr("game-p1.bin", bytes(p[i ^ 1] for i in range(len(p))))
        new.writestr("game-m1.bin", m1)


def ngp_commands():
    """The TLCS-900H writes eight commands ($BC then NMI by $BA); the Z80 NMI copies each to its RAM."""
    z = Asm()
    z.emit(0x31, 0xF0, 0x0F, 0x21, 0x00, 0x08, 0x18, 0xFE)  # LD SP; LD HL,$0800; JR $
    z.code.extend(bytes(0x66 - len(z.code)))
    z.emit(0xF5, 0x3A, 0x00, 0x80, 0x77, 0x23, 0xF1, 0xED, 0x45)

    def send(p, store):
        for n in range(COMMANDS):
            store(0xBC, 0x40 + n)
            store(0xBA, 1)
            for _ in range(64):                              # time for the Z80 to serve it
                store(0x6000, n)
    return build_ngp_rom(bytes(z.code).ljust(0x700, b"\0"), send)


def make_rom(target, image, work: Path, name):
    if target == "megadrive":
        path = work / f"{name}.md"
        path.write_bytes(build_md_rom(image))
    elif target == "ngp":
        path = work / f"{name}.ngp"
        path.write_bytes(build_ngp_rom(image.ljust(0x700, b"\0")))
    else:
        path = work / f"{name}.zip"
        build_neogeo_cart(path, image)
    return path


def check(cli, target, name, rom, work: Path, expect_rest):
    spec = SPECS[target]
    out = work / target / name
    frames = spec["frames"]
    base = []
    if target == "neogeo":                        # needs a file: the 68000 loop only, nothing for the Z80
        base = [write_cov(work / "m68k_only.cov", "# deepeel neogeo coverage v1: bank offset flags hits @address ~context",
                          ["00 0122 23 21 @0122 ~0", "00 0123 1 1"])]
    empty, _, _ = build_project(cli, spec["system"], spec["target"], rom, out / "empty", base)
    reference = summary(target, run_host(target, empty, rom, frames, interp=True))
    assert reference, f"{target} {name}: no fingerprint"
    miss = out / "miss.cov"
    got = summary(target, run_host(target, empty, rom, frames, miss=miss))
    assert got == reference, f"{target} {name}: empty coverage differs: {got} != {reference}"
    reported = filter_miss(target, miss, out / "z80.cov")
    assert reported or name == "banks", f"{target} {name}: nothing reported"
    full, report, _ = build_project(cli, spec["system"], spec["target"], rom, out / "full", base + [miss])
    rest = out / "rest.cov"
    got = summary(target, run_host(target, full, rom, frames, miss=rest))
    assert got == reference, f"{target} {name}: recompiled differs: {got} != {reference}\n{report}"
    remaining = filter_miss(target, rest, out / "z80_rest.cov") if cov_lines(rest) else 0
    if name == "commands":
        heads = [l.split()[4] for l in cov_lines(miss) if not l.startswith("# ")]
        assert "@0066" in heads, f"{target} commands: the NMI never ran: {heads}"
    if name == "commands" and target == "ngp":
        left = [l.split()[4] for l in cov_lines(out / "z80_rest.cov")]   # the Z80 lines only
        assert left == ["@006d"], f"{target} commands: {left}"        # RETN stays interpreted
    elif name == "commands" and target == "neogeo":
        left = [l.split()[4] for l in cov_lines(rest) if not l.startswith("# ")]
        assert left and all(x in ("@0003", "@0067", "@006b", "@0071") for x in left), f"{target} commands: {left}"   # IN/OUT
    elif name == "banks":
        # IN/OUT stay interpreted on the Neo Geo (they move the banks); the code of both banks must be compiled
        left = [l for l in cov_lines(rest) if not l.startswith("# ")]
        assert left and all(l.split()[4] in ("@0006", "@0010", "@001a") for l in left), f"{target} banks: {left}"
    elif expect_rest:
        assert remaining, f"{target} {name}: the pages past the limit should stay interpreted\n{report}"
    else:
        assert not remaining, f"{target} {name}: {remaining} Z80 misses remain\n{report}"
    note = " | ".join(l.strip() for l in report.splitlines() if "z80" in l.lower())
    print(f"{target} {name}: ok, {reported} reported, {remaining} left. {note}")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("m0recomp")
    ap.add_argument("--work", required=True)
    ap.add_argument("--target", choices=("megadrive", "ngp", "neogeo"))
    args = ap.parse_args()
    work = Path(args.work)
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    failures = []
    for target in ([args.target] if args.target else ("megadrive", "ngp", "neogeo")):
        cases = [("overlay", make_rom(target, driver(target, [OPS[0], OPS[1], OPS[0]]), work, f"{target}_overlay"), False),
                 ("saturate", make_rom(target, driver(target, OPS), work, f"{target}_saturate"), True)]
        if target == "neogeo":
            neogeo_commands(work / "commands.zip")
            cases.append(("commands", work / "commands.zip", False))
        if target == "ngp":
            (work / "commands.ngp").write_bytes(ngp_commands())
            cases.append(("commands", work / "commands.ngp", False))
        if target == "neogeo":
            banked_cart(work / "banks.zip")
            cases.append(("banks", work / "banks.zip", False))
        for name, rom, expect_rest in cases:
            try:
                check(args.m0recomp, target, name, rom, work, expect_rest)
            except (AssertionError, RuntimeError) as e:
                failures.append(f"{target} {name}")
                print(f"FAIL {target} {name}: {str(e)[-1500:]}", flush=True)
    assert len(OPS) > PAGE_LIMIT
    sys.exit(f"failed: {', '.join(failures)}" if failures else 0)


if __name__ == "__main__":
    main()
