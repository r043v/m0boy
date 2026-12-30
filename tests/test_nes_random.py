#!/usr/bin/env python3
"""Random 6502 programs on the NES: the precise builds, without coverage, from
the whole of it and from a thinned one, must end like --interp (run hash:
registers, cycle count, RAM, video).

Documented and stable unofficial opcodes, JSR, JMP (ind), a return address
pushed by hand, BRK, self-modified code in RAM, OAM DMA, NMI and the APU frame
interrupt."""

import argparse
import os
import random
import shutil
import sys
import tempfile
from pathlib import Path

FRAMES = 90
ITERATIONS = 200

# opcodes by operand: each family runs over the addressing modes it has
IMM = (0x09, 0x29, 0x49, 0x69, 0xA9, 0xC9, 0xE9, 0xA2, 0xA0, 0xE0, 0xC0, 0x0B, 0x4B, 0x6B, 0xCB, 0xEB)
ZP = (0x05, 0x25, 0x45, 0x65, 0x85, 0xA5, 0xC5, 0xE5, 0x06, 0x26, 0x46, 0x66, 0xC6, 0xE6, 0x24, 0x84, 0x86,
      0xA4, 0xA6, 0xC4, 0xE4, 0x07, 0x27, 0x47, 0x67, 0x87, 0xA7, 0xC7, 0xE7)
ZPX = (0x15, 0x35, 0x55, 0x75, 0x95, 0xB5, 0xD5, 0xF5, 0x16, 0x36, 0x56, 0x76, 0xD6, 0xF6, 0x94, 0xB4)
ZPY = (0x96, 0xB6, 0x97, 0xB7)
ABS = (0x0D, 0x2D, 0x4D, 0x6D, 0x8D, 0xAD, 0xCD, 0xED, 0x0E, 0x2E, 0x4E, 0x6E, 0xCE, 0xEE, 0x2C, 0x8C, 0x8E,
       0xAC, 0xAE, 0xCC, 0xEC, 0x0F, 0x2F, 0x4F, 0x6F, 0x8F, 0xAF, 0xCF, 0xEF)
ABSX = (0x1D, 0x3D, 0x5D, 0x7D, 0x9D, 0xBD, 0xDD, 0xFD, 0x1E, 0x3E, 0x5E, 0x7E, 0xDE, 0xFE, 0xBC, 0x1F, 0x3F)
ABSY = (0x19, 0x39, 0x59, 0x79, 0x99, 0xB9, 0xD9, 0xF9, 0xBE, 0x1B, 0x5B, 0x7B, 0xBF, 0xDB, 0xFB)
INDX = (0x01, 0x21, 0x41, 0x61, 0x81, 0xA1, 0xC1, 0xE1, 0x03, 0x83, 0xA3, 0xC3)
INDY = (0x11, 0x31, 0x51, 0x71, 0x91, 0xB1, 0xD1, 0xF1, 0x13, 0x53, 0xB3, 0xD3)
IMPLIED = (0x0A, 0x2A, 0x4A, 0x6A, 0xE8, 0xC8, 0xCA, 0x88, 0xAA, 0xA8, 0x8A, 0x98, 0x18, 0x38, 0xB8, 0xD8,
           0xF8, 0xEA, 0x1A)
BRANCHES = (0x10, 0x30, 0x50, 0x70, 0x90, 0xB0, 0xD0, 0xF0)


class Code:
    def __init__(self, org):
        self.org, self.b = org, bytearray()

    def pc(self):
        return self.org + len(self.b)

    def emit(self, *v):
        self.b += bytes(v)

    def word(self, op, v):
        self.emit(op, v & 0xFF, v >> 8)


