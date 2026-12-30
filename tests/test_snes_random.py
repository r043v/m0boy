#!/usr/bin/env python3
"""Random 65C816 programs on the SNES: the precise builds, without coverage,
from the whole of it and from a thinned one, must print the same summary as
--interp.

Every addressing mode, both accumulator and index widths, emulation mode
excursions, three direct pages and two data banks, block moves, calls through
tables, self-modified code in WRAM, BRK, COP, WAI, NMI and the V timer IRQ."""

import argparse
import os
import random
import shutil
import subprocess
import tempfile
from pathlib import Path

FRAMES = 60
ITERATIONS = 150

IMM_M = (0x09, 0x29, 0x49, 0x69, 0x89, 0xA9, 0xC9, 0xE9)
IMM_X = (0xA0, 0xA2, 0xC0, 0xE0)
DP = (0x05, 0x25, 0x45, 0x65, 0x85, 0xA5, 0xC5, 0xE5, 0x24, 0x64, 0x84, 0x86, 0xA4, 0xA6, 0xC4, 0xE4,
      0x06, 0x26, 0x46, 0x66, 0xC6, 0xE6, 0x04, 0x14)
DPX = (0x15, 0x35, 0x55, 0x75, 0x95, 0xB5, 0xD5, 0xF5, 0x16, 0x36, 0x56, 0x76, 0xD6, 0xF6, 0x34, 0x74, 0x94, 0xB4)
DPY = (0x96, 0xB6)
ABS = (0x0D, 0x2D, 0x4D, 0x6D, 0x8D, 0xAD, 0xCD, 0xED, 0x2C, 0x8C, 0x8E, 0xAC, 0xAE, 0xCC, 0xEC, 0x9C,
       0x0E, 0x2E, 0x4E, 0x6E, 0xCE, 0xEE, 0x0C, 0x1C)
ABSX = (0x1D, 0x3D, 0x5D, 0x7D, 0x9D, 0xBD, 0xDD, 0xFD, 0x3C, 0x9E, 0xBC, 0x1E, 0x3E, 0x5E, 0x7E, 0xDE, 0xFE)
ABSY = (0x19, 0x39, 0x59, 0x79, 0x99, 0xB9, 0xD9, 0xF9, 0xBE)
LONG = (0x0F, 0x2F, 0x4F, 0x6F, 0x8F, 0xAF, 0xCF, 0xEF)
LONGX = (0x1F, 0x3F, 0x5F, 0x7F, 0x9F, 0xBF, 0xDF, 0xFF)
IND = (0x12, 0x32, 0x52, 0x72, 0x92, 0xB2, 0xD2, 0xF2)
INDX = (0x01, 0x21, 0x41, 0x61, 0x81, 0xA1, 0xC1, 0xE1)
INDY = (0x11, 0x31, 0x51, 0x71, 0x91, 0xB1, 0xD1, 0xF1)
INDL = (0x07, 0x27, 0x47, 0x67, 0x87, 0xA7, 0xC7, 0xE7)
INDLY = (0x17, 0x37, 0x57, 0x77, 0x97, 0xB7, 0xD7, 0xF7)
SR = (0x03, 0x23, 0x43, 0x63, 0x83, 0xA3, 0xC3, 0xE3)
SRY = (0x13, 0x33, 0x53, 0x73, 0x93, 0xB3, 0xD3, 0xF3)
IMPLIED = (0x0A, 0x2A, 0x4A, 0x6A, 0x1A, 0x3A, 0xE8, 0xC8, 0xCA, 0x88, 0xAA, 0xA8, 0x8A, 0x98, 0x9B, 0xBB,
           0xEB, 0x18, 0x38, 0xB8, 0xD8, 0xF8, 0xEA, 0x3B, 0x7B)
BRANCHES = (0x10, 0x30, 0x50, 0x70, 0x90, 0xB0, 0xD0, 0xF0)
TABLE = 0xE900


class Code:
    """Code at `org`, with the M and X widths it will run under."""

    def __init__(self, org):
        self.org, self.b, self.m, self.x = org, bytearray(), 1, 1

    def pc(self):
        return self.org + len(self.b)

    def emit(self, *v):
        self.b += bytes(v)

    def word(self, op, v):
        self.emit(op, v & 0xFF, v >> 8)

    def imm(self, op, v, narrow):
        self.emit(op, v & 0xFF) if narrow else self.word(op, v & 0xFFFF)

    def widths(self, m, x):
        set_, clear = (m << 5 | x << 4), (not m) << 5 | (not x) << 4
        if clear:
            self.emit(0xC2, clear)
        if set_:
            self.emit(0xE2, set_)
        self.m, self.x = m, x

    def index(self, op, v):
        self.imm(op, v, self.x)


