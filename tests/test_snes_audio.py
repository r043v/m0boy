#!/usr/bin/env python3
"""System-level SNES sound check for precise and fast recompilation.

A synthetic LoROM uploads an SPC700 program through the IPL ports and plays
an eight-voice BRR/DSP mix.  Generated hosts must match the interpreter's
unfiltered run line (cycles, run_hash, image_hash, audio_hash) and WAV bytes.
"""
from __future__ import annotations
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

ENV = dict(os.environ, SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="dummy")
ENV.pop("DISPLAY", None)
ENV.pop("WAYLAND_DISPLAY", None)


def wait_cc():
    if os.environ.get("M0_WAIT_CC") != "1" or not shutil.which("pgrep"):
        return
    import time
    while True:
        n = 0
        for name in ("cc1plus", "cc1"):
            p = subprocess.run(["pgrep", "-x", name], capture_output=True, text=True)
            n += len([x for x in p.stdout.split() if x])
        if n < 2:
            return
        time.sleep(2)


def run(*args):
    if str(args[0]) in ("cmake", "ninja", "cc"):
        wait_cc()
    p = subprocess.run([str(a) for a in args], env=ENV, text=True, capture_output=True)
    if p.returncode:
        print(p.stdout, p.stderr, sep="\n")
        raise SystemExit(f"failed: {' '.join(map(str, args))}")
    return p.stdout + p.stderr


class SnesAsm:
    def __init__(self, origin=0x8000):
        self.origin = origin
        self.out = bytearray()
        self.labels = {}
        self.fix = []

    def pc(self):
        return self.origin + len(self.out)

    def label(self, name):
        self.labels[name] = self.pc()

    def e(self, *bs):
        self.out.extend(bs)

    def imm(self, op, v):
        self.e(op, v & 0xFF)

    def abs(self, op, addr):
        if isinstance(addr, str):
            self.fix.append(("abs", len(self.out) + 1, addr))
            self.e(op, 0, 0)
        else:
            self.e(op, addr & 0xFF, (addr >> 8) & 0xFF)

    def rel(self, op, target):
        self.fix.append(("rel", len(self.out) + 1, target))
        self.e(op, 0)

    def resolve(self):
        for kind, pos, target in self.fix:
            addr = self.labels[target]
            if kind == "abs":
                self.out[pos] = addr & 0xFF
                self.out[pos + 1] = (addr >> 8) & 0xFF
            else:
                off = addr - (self.origin + pos + 1)
                if not -128 <= off <= 127:
                    raise ValueError((target, off))
                self.out[pos] = off & 0xFF
        return bytes(self.out), self.labels


def spc_busy():
    # INC $10; DEC $11; MOV A,$10; INC X; BRA loop
    return bytes([0xAB, 0x10, 0x8B, 0x11, 0xE4, 0x10, 0x3D, 0x2F, 0xF7])


def spc_dsp_program():
    out = bytearray()

    def wr(reg, val):
        out.extend([0x8F, reg & 0xFF, 0xF2, 0x8F, val & 0xFF, 0xF3])

    for reg, val in ((0x6C, 0x00), (0x5D, 0x04), (0x6D, 0x06), (0x7D, 0x04),
                     (0x0D, 0x40), (0x4D, 0xFF), (0x0C, 0x7F), (0x1C, 0x7F)):
        wr(reg, val)
    wr(0x00, 0x7F)
    wr(0x01, 0x7F)
    for v in range(8):
        base = v << 4
        wr(base + 0x02, 0x00)
        wr(base + 0x03, 0x10)
        wr(base + 0x07, 0x7F)
    wr(0x4C, 0xFF)
    out.extend(spc_busy())
    return bytes(out)


def spc_pad(prog, n=240):
    b = bytearray(prog)
    if len(b) > n:
        raise ValueError((len(b), n))
    b.extend([0xEA] * (n - len(b)))
    assert b[0] != 0
    return bytes(b)


def data_block():
    b = bytearray()
    for _ in range(8):
        b.extend([0x40, 0x04, 0x40, 0x04])
    b.extend([0] * (64 - len(b)))
    b.extend(bytes([0x9F, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88]) * 2)
    b.extend([0] * (96 - len(b)))
    assert b[0] != 0
    return bytes(b)