def block(r, c, leaves):
    kind = r.randrange(17)
    zp = lambda: r.randrange(0x10, 0x60)
    ram = lambda: r.randrange(0x200, 0x300)
    if kind == 0:
        c.emit(r.choice(IMM), r.randrange(256))
    elif kind == 1:
        c.emit(r.choice(ZP), zp())
    elif kind == 2:  # the index keeps the zero page access in the data part
        c.emit(0xA2, r.randrange(16), r.choice(ZPX), zp())
    elif kind == 3:
        c.emit(0xA0, r.randrange(16), r.choice(ZPY), zp())
    elif kind == 4:
        c.word(r.choice(ABS), ram())
    elif kind == 5:
        c.word(r.choice(ABSX), ram())  # crosses into $0300 at most
    elif kind == 6:
        c.word(r.choice(ABSY), ram())
    elif kind == 7:  # pointer at $80/$81
        c.emit(0xA9, r.randrange(256), 0x85, 0x80, 0xA9, 0x02, 0x85, 0x81)
        if r.random() < 0.5:
            c.emit(0xA2, 0x10, r.choice(INDX), 0x70)
        else:
            c.emit(r.choice(INDY), 0x80)
    elif kind == 8:
        c.emit(r.choice(IMPLIED))
    elif kind == 9:  # conditional branch over an instruction
        c.emit(r.choice(BRANCHES), 1, r.choice(IMPLIED))
    elif kind == 10:
        c.word(0x20, r.choice(leaves))
    elif kind == 11:  # stack
        c.emit(*r.choice(((0x48, 0x68), (0x08, 0x28), (0x48, 0x28), (0x08, 0x68), (0xBA,))))
    elif kind == 12:  # JMP (ind)
        target = c.pc() + 14
        c.emit(0xA9, target & 0xFF, 0x85, 0x82, 0xA9, target >> 8, 0x85, 0x83)
        c.word(0x6C, 0x0082)
        c.emit(0xEA, 0xEA, 0xEA)
    elif kind == 13:  # RTS to an address pushed by hand
        target = c.pc() + 8
        c.emit(0xA9, (target - 1) >> 8, 0x48, 0xA9, (target - 1) & 0xFF, 0x48, 0x60, 0xEA)
    elif kind == 14:  # BRK and its padding byte
        c.emit(0x00, 0xEA)
    elif kind == 15:  # interrupts on or off
        c.emit(r.choice((0x58, 0x58, 0x78)))
    else:  # the routine in RAM, its immediate patched first
        c.word(0x8D, 0x0601)
        c.word(0x20, 0x0600)


def store(c, at):
    """A X Y P at `at`, all four kept."""
    c.emit(0x08)
    c.word(0x8D, at)
    c.word(0x8E, at + 1)
    c.word(0x8C, at + 2)
    c.emit(0x48, 0xBA, 0xBD, 0x02, 0x01)  # PHA; TSX; LDA $0102,X: the pushed P
    c.word(0x8D, at + 3)
    c.emit(0x68, 0x28)


