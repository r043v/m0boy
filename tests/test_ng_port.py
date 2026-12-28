#!/usr/bin/env python3
"""Neo Geo true-port mode (--neogeo-port) end to end on a synthetic cartridge.

The cartridge is built from scratch (no ROMs): a P chip with the NEO-GEO
signature, a VBlank handler that feeds the watchdog and acknowledges the IRQ,
a main loop that calls a drawing subroutine for every tour, and an M chip whose
Z80 sets up a YM2610 SSG tone.  The port build must emit direct C calls/returns,
resolve constant hardware ports and list its idle wait; faithful, port and
--interp must agree on the machine state, PPM image and WAV sound."""
from __future__ import annotations
import os
import re
import subprocess
import sys
import zipfile
from pathlib import Path


def be16(v):
    return (v & 0xFFFF).to_bytes(2, "big")


def be32(v):
    return (v & 0xFFFFFFFF).to_bytes(4, "big")


def cartridge_files():
    p = bytearray(0x10000)

    def put(r, at, *words):
        r[at:at + 2 * len(words)] = b"".join(be16(w) for w in words)

    def put32(r, at, v):
        r[at:at + 4] = be32(v)

    put32(p, 0, 0x10F300)
    put32(p, 4, 0x122)
    for v in range(2, 64):
        put32(p, v * 4, 0x700)
    put32(p, 0x64, 0x500)                  # level 1 VBlank autovector
    p[0x100:0x107] = b"NEO-GEO"
    p[0x107] = 0
    p[0x108], p[0x109] = 0, 1
    p[0x114] = 0
    for off in (0x116, 0x11A, 0x11E):
        put32(p, off, 0x200)
    p[0x200:0x210] = b"SYNTHETIC TEST  "
    pc = 0x122
    heads = []  # the 68000 instruction addresses, for the coverage

    def insn(at, *words):
        heads.append(at)
        put(p, at, *words)

    def emit(r, *words):
        nonlocal pc
        heads.append(pc)
        put(r, pc, *words)
        pc += 2 * len(words)

    def emit32(r, v):
        nonlocal pc
        put32(r, pc, v)
        pc += 4

    C_PORT, VBL, CNT = 0x00401FFE, 0x00100002, 0x00100004
    emit(p, 0x46FC, 0x2000)                # unmask interrupts
    mainloop = pc
    emit(p, 0x33FC, 0x0000, 0x0010, 0x0002)  # clear the VBlank flag
    emit(p, 0x343C, 999)                   # MOVE.W #999,D2
    loop = pc
    emit(p, 0x4EB9)
    emit32(p, 0x600)                       # JSR subroutine
    db = pc
    emit(p, 0x51CA, 0)
    p[db + 2:db + 4] = be16((loop - (db + 2)) & 0xFFFF)
    wait = pc
    emit(p, 0x4A79, 0x0010, 0x0002)        # TST.W $100002
    emit(p, 0x67F8)                        # BEQ.S wait
    bra = pc
    emit(p, 0x6000, 0)
    p[bra + 2:bra + 4] = be16((mainloop - (bra + 2)) & 0xFFFF)
    h = 0x500
    insn(h, 0x33FC, 0x0001, 0x0010, 0x0002); h += 8       # set the VBlank flag
    insn(h, 0x5279, 0x0010, 0x0004); h += 6               # count frames
    insn(h, 0x33FC, 0x0000, 0x0030, 0x0000); h += 8       # feed the watchdog
    insn(h, 0x33FC, 0x0004, 0x003C, 0x000C); h += 8       # acknowledge IRQ4/VBlank
    insn(h, 0x4E73); h += 2
    s = 0x600
    insn(s, 0xD280); s += 2              # ADD.L D0,D1
    insn(s, 0x5280); s += 2              # ADDQ.L #1,D0
    insn(s, 0x33C0, 0x0040, 0x1FFE); s += 6  # MOVE.W D0,$401FFE (palette)
    insn(s, 0x4E75); s += 2
    insn(0x700, 0x4E73)                  # generic interrupt handler: RTE
    chip_p = bytes(p[j ^ 1] for j in range(len(p)))

    m = bytearray(0x8000)
    z80 = bytes.fromhex(                    # YM2610 bank 0: SSG tone A, volume, loop
        "3e00d3043e40d305"
        "3e01d3043e00d305"
        "3e07d3043e38d305"
        "3e08d3043e0fd305"
        "18fe")
    m[0:len(z80)] = z80
    return chip_p, bytes(m), wait, heads