def pointer(r, c):
    """$80-$82 point into the data page, through bank 0 or $7E."""
    m = c.m
    c.widths(1, c.x)
    for at, v in ((0x80, 0x00), (0x81, 0x02), (0x82, r.choice((0x00, 0x7E)))):
        c.emit(0xA9, v, 0x85, at)
    c.widths(m, c.x)


def drop(c):
    """Pull the two bytes an instruction pushed."""
    c.emit(*(0x68,) * (2 if c.m else 1))


def block(r, c, leaves):
    kind = r.randrange(30)
    dp = lambda: r.randrange(0x10, 0x60)
    ram = lambda: r.randrange(0x200, 0x2F0)
    if kind == 0:
        c.imm(r.choice(IMM_M), r.randrange(65536), c.m)
    elif kind == 1:
        c.imm(r.choice(IMM_X), r.randrange(65536), c.x)
    elif kind == 2:
        c.emit(r.choice(DP), dp())
    elif kind == 3:
        c.index(0xA2, r.randrange(16))
        c.emit(r.choice(DPX), dp())
    elif kind == 4:
        c.index(0xA0, r.randrange(16))
        c.emit(r.choice(DPY), dp())
    elif kind == 5:
        c.word(r.choice(ABS), ram())
    elif kind == 6:
        c.index(0xA2, r.randrange(16))
        c.word(r.choice(ABSX), ram())
    elif kind == 7:
        c.index(0xA0, r.randrange(16))
        c.word(r.choice(ABSY), ram())
    elif kind == 8:
        op = r.choice(LONG + LONGX)
        if op in LONGX:
            c.index(0xA2, r.randrange(16))
        c.word(op, ram())
        c.emit(r.choice((0x00, 0x7E, 0x80)))
    elif kind == 9:
        pointer(r, c)
        family = r.choice((IND, INDX, INDY, INDL, INDLY))
        if family is INDX:
            c.index(0xA2, 0x10)
            c.emit(r.choice(family), 0x70)
        else:
            if family in (INDY, INDLY):
                c.index(0xA0, r.randrange(16))
            c.emit(r.choice(family), 0x80)
    elif kind == 10:  # stack relative, direct and through a pushed pointer
        c.word(0xF4, ram())
        if r.random() < 0.5:
            c.emit(r.choice(SR), 1)
        else:
            c.index(0xA0, r.randrange(16))
            c.emit(r.choice(SRY), 1)
        drop(c)
    elif kind in (11, 12):
        c.emit(r.choice(IMPLIED))
    elif kind == 13:
        c.emit(r.choice(BRANCHES), 1, r.choice(IMPLIED))
    elif kind == 14:  # a leaf under the current widths, near or long
        at = r.choice(leaves)
        c.word(0x20, at) if at < 0xE400 else (c.word(0x22, at), c.emit(0x80))
    elif kind == 15:
        c.widths(r.randrange(2), r.randrange(2))
    elif kind == 16:  # widths undone by PLP
        m, x = c.m, c.x
        c.emit(0x08)
        c.widths(r.randrange(2), r.randrange(2))
        c.imm(r.choice(IMM_M), r.randrange(65536), c.m)
        c.emit(0x28)
        c.m, c.x = m, x
    elif kind == 17:  # push and pull at one width
        c.emit(*r.choice(((0x48, 0x68), (0xDA, 0xFA), (0x5A, 0x7A), (0x0B, 0x2B), (0x8B, 0xAB))))
        if r.random() < 0.3:
            c.emit(0xD4, 0x80)  # PEI
            drop(c)
    elif kind == 18:  # move the direct page
        c.word(0xF4, r.choice((0x0000, 0x0000, 0x0300, 0x0301)))
        c.emit(0x2B)
    elif kind == 19:  # data bank
        m = c.m
        c.widths(1, c.x)
        c.emit(0xA9, r.choice((0x00, 0x7E)), 0x48, 0xAB)
        c.widths(m, c.x)
    elif kind == 20:  # block move, DBR left on the destination
        m, x = c.m, c.x
        c.widths(0, 0)
        c.imm(0xA9, r.randrange(8), 0)
        c.imm(0xA2, ram(), 0)
        c.imm(0xA0, 0x500 + r.randrange(32), 0)
        c.emit(r.choice((0x54, 0x44)), r.choice((0x00, 0x7E)), r.choice((0x00, 0x7E)))
        c.widths(m, x)
    elif kind == 21:  # through the table
        c.index(0xA2, 2 * r.randrange(4))
        c.word(0xFC, TABLE)
    elif kind == 22:  # JMP (abs) and JML [abs] through WRAM
        m = c.m
        c.widths(0, c.x)
        long = r.random() < 0.5
        target = c.pc() + (17 if long else 9)
        c.imm(0xA9, target, 0)
        c.word(0x8D, 0x0710)
        if long:
            c.imm(0xA9, 0x0080, 0)
            c.word(0x8D, 0x0712)
            c.word(0xDC, 0x0710)
            c.emit(0xEA, 0xEA)
        else:
            c.word(0x6C, 0x0710)
        c.widths(m, c.x)
    elif kind == 23:  # PER and BRL
        c.emit(0x62, 3, 0)
        c.emit(0x82, 1, 0, 0xEA)
        m = c.m
        c.widths(0, c.x)
        c.emit(0x68)
        c.widths(m, c.x)
    elif kind == 24:  # BRK, COP or WDM and their operand
        c.emit(r.choice((0x00, 0x02, 0x42)), r.randrange(256))
    elif kind == 25:
        c.emit(r.choice((0x58, 0x58, 0x78)))
    elif kind == 26:
        c.emit(0xCB)  # WAI
    elif kind == 27:  # emulation mode and back, S restored
        m, x = c.m, c.x
        c.widths(0, 0)
        c.emit(0x3B)
        c.word(0x8D, 0x0700)
        c.emit(0x38, 0xFB)
        c.m = c.x = 1
        for _ in range(r.randrange(1, 6)):
            k = r.randrange(4)
            if k == 0:
                c.emit(r.choice(IMM_M), r.randrange(256))
            elif k == 1:
                c.emit(r.choice(DP), dp())
            elif k == 2:
                c.word(r.choice(ABSX), ram())
            else:
                c.emit(r.choice(IMPLIED))
        c.emit(0x18, 0xFB)
        c.widths(0, c.x)
        c.word(0xAD, 0x0700)
        c.emit(0x1B)
        c.widths(m, x)
    elif kind == 28:  # the routine in WRAM, its immediate patched first
        m = c.m
        c.widths(1, c.x)
        c.word(0x8D, 0x0601)
        c.word(0x20, 0x0600)
        c.widths(m, c.x)
    else:  # decimal arithmetic
        c.emit(0xF8)
        c.imm(r.choice((0x69, 0xE9)), r.randrange(65536), c.m)
        c.emit(0xD8)