def make_rom(seed) -> bytes:
    r = random.Random(seed)
    prg = bytearray(b"\xEA" * 0x8000)

    def place(c):
        prg[c.org - 0x8000:c.org - 0x8000 + len(c.b)] = c.b

    leaves = []
    lc = Code(0xE000)
    for _ in range(6):
        leaves.append(lc.pc())
        for _ in range(3):
            lc.emit(r.choice(IMPLIED))
        lc.emit(r.choice(BRANCHES), 1, 0x60, 0xC8, 0x60)
    place(lc)

    wram = Code(0xE800)  # copied to $0600: LDA #imm; EOR #n; STA $0410; RTS
    wram.emit(0xA9, 0x11, 0x49, r.randrange(256))
    wram.word(0x8D, 0x0410)
    wram.emit(0x60)
    place(wram)

    nmi = Code(0xF000)
    nmi.emit(0x48, 0xE6, 0x00, 0xA9, 0x02)
    nmi.word(0x8D, 0x4014)  # OAM DMA from $0200
    nmi.emit(0x68, 0x40)
    place(nmi)
    irq = Code(0xF040)  # APU frame counter and BRK
    irq.emit(0x48)
    irq.word(0xAD, 0x4015)
    irq.emit(0xE6, 0x01, 0x68, 0x40)
    place(irq)

    routines = []
    org = 0x9000
    for i in range(4):
        c = Code(org)
        for _ in range(r.randrange(20, 70)):
            block(r, c, leaves)
        store(c, 0x400 + i * 4)
        c.emit(0x60)
        place(c)
        routines.append(c.org)
        org += 0x800

    c = Code(0x8000)
    c.emit(0x78, 0xD8, 0xA2, 0xFF, 0x9A, 0xE8)  # SEI CLD LDX #$FF TXS INX
    c.emit(0x8A)  # TXA (0)
    loop = c.pc()
    c.emit(0x95, 0x00)
    c.word(0x9D, 0x0200)
    c.word(0x9D, 0x0400)
    c.emit(0xE8, 0xD0, (loop - (c.pc() + 3)) & 0xFF)
    c.emit(0xA2, len(wram.b) - 1)
    copy = c.pc()
    c.word(0xBD, wram.org)
    c.word(0x9D, 0x0600)
    c.emit(0xCA, 0x10, (copy - (c.pc() + 3)) & 0xFF)
    for _ in range(2):  # two vertical blanks, the PPU's warm-up
        wait = c.pc()
        c.word(0x2C, 0x2002)
        c.emit(0x10, (wait - (c.pc() + 2)) & 0xFF)
    c.emit(0xA9, 0x80)
    c.word(0x8D, 0x2000)  # NMI on
    c.emit(0xA9, 0x1E)
    c.word(0x8D, 0x2001)
    c.emit(0xA9, 0x00)
    c.word(0x8D, 0x4017)  # frame interrupt on
    c.emit(0xA9, ITERATIONS, 0x85, 0x90, 0x58)
    main = c.pc()
    for at in routines:
        for _ in range(3):
            block(r, c, leaves)
        c.word(0x20, at)
    store(c, 0x440)
    c.emit(0xC6, 0x90, 0xF0, 3)
    c.word(0x4C, main)
    end = c.pc()
    c.word(0x4C, end)
    assert c.pc() < 0x9000
    place(c)

    prg[-6:] = bytes([0x00, 0xF0, 0x00, 0x80, 0x40, 0xF0])
    return bytes([0x4E, 0x45, 0x53, 0x1A, 2, 1, 0x01, 0x00] + [0] * 8) + bytes(prg) + bytes(8192)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--m0recomp", default=os.environ.get("M0RECOMP"))
    ap.add_argument("--seeds", default="1,2,3,4")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()
    os.environ["M0RECOMP"] = args.m0recomp
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from test_nes_e2e import project, run, run_hash

    tmp = Path(tempfile.mkdtemp(prefix="nes_random_"))
    failed = []
    try:
        for seed in (int(s) for s in args.seeds.split(",")):
            d = tmp / str(seed)
            d.mkdir()
            rom = d / "random.nes"
            rom.write_bytes(make_rom(seed))
            frames = ("--frames", str(FRAMES))
            host = project(rom, d / "project", "--meta-precise")
            coverage = d / "run.cov"
            run(host, *frames, "--interp", "--coverage", coverage)
            reference = run_hash(run(host, *frames, "--interp"))
            ends = {"static": run_hash(run(host, *frames))}
            head, *lines = coverage.read_text().splitlines()
            drop = random.Random(seed)
            thin = d / "thin.cov"
            thin.write_text("\n".join([head] + [l for l in lines if drop.random() < 0.6]) + "\n")
            for name, cov in (("full", coverage), ("thin", thin)):
                host = project(rom, d / "project", "--meta-precise", "--coverage", cov)
                ends[name] = run_hash(run(host, *frames))
            wrong = [n for n, h in ends.items() if h != reference]
            print(f"seed {seed}: {reference}" + (f", differ: {wrong} {ends}" if wrong else ""), flush=True)
            if wrong:
                failed.append(seed)
    finally:
        if args.keep:
            print(tmp)
        else:
            shutil.rmtree(tmp, ignore_errors=True)
    if failed:
        raise SystemExit(f"FAIL: seeds {failed}")
    print("PASS")


if __name__ == "__main__":
    main()