def upload_rom(block1, block2):
    a = SnesAsm(0x8000)
    a.label("reset")
    a.e(0x78, 0xD8, 0x18, 0xFB, 0xE2, 0x30)
    a.imm(0xA2, 0xFF)
    a.e(0x9A)

    def wr(port, val):
        a.imm(0xA9, val)
        a.abs(0x8D, port)

    def wait_eq(port, val, tag):
        a.label(tag)
        a.abs(0xAD, port)
        a.imm(0xC9, val)
        a.rel(0xD0, tag)

    wait_eq(0x2140, 0xAA, "waa")
    wait_eq(0x2141, 0xBB, "wbb")
    L1, L2 = len(block1), len(block2)
    wr(0x0012, 0x00); wr(0x0013, 0x90)
    wr(0x2142, 0x00); wr(0x2143, 0x02)
    a.imm(0xA0, 0)
    a.e(0xB1, 0x12); a.abs(0x8D, 0x2141)
    wr(0x2140, 0xCC)
    wait_eq(0x2140, 0xCC, "wcc1")
    wr(0x2140, 0x00)
    wait_eq(0x2140, 0x00, "wz1")
    a.e(0xC8)
    a.label("loop1")
    a.e(0xB1, 0x12); a.abs(0x8D, 0x2141)
    a.e(0x84, 0x20); a.abs(0x8C, 0x2140)
    a.label("wait1")
    a.abs(0xAD, 0x2140); a.e(0xC5, 0x20); a.rel(0xD0, "wait1")
    a.e(0xC8); a.e(0xC0, L1); a.rel(0xD0, "loop1")
    wr(0x0012, 0x00); wr(0x0013, 0x91)
    wr(0x2142, 0x00); wr(0x2143, 0x04)
    a.imm(0xA0, 0)
    a.e(0xB1, 0x12); a.abs(0x8D, 0x2141)
    wr(0x2140, L1 + 1)
    wait_eq(0x2140, L1 + 1, "wtr2")
    wr(0x2140, 0x00)
    wait_eq(0x2140, 0x00, "wz2")
    a.e(0xC8)
    a.label("loop2")
    a.e(0xB1, 0x12); a.abs(0x8D, 0x2141)
    a.e(0x84, 0x20); a.abs(0x8C, 0x2140)
    a.label("wait2")
    a.abs(0xAD, 0x2140); a.e(0xC5, 0x20); a.rel(0xD0, "wait2")
    a.e(0xC8); a.e(0xC0, L2); a.rel(0xD0, "loop2")
    wr(0x2142, 0x00); wr(0x2143, 0x02)
    wr(0x2141, 0x00)
    wr(0x2140, L2 + 1)
    wait_eq(0x2140, L2 + 1, "wexec")
    a.label("done")
    a.rel(0x80, "done")
    code, labels = a.resolve()
    rom = bytearray([0xEA] * 0x8000)
    rom[:len(code)] = code
    rom[0x1000:0x1000 + L1] = block1
    rom[0x1100:0x1100 + L2] = block2
    rom[0x7FD5] = 0x20
    rom[0x7FEA:0x7FEC] = (0x8000).to_bytes(2, "little")
    rom[0x7FFA:0x7FFC] = (0x8000).to_bytes(2, "little")
    rom[0x7FFC:0x7FFE] = (0x8000).to_bytes(2, "little")
    return bytes(rom), labels


def main():
    m0recomp = pathlib.Path(sys.argv[1]).resolve()
    root = pathlib.Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else \
        pathlib.Path(tempfile.mkdtemp(prefix="snes_audio_"))
    root.mkdir(parents=True, exist_ok=True)
    rom = root / "audio.sfc"
    rom.write_bytes(upload_rom(spc_pad(spc_dsp_program()), data_block())[0])
    seed = root / "seed"
    run(m0recomp, "--system", "snes", rom, "--target", "desktop",
        "--output-prefix", "seed", "-o", seed, "--nes-interp")
    seed_build = root / "seed-build"
    run("cmake", "-G", "Ninja", "-S", seed / "host", "-B", seed_build,
        "-DCMAKE_BUILD_TYPE=Release")
    run("cmake", "--build", seed_build, "-j1")
    cov = root / "audio.cov"
    run(seed_build / "seed_host", "--frames", "30", "--no-render", "--interp", "--coverage", cov)
    for mode, extra in (("precise", ["--meta-precise"]), ("fast", [])):
        proj = root / mode
        run(m0recomp, "--system", "snes", rom, "--target", "desktop",
            "--output-prefix", mode, "-o", proj, "--coverage", cov, *extra)
        build = root / f"{mode}-build"
        run("cmake", "-G", "Ninja", "-S", proj / "host", "-B", build,
            "-DCMAKE_BUILD_TYPE=Release")
        run("cmake", "--build", build, "-j1")
        host = build / f"{mode}_host"
        wav_n, wav_i = root / f"{mode}-native.wav", root / f"{mode}-interp.wav"
        native = run(host, "--frames", "30", "--no-render", "--wav", wav_n)
        interp = run(host, "--frames", "30", "--no-render", "--interp", "--wav", wav_i)
        print(f"{mode}: {native.strip()}")
        if native != interp:
            raise AssertionError(f"{mode}: native: {native}interpreter: {interp}")
        if wav_n.read_bytes() != wav_i.read_bytes():
            raise AssertionError(f"{mode}: WAV differs")
        samples = wav_n.read_bytes()[44:]
        if not any(samples):
            raise AssertionError(f"{mode}: silent WAV")
    print("snes audio ok")


if __name__ == "__main__":
    main()
