#!/usr/bin/env python3
"""Mega Drive true-port mode (--md-port) end to end on a synthetic ROM.

The ROM draws a red tile through VDP ports, writes the PSG, calls a
subroutine for every iteration of its compute loop, reads the HV counter and
waits for the vertical interrupt in an idle loop.  The port build must emit
direct C calls/returns, resolve constant hardware ports and list its idle
loop; both builds and --interp must agree on hashes, PPM image and WAV."""
from __future__ import annotations
import os
import re
import subprocess
import sys
from pathlib import Path


def be16(v):
    return (v & 0xFFFF).to_bytes(2, "big")


def be32(v):
    return (v & 0xFFFFFFFF).to_bytes(4, "big")


def fixture_rom():
    rom = bytearray(0x8000)

    def put(at, *words):
        p = at
        for w in words:
            rom[p:p + 2] = be16(w)
            p += 2
        return p

    def addr(at, v):
        return put(at, (v >> 16) & 0xFFFF, v & 0xFFFF)

    rom[0:4] = be32(0x00FFF000)
    rom[4:8] = be32(0x200)
    rom[0x100:0x10C] = b"SEGA GENESIS"
    rom[0x78:0x7C] = be32(0x500)  # vertical interrupt (level 6 autovector)
    pc = 0x200

    def emit(*words):
        nonlocal pc
        pc = put(pc, *words)

    def emit32(v):
        nonlocal pc
        rom[pc:pc + 4] = be32(v)
        pc += 4

    C00004, C00000, C00011, C00008, VBL = 0x00C00004, 0x00C00000, 0x00C00011, 0x00C00008, 0x00FF0000
    emit(0x33FC, 0x8F02); pc = addr(pc, C00004)       # auto increment
    emit(0x33FC, 0x8140); pc = addr(pc, C00004)       # display on
    emit(0x33FC, 0x8230); pc = addr(pc, C00004)       # plane A at $C000
    emit(0x3639); pc = addr(pc, C00008)               # constant hardware read (HV counter)
    emit(0x23FC); emit32(0xC0000000); pc = addr(pc, C00004)
    emit(0x4EB9); emit32(0x600)                        # JSR palette/PSG subroutine
    emit(0x23FC); emit32(0x40200000); pc = addr(pc, C00004)
    emit(0x33FC, 0x1000); pc = addr(pc, C00000)
    emit(0x23FC); emit32(0x40000003); pc = addr(pc, C00004)
    emit(0x33FC, 0x0001); pc = addr(pc, C00000)
    emit(0x33FC, 0x8164); pc = addr(pc, C00004)       # VBlank interrupt + display
    emit(0x46FC, 0x2000)                              # unmask interrupts
    mainloop = pc
    emit(0x4279); pc = addr(pc, VBL)                  # clear the frame flag
    emit(0x343C, 999)                                 # MOVE.W #999,D2
    loop = pc
    emit(0x4EB9); emit32(0x600)                       # JSR subroutine each tour
    db = pc
    emit(0x51CA, 0)
    rom[db + 2:db + 4] = be16((loop - (db + 2)) & 0xFFFF)
    emit(0x4A79); pc = addr(pc, VBL)                  # wait: TST.W $FF0000
    emit(0x67F8)                                      # BEQ.S wait
    bra = pc
    emit(0x6000, 0)
    rom[bra + 2:bra + 4] = be16((mainloop - (bra + 2)) & 0xFFFF)
    h = 0x500
    h = put(h, 0x33FC, 0x0001); h = addr(h, VBL)
    h = put(h, 0x23FC); rom[h:h + 4] = be32(0xC0000000); h += 4; h = addr(h, C00004)
    h = put(h, 0x33FC, 0x000E); h = addr(h, C00000)   # red backdrop each frame
    h = put(h, 0x5279, 0x00FF, 0x0004)                # ADDQ.W #1,$FF0004
    h = put(h, 0x4E73)
    s = 0x600
    s = put(s, 0xD280)                                # ADD.L D0,D1
    s = put(s, 0x5280)                                # ADDQ.L #1,D0
    s = put(s, 0x13FC, 0x0090); s = addr(s, C00011)   # PSG volume
    s = put(s, 0x4E75)
    return bytes(rom)


def run(*args, env_extra=None):
    env = dict(os.environ, SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="dummy")
    if env_extra:
        env.update(env_extra)
    r = subprocess.run([str(a) for a in args], text=True, capture_output=True, env=env)
    if r.returncode:
        raise RuntimeError(" ".join(map(str, args)) + "\n" + r.stdout + r.stderr)
    return r.stdout + r.stderr


def build(cli, work, tag, rom, options):
    p = work / tag
    report = run(cli, rom, "--system", "megadrive", "--target", "pc",
                 "--output-prefix", "md", "-o", p, *options)
    b = work / (tag + "_build")
    run("cmake", "-G", "Ninja", "-S", p, "-B", b, "-DCMAKE_BUILD_TYPE=Release")
    run("cmake", "--build", b, "--parallel", "1")
    return p, b / "md_pc", report


def hashes(out):
    m = re.search(r"run_hash=([a-f0-9]+) image_hash=([a-f0-9]+) audio_hash=([a-f0-9]+)", out)
    if not m:
        raise AssertionError(out)
    return m.groups()


def main():
    cli, root = sys.argv[1], Path(sys.argv[2])
    root.mkdir(parents=True, exist_ok=True)
    rom = root / "fixture.md"
    rom.write_bytes(fixture_rom())
    # nothing is translated without a coverage: an interpreter run records it
    _, hs, _ = build(cli, root, "seed", rom, [])
    cov = root / "fixture.cov"
    run(hs, "--frames", "4", "--interp", "--coverage", cov)
    covered = ["--coverage", cov]
    pf, hf, _ = build(cli, root, "faithful", rom, covered)
    pp, hp, report = build(cli, root, "port", rom, [*covered, "--md-port"])
    assert "true port" in report, report
    waits = (pp / "md_waits.txt").read_text()
    assert "test+bcc idle loop" in waits, waits
    src = (pp / "src" / "md_full_code.c").read_text()
    assert "/* direct call to translated function */" in src, "no direct call"
    assert "/* direct return */" in src, "no direct return"
    assert "md_gen_port_wr16" in src and "md_gen_port_rd16" in src, "constant ports not resolved"
    out_f = run(hf, "--frames", "4", "--ppm", root / "faithful.ppm", "--wav", root / "faithful.wav")
    out_p = run(hp, "--frames", "4", "--ppm", root / "port.ppm", "--wav", root / "port.wav")
    out_i = run(hp, "--frames", "4", "--interp", "--ppm", root / "interp.ppm", "--wav", root / "interp.wav")
    assert hashes(out_f) == hashes(out_p) == hashes(out_i), (out_f, out_p, out_i)
    for name in ("ppm", "wav"):
        assert (root / f"faithful.{name}").read_bytes() == (root / f"port.{name}").read_bytes()
        assert (root / f"faithful.{name}").read_bytes() == (root / f"interp.{name}").read_bytes()
    # the two option names select the same mode
    for tag, opts in (("alias", ["--megadrive-port"]), ("portall", ["--port"])):
        p = root / tag
        rep = run(cli, rom, "--system", "megadrive", "--target", "pc",
                  "--output-prefix", "md", "-o", p, *covered, *opts)
        assert "true port" in rep and (p / "md_waits.txt").is_file(), rep
    print("md port ok")


if __name__ == "__main__":
    main()
