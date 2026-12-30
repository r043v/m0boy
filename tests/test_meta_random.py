#!/usr/bin/env python3
"""Random SM83 programs: the builds compiled from their coverage, whole and
thinned, must end like --interp.

Banked calls, pushed return addresses, conditional returns, JP HL, code copied
to HRAM and to work RAM (self-modified
there), OAM DMA, HALT and timer, VBlank and STAT interrupts.  Even seeds are CGB cartridges (WRAM and VRAM
banks, general purpose HDMA), every fourth one in double speed.  Work RAM and the run
hash of the two runs are compared."""

import argparse
import random
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from gb_port_fixture import NINTENDO_LOGO

BANKS = 4
ITERATIONS = 100
FRAMES = 120


class Code:
    def __init__(self, org):
        self.org, self.b = org, bytearray()

    def pc(self):
        return self.org + len(self.b)

    def emit(self, *v):
        self.b += bytes(v)

    def word(self, op, v):
        self.emit(op, v & 0xFF, v >> 8)


def block(r, c, leaves, cgb=False):
    reg = lambda: r.choice((0, 1, 2, 3, 4, 5, 7))  # B C D E H L A
    kind = r.randrange(19 if cgb else 16)
    if kind == 16:  # WRAM bank, then a write through it
        c.emit(0x3E, r.randrange(8), 0xE0, 0x70)
        c.word(0xEA, 0xD000 + r.randrange(0x100))
        return
    if kind == 17:  # VRAM bank
        c.emit(0x3E, r.randrange(2), 0xE0, 0x4F)
        c.word(0xEA, 0x8000 + r.randrange(0x1800))
        return
    if kind == 18:  # general purpose HDMA, ROM to VRAM
        c.emit(0x3E, r.randrange(0x20), 0xE0, 0x51, 0xAF, 0xE0, 0x52)
        c.emit(0x3E, 0x80 | r.randrange(0x10), 0xE0, 0x53, 0xAF, 0xE0, 0x54)
        c.emit(0x3E, r.randrange(4), 0xE0, 0x55)
        return
    if kind == 0:
        c.emit(0x40 | reg() << 3 | reg())
    elif kind == 1:
        c.emit(0x80 | r.randrange(8) << 3 | reg())
    elif kind == 2:
        c.emit(0xC6 | r.randrange(8) << 3, r.randrange(256))
    elif kind == 3:
        c.emit(r.choice((0x04, 0x05)) | reg() << 3)
    elif kind == 4:
        c.emit(0xCB, r.randrange(32) << 3 | reg() if r.random() < 0.5 else 0x40 | r.randrange(24) << 3 | reg())
    elif kind == 5:
        c.emit(r.choice((0x07, 0x0F, 0x17, 0x1F, 0x27, 0x2F, 0x37, 0x3F, 0x03, 0x0B, 0x13, 0x1B,
                         0x09, 0x19, 0x29)))
    elif kind == 6:  # through (HL), pointed into work RAM
        c.word(0x21, 0xC200 + r.randrange(0x100))
        c.emit(r.choice((0x70, 0x71, 0x77, 0x46, 0x4E, 0x7E, 0x34, 0x35, 0x86, 0x8E, 0x96, 0xBE, 0x22, 0x32)))
    elif kind == 7:
        a, b = r.randrange(4), r.randrange(4)
        c.emit(0xC5 | a << 4)
        c.emit(0xC1 | b << 4)
    elif kind == 8:  # conditional jump over an instruction
        c.emit(r.choice((0x20, 0x28, 0x30, 0x38)), 1, 0x3C)
    elif kind == 9:
        c.word(r.choice((0xCD, 0xC4, 0xCC, 0xD4, 0xDC)), r.choice(leaves))
    elif kind == 10:  # return address pushed by hand
        c.word(0x21, c.pc() + 6)
        c.emit(0xE5, 0xC9, 0x00)
    elif kind == 11:  # JP HL
        c.word(0x21, c.pc() + 5)
        c.emit(0xE9, 0x04)
    elif kind == 12:
        c.emit(0x76, 0x00)  # halt until the timer
    elif kind == 13:
        e = r.randrange(1, 100)
        c.emit(0xE8, -e & 0xFF, 0xF8, r.randrange(256), 0xE8, e)  # reserve first: interrupts push below SP
    elif kind == 14:
        c.emit(0xCD, 0x80, 0xFF)  # the routine in HRAM
    elif kind == 15:
        c.word(0x08, 0xC400 + r.randrange(0x40) * 2)  # ld (nn),sp