def store(c, at):
    """A X Y D B at `at`; flags and widths kept."""
    m, x = c.m, c.x
    c.emit(0x08)
    c.widths(0, 0)
    c.word(0x8F, at), c.emit(0x00)
    c.emit(0x8A), c.word(0x8F, at + 2), c.emit(0x00)
    c.emit(0x98), c.word(0x8F, at + 4), c.emit(0x00)
    c.emit(0x7B), c.word(0x8F, at + 6), c.emit(0x00)
    c.widths(1, 0)
    c.emit(0x8B, 0x68), c.word(0x8F, at + 8), c.emit(0x00)
    c.emit(0x28)
    c.m, c.x = m, x


def make_rom(seed) -> bytes:
    r = random.Random(seed)
    prg = bytearray(b"\xEA" * 0x8000)

    def place(c):
        assert c.org - 0x8000 + len(c.b) <= 0x7F00
        prg[c.org - 0x8000:c.org - 0x8000 + len(c.b)] = c.b

    # leaves: no immediates, so the same bytes run at every width
    leaves = []
    near, far = Code(0xE000), Code(0xE400)
    for c, ret in ((near, 0x60), (far, 0x6B)):
        for _ in range(4):
            leaves.append(c.pc())
            for _ in range(3):
                c.emit(r.choice(IMPLIED))
            c.emit(r.choice(BRANCHES), 1, ret, 0xC8, ret)
        place(c)
    for i in range(4):
        prg[TABLE - 0x8000 + 2 * i:TABLE - 0x8000 + 2 * i + 2] = leaves[i].to_bytes(2, "little")

    wram = Code(0xE800)  # copied to $0600: LDA #imm; EOR #n; STA $00:0410; RTS
    wram.emit(0xA9, 0x11, 0x49, r.randrange(256), 0x8F, 0x10, 0x04, 0x00, 0x60)
    place(wram)

    def handler(at, counter, ack):
        h = Code(at)
        h.emit(0xC2, 0x30, 0x48, 0xE2, 0x20)
        if ack:
            h.word(0xAF, ack), h.emit(0x00)
        h.word(0xAF, counter), h.emit(0x00)
        h.emit(0x1A)
        h.word(0x8F, counter), h.emit(0x00)
        h.emit(0xC2, 0x20, 0x68, 0x40)
        place(h)

    handler(0xF000, 0x0720, 0x4210)  # NMI
    handler(0xF040, 0x0721, 0x4211)  # IRQ
    handler(0xF080, 0x0722, 0)       # BRK
    handler(0xF0C0, 0x0723, 0)       # COP
    emu = Code(0xF100)  # emulation IRQ and BRK share the vector
    emu.emit(0x48)
    emu.word(0xAF, 0x4211), emu.emit(0x00)
    emu.emit(0x68, 0x40)
    place(emu)

    routines = []
    org = 0x9000
    for i in range(4):
        c = Code(org)
        m, x = r.randrange(2), r.randrange(2)
        c.emit(0x08, 0x8B, 0x0B)  # PHP PHB PHD
        c.emit(0xE2, 0x30)
        c.widths(m, x)
        for _ in range(r.randrange(20, 80)):
            block(r, c, leaves)
        store(c, 0x400 + i * 16)
        c.emit(0x2B, 0xAB, 0x28, 0x60)
        place(c)
        routines.append(c.org)
        org += 0x1000

    c = Code(0x8000)
    c.emit(0x78, 0x18, 0xFB, 0xD8)  # SEI, native, CLD
    c.widths(0, 0)
    c.imm(0xA2, 0x1FFF, 0)
    c.emit(0x9A)
    c.imm(0xA2, 0x0000, 0)
    loop = c.pc()
    c.emit(0x8A)
    c.word(0x9D, 0x0000)
    c.word(0x9D, 0x0200)
    c.word(0x9D, 0x0400)
    c.emit(0xE8, 0xE8)
    c.imm(0xE0, 0x0100, 0)
    c.emit(0xD0, (loop - (c.pc() + 2)) & 0xFF)
    c.widths(1, 0)
    c.imm(0xA2, len(wram.b) - 1, 0)
    copy = c.pc()
    c.word(0xBD, wram.org)
    c.word(0x9D, 0x0600)
    c.emit(0xCA, 0x10, (copy - (c.pc() + 3)) & 0xFF)
    for reg, v in ((0x4207, 0x40), (0x4208, 0), (0x4209, 0x64), (0x420A, 0), (0x4200, 0xA0), (0x2100, 0x0F)):
        c.emit(0xA9, v)
        c.word(0x8D, reg)
    c.emit(0xA9, ITERATIONS, 0x85, 0x90, 0x58)
    c.widths(1, 1)
    main = c.pc()
    for at in routines:
        c.widths(r.randrange(2), r.randrange(2))
        for _ in range(3):
            block(r, c, leaves)
        c.word(0x20, at)
        store(c, 0x440)
        c.emit(0xE2, 0x30, 0xF4, 0, 0, 0x2B, 0x4B, 0xAB)  # D = 0, DBR = PBR
        c.m = c.x = 1
    c.emit(0xC6, 0x90, 0xF0, 3)
    c.word(0x4C, main)
    end = c.pc()
    c.word(0x4C, end)
    assert c.pc() < 0x9000
    place(c)

    prg[0x7FD5] = 0x20
    for at, v in ((0x7FE4, 0xF0C0), (0x7FE6, 0xF080), (0x7FEA, 0xF000), (0x7FEE, 0xF040), (0x7FF4, 0xF100),
                  (0x7FFA, 0xF100), (0x7FFC, 0x8000), (0x7FFE, 0xF100)):
        prg[at:at + 2] = v.to_bytes(2, "little")
    return bytes(prg)