def coverage_text(heads):
    lines = ["# deepeel neogeo coverage v1: bank offset flags hits @address ~context"]
    lines += [f"00 {at:04x} 21 1 @{at:06x} ~0" for at in heads]  # all in the first P bank
    mbase = 0x30000  # P(0x10000) + BIOS(0x20000) banks
    for off in list(range(0, 32, 2)) + [32]:
        idx = mbase + off
        lines.append(f"{idx >> 14:02x} {idx & 0x3fff:04x} 21 1 @{off:04x} ~0")
    return "\n".join(lines) + "\n"


def run(*args):
    env = dict(os.environ, SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="dummy")
    r = subprocess.run([str(a) for a in args], text=True, capture_output=True, env=env)
    if r.returncode:
        raise RuntimeError(" ".join(map(str, args)) + "\n" + r.stdout + r.stderr)
    return r.stdout + r.stderr


def build(cli, work, tag, cart, cov, options, build_it=True):
    p = work / tag
    rep = run(cli, cart, "--system", "neogeo", "--target", "pc", "--coverage", cov, "-o", p, *options)
    if not build_it:
        return p, None, rep
    b = work / (tag + "_build")
    run("cmake", "-G", "Ninja", "-S", p, "-B", b, "-DCMAKE_BUILD_TYPE=Release")
    run("cmake", "--build", b, "--parallel", "1")
    return p, b / "neogeo_host", rep


def state_line(out):
    m = re.search(r"frames=(\d+) m68k_pc=([0-9a-f]+) z80_pc=([0-9a-f]+) m68k_instructions=(\d+) cycles=(\d+) faults=(\d+,\d+)", out)
    if not m:
        raise AssertionError(out)
    return m.groups()


def state_hash(out):
    m = re.search(r"state_hash=([0-9a-f]{16})", out)
    if not m:
        raise AssertionError(out)
    return m.group(1)


def main():
    cli, root = sys.argv[1], Path(sys.argv[2])
    root.mkdir(parents=True, exist_ok=True)
    chip_p, m, wait, heads = cartridge_files()
    cart = root / "cart.zip"
    with zipfile.ZipFile(cart, "w", zipfile.ZIP_STORED) as z:
        z.writestr("synth_p1.bin", chip_p)
        z.writestr("synth_m1.bin", m)
    cov = root / "seed.cov"
    cov.write_text(coverage_text(heads))
    pf, hf, _ = build(cli, root, "faithful", cart, cov, [])
    pp, hp, _ = build(cli, root, "port", cart, cov, ["--neogeo-port"])
    assert (pf / "native" / "neogeo_config.h").exists() is False
    cfg = (pp / "native" / "neogeo_config.h").read_text()
    assert "NG_PORT" in cfg and "1" in cfg, cfg
    waits = (pp / "neogeo_waits.txt").read_text()
    assert f"{wait:06x} -> {wait:06x} test+bcc idle loop" in waits, (wait, waits)
    assert (pp / "port_waits.txt").read_text() == waits
    src = "".join(f.read_text() for f in (pp / "native").glob("*.c"))
    assert "/* direct call to translated function */" in src, "no direct call"
    assert "/* direct return */" in src, "no direct return"
    assert "ng_gen_port_wr16" in src, "constant hardware port not resolved"
    out_f = run(hf, cart, "--frames", "4", "--ppm", root / "faithful.ppm", "--wav", root / "faithful.wav")
    out_p = run(hp, cart, "--frames", "4", "--ppm", root / "port.ppm", "--wav", root / "port.wav")
    out_i = run(hp, cart, "--frames", "4", "--interp", "--ppm", root / "interp.ppm", "--wav", root / "interp.wav")
    assert state_line(out_f) == state_line(out_p) == state_line(out_i), (out_f, out_p, out_i)
    assert state_hash(out_f) == state_hash(out_p) == state_hash(out_i), (out_f, out_p, out_i)
    for name in ("ppm", "wav"):
        assert (root / f"faithful.{name}").read_bytes() == (root / f"port.{name}").read_bytes()
        assert (root / f"faithful.{name}").read_bytes() == (root / f"interp.{name}").read_bytes()
    assert any((root / "port.wav").read_bytes()[44:]), "silent fixture sound"
    for tag, opts in (("ng_alias", ["--ng-port"]), ("port_all", ["--port"])):
        ap, _, rep = build(cli, root, tag, cart, cov, opts, build_it=False)
        assert "Neo Geo project" in rep, rep
        assert (ap / "native" / "neogeo_config.h").is_file(), rep
        text = "".join(f.read_text() for f in (ap / "native").glob("*.c"))
        assert "direct call to translated function" in text and "ng_gen_port_wr16" in text
    print("ng port ok")


if __name__ == "__main__":
    main()