def store(c, at):
    """A F B C D E H L at `at`."""
    c.word(0xEA, at)
    c.emit(0xF5, 0xC5, 0xD5, 0xE5)
    c.emit(0xF8, 0x00)  # ld hl,sp+0: HL DE BC AF
    c.emit(0x11, at + 1 & 0xFF, at + 1 >> 8)
    for _ in range(8):
        c.emit(0x2A, 0x12, 0x13)
    c.emit(0xE1, 0xD1, 0xC1, 0xF1)


def routine(r, c, leaves, count, at, cgb):
    for _ in range(count):
        block(r, c, leaves, cgb)
    store(c, at)
    c.emit(0xC9)


def make_rom(seed) -> bytes:
    r = random.Random(seed)
    cgb = seed % 2 == 0
    rom = bytearray(0x4000 * BANKS)

    def place(c, bank=0):
        at = c.org if c.org < 0x4000 else bank * 0x4000 + c.org - 0x4000
        rom[at:at + len(c.b)] = c.b
        assert len(c.b) < 0x3000

    # timer handler: count, keep every register
    timer = bytes([0xF5, 0xFA, 0x00, 0xC0, 0x3C, 0xEA, 0x00, 0xC0, 0xF1, 0xD9])
    rom[0x50:0x50 + len(timer)] = timer
    for vector, count in ((0x40, 0xC002), (0x48, 0xC003)):  # VBlank, STAT
        handler = bytes([0xF5, 0xFA, count & 0xFF, count >> 8, 0x3C, 0xEA, count & 0xFF, count >> 8, 0xF1, 0xD9])
        at = 0x60 if vector == 0x40 else 0x70
        rom[vector:vector + 3] = bytes([0xC3, at, 0x00])
        rom[at:at + len(handler)] = handler
    rom[0x100:0x104] = bytes([0x00, 0xC3, 0x50, 0x01])

    leaves = []
    lc = Code(0x2000)
    for i in range(6):
        leaves.append(lc.pc())
        for _ in range(3):
            lc.emit(0x80 | r.randrange(8) << 3 | r.choice((0, 1, 2, 3, 7)))
        lc.emit(r.choice((0xC0, 0xC8, 0xD0, 0xD8)), 0x3C, 0xC9)
    place(lc)

    banked = []
    for bank in range(1, BANKS):
        c = Code(0x4000)
        routine(r, c, leaves, r.randrange(20, 60), 0xC100 + bank * 16, cgb)
        place(c, bank)
        banked.append(bank)

    hram = Code(0xFF80)
    hram.emit(0x0C, 0xA9, 0xC9)  # inc c / xor c / ret
    dma = Code(0xFF90)
    dma.emit(0x3E, 0xC2, 0xE0, 0x46, 0x3E, 0x28, 0x3D, 0x20, 0xFD, 0xC9)  # OAM DMA from $C200, wait

    wram = Code(0x2800)  # copied to $C600, its immediate patched before each call
    wram.emit(0x3E, 0x11, 0x81, 0xEE, r.randrange(256), 0xEA, 0xC0, 0xC4, 0xC9)
    place(wram)

    c = Code(0x150)
    c.emit(0xF3, 0x31, 0xF0, 0xCF)  # the stack stays out of the banked WRAM half
    for i, v in enumerate(hram.b):
        c.emit(0x3E, v, 0xE0, 0x80 + i)
    for i, v in enumerate(dma.b):
        c.emit(0x3E, v, 0xE0, 0x90 + i)
    c.word(0x21, wram.org)
    c.word(0x11, 0xC600)
    c.emit(0x06, len(wram.b), 0x2A, 0x12, 0x13, 0x05, 0x20, 0xFA)
    c.emit(0x3E, r.choice((0x08, 0x10, 0x20, 0x40, 0x48, 0x60)), 0xE0, 0x41)  # STAT sources
    c.emit(0x3E, r.randrange(154), 0xE0, 0x45)  # LYC
    c.word(0x21, 0xC002)
    c.emit(0xAF, 0x22, 0x22)
    c.emit(0x3E, r.randrange(0x80, 0xF8), 0xE0, 0x06, 0xE0, 0x05)  # TMA, TIMA
    c.emit(0x3E, 0x05, 0xE0, 0x07, 0x3E, 0x07, 0xE0, 0xFF, 0xAF, 0xE0, 0x0F)
    c.word(0xEA, 0xC000)
    c.emit(0x3E, ITERATIONS)
    c.word(0xEA, 0xC001)
    if cgb and seed % 4 == 0:  # double speed
        c.emit(0x3E, 0x01, 0xE0, 0x4D, 0x10, 0x00)
    c.emit(0xFB)
    loop = c.pc()
    for bank in banked:
        c.emit(0x3E, bank)
        c.word(0xEA, 0x2000)
        for _ in range(3):
            block(r, c, leaves, cgb)
        c.word(0xCD, 0x4000)
        c.emit(0xF3, 0xCD, 0x90, 0xFF, 0xFB)  # DI as games do: CGB bus conflicts are the interpreter's only
    c.word(0xFA, 0xC001)
    c.word(0xEA, 0xC601)  # self-modified
    c.word(0xCD, 0xC600)
    store(c, 0xC180)
    c.word(0xFA, 0xC001)
    c.emit(0x3D)
    c.word(0xEA, 0xC001)
    c.word(0xC2, loop)
    c.emit(0xF3, 0x18, 0xFE)
    place(c)

    rom[0x104:0x134] = NINTENDO_LOGO
    rom[0x134:0x140] = b"GBL RANDOM  "
    rom[0x143] = 0x80 if cgb else 0x00
    rom[0x147], rom[0x148] = 0x01, 0x01  # MBC1, 64 KiB
    rom[0x14D] = (-sum(rom[0x134:0x14D]) - 25) & 0xFF
    return bytes(rom)