def run(*args):
    return subprocess.check_output([str(a) for a in args], text=True, stderr=subprocess.STDOUT)


def summary(host, *options):
    return [l for l in run(host, "--frames", FRAMES, *options).splitlines() if l.startswith("frames=")][0]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--m0recomp", default=os.environ.get("M0RECOMP"))
    ap.add_argument("--seeds", default="1,2,3,8")  # 8: IRQ unmasked by CLI
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()

    tmp = Path(tempfile.mkdtemp(prefix="snes_random_"))
    failed = []
    try:
        for seed in (int(s) for s in args.seeds.split(",")):
            d = tmp / str(seed)
            d.mkdir()
            rom = d / "random.sfc"
            rom.write_bytes(make_rom(seed))

            def project(name, *options):
                out, build = d / name, d / (name + "-build")
                run(args.m0recomp, "--system", "snes", rom, "--target", "desktop", "--output-prefix", "synth",
                    "-o", out, *options)
                run("cmake", "-G", "Ninja", "-S", out / "host", "-B", build)
                run("cmake", "--build", build)
                return build / "synth_host"

            coverage = d / "run.cov"
            host = project("seed", "--nes-interp")
            run(host, "--frames", FRAMES, "--interp", "--coverage", coverage)
            reference = summary(host, "--interp")
            head, *lines = coverage.read_text().splitlines()
            drop = random.Random(seed)
            thin = d / "thin.cov"
            thin.write_text("\n".join([head] + [l for l in lines if drop.random() < 0.6]) + "\n")
            ends = {name: summary(project(name, "--meta-precise", "--coverage", cov))
                    for name, cov in (("full", coverage), ("thin", thin))}
            wrong = [n for n, s in ends.items() if s != reference]
            print(f"seed {seed}: {reference}", flush=True)
            for n in wrong:
                print(f"  {n}: {ends[n]}", flush=True)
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