def run(cmd):
    return subprocess.check_output(cmd, text=True, stderr=subprocess.STDOUT, timeout=600)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--m0recomp", required=True)
    ap.add_argument("--seeds", default="1,2,3,4")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()
    tmp = Path(tempfile.mkdtemp(prefix="gbl_random_"))
    failed = []
    try:
        for seed in (int(s) for s in args.seeds.split(",")):
            d = tmp / str(seed)
            d.mkdir()
            rom = d / "random.gb"
            rom.write_bytes(make_rom(seed))
            project = d / "project"
            build = project / "host" / "build"
            generate = [args.m0recomp, str(rom), "--target", "pc", "--meta-precise", "-o", str(project),
                        "--output-prefix", "rnd"]
            if seed % 2 == 0:
                generate.append("--cgb")
            configure = ["cmake", "-G", "Ninja", "-S", str(project / "host"), "-B", str(build)]
            run(generate)
            run(configure)
            run(["ninja", "-C", str(build), "rnd_profile"])
            coverage = d / "run.cov"
            run([str(build / "rnd_profile"), "--interp", "--frames", str(FRAMES), "--coverage", str(coverage)])
            thin = d / "thin.cov"
            head, *lines = coverage.read_text().splitlines()
            drop = random.Random(seed)
            thin.write_text("\n".join([head] + [l for l in lines if drop.random() < 0.6]) + "\n")
            ends, interpreted = [], []
            for name, cov, extra in (("full", coverage, []), ("interp", None, ["--interp"]), ("thin", thin, [])):
                if cov:
                    run(generate + ["--coverage", str(cov)])
                    run(configure)
                    run(["ninja", "-C", str(build), "rnd_host"])
                wram = d / f"wram-{name}.bin"
                out = run([str(build / "rnd_host"), "--frames", str(FRAMES), "--dump-wram", str(wram)] + extra)
                data = wram.read_bytes()
                ends.append((data[:0x1000], out.split("run_hash ")[1].split()[0],
                             out.split("state_hash ")[1].split()[0]))
                interpreted.append(int(out.split("interp_instrs ")[1].split()[0]))
            # the run ends parked; what the program ran before must be compiled
            if interpreted[0] * 2 > interpreted[1] or not interpreted[0] < interpreted[2]:
                failed.append(f"seed {seed}: unexpected interpreted shares {interpreted}")
            if ends[0][0][1] != 0:
                failed.append(f"seed {seed}: the program did not finish ({ends[0][0][1]} left)")
            elif ends[0] != ends[1] or ends[2] != ends[1]:
                diff = [hex(0xC000 + i) for i in range(0x1000)
                        if ends[0][0][i] != ends[1][0][i] or ends[2][0][i] != ends[1][0][i]][:8]
                failed.append(f"seed {seed}: compiled and interpreted differ {[e[1:] for e in ends]} {diff}")
            else:
                print(f"seed {seed}: {ends[0][1]}, {ends[0][0][0]} timer interrupts (mod 256), "
                      f"interpreted {interpreted[0]} (thinned {interpreted[2]}) of {interpreted[1]}")
    finally:
        if args.keep:
            print(tmp)
        else:
            shutil.rmtree(tmp, ignore_errors=True)
    if failed:
        raise SystemExit("\n".join(failed))
    print("PASS")


if __name__ == "__main__":
    sys.exit(main())
