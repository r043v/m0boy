#!/usr/bin/env python3
"""Random HuC6280 programs on the PC Engine: the precise builds, without
coverage, from the whole of it and from a thinned one, must end like --interp.

65C02 and HuC6280 instructions (T flag, block transfers, bit branches, speed
switches, TAM/TMA), JSR/BSR, table jumps, self-modified code in RAM, BRK, the
VDC and timer interrupts."""

import argparse
import os
import random
import shutil
import sys
import tempfile
from pathlib import Path

FRAMES = 60
ITERATIONS = 200

IMM = (0x09, 0x29, 0x49, 0x69, 0x89, 0xA9, 0xC9, 0xE9, 0xA2, 0xA0, 0xE0, 0xC0)
ZP = (0x05, 0x25, 0x45, 0x65, 0x85, 0xA5, 0xC5, 0xE5, 0x06, 0x26, 0x46, 0x66, 0xC6, 0xE6, 0x24, 0x84, 0x86,
      0xA4, 0xA6, 0xC4, 0xE4, 0x64, 0x04, 0x14) + tuple(range(0x07, 0x100, 0x10))
ZPX = (0x15, 0x35, 0x55, 0x75, 0x95, 0xB5, 0xD5, 0xF5, 0x16, 0x36, 0x56, 0x76, 0xD6, 0xF6, 0x94, 0xB4, 0x34, 0x74)
ZPY = (0x96, 0xB6)
ABS = (0x0D, 0x2D, 0x4D, 0x6D, 0x8D, 0xAD, 0xCD, 0xED, 0x0E, 0x2E, 0x4E, 0x6E, 0xCE, 0xEE, 0x2C, 0x8C, 0x8E,
       0xAC, 0xAE, 0xCC, 0xEC, 0x9C, 0x0C, 0x1C)
ABSX = (0x1D, 0x3D, 0x5D, 0x7D, 0x9D, 0xBD, 0xDD, 0xFD, 0x1E, 0x3E, 0x5E, 0x7E, 0xDE, 0xFE, 0xBC, 0x3C, 0x9E)
ABSY = (0x19, 0x39, 0x59, 0x79, 0x99, 0xB9, 0xD9, 0xF9, 0xBE)
INDX = (0x01, 0x21, 0x41, 0x61, 0x81, 0xA1, 0xC1, 0xE1)
INDY = (0x11, 0x31, 0x51, 0x71, 0x91, 0xB1, 0xD1, 0xF1)
IND = (0x12, 0x32, 0x52, 0x72, 0x92, 0xB2, 0xD2, 0xF2)
IMPLIED = (0x0A, 0x2A, 0x4A, 0x6A, 0xE8, 0xC8, 0xCA, 0x88, 0xAA, 0xA8, 0x8A, 0x98, 0x18, 0x38, 0xB8, 0xD8,
           0xF8, 0xEA, 0x1A, 0x3A, 0x02, 0x22, 0x42, 0x62, 0x82, 0xC2)
BRANCHES = (0x10, 0x30, 0x50, 0x70, 0x90, 0xB0, 0xD0, 0xF0, 0x80)
TABLE = 0xFE00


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
    kind = r.randrange(24)
    zp = lambda: r.randrange(0x10, 0x60)
    ram = lambda: r.randrange(0x2200, 0x2300)
    if kind == 0:
        c.emit(r.choice(IMM), r.randrange(256))
    elif kind == 1:
        c.emit(r.choice(ZP), zp())
    elif kind == 2:
        c.emit(0xA2, r.randrange(16), r.choice(ZPX), zp())
    elif kind == 3:
        c.emit(0xA0, r.randrange(16), r.choice(ZPY), zp())
    elif kind == 4:
        c.word(r.choice(ABS), ram())
    elif kind == 5:
        c.word(r.choice(ABSX), ram())
    elif kind == 6:
        c.word(r.choice(ABSY), ram())
    elif kind == 7:  # pointer at $80/$81
        c.emit(0xA9, r.randrange(256), 0x85, 0x80, 0xA9, 0x22, 0x85, 0x81)
        k = r.randrange(3)
        if k == 0:
            c.emit(0xA2, 0x10, r.choice(INDX), 0x70)
        else:
            c.emit(r.choice(INDY if k == 1 else IND), 0x80)
    elif kind == 8:
        c.emit(r.choice(IMPLIED))
    elif kind == 9:
        c.emit(r.choice(BRANCHES), 1, r.choice(IMPLIED))
    elif kind == 10:
        c.word(0x20, r.choice(leaves))
    elif kind == 11:
        c.emit(*r.choice(((0x48, 0x68), (0x08, 0x28), (0x48, 0x28), (0x08, 0x68), (0xDA, 0xFA), (0x5A, 0x7A))))
    elif kind == 12:  # T flag: the operation works on the zero page byte at X
        c.emit(0xA2, zp(), 0xF4)
        if r.random() < 0.5:
            c.emit(r.choice((0x09, 0x29, 0x49, 0x69)), r.randrange(256))
        else:
            c.emit(r.choice((0x05, 0x25, 0x45, 0x65)), zp())
    elif kind == 13:  # TST
        k = r.randrange(4)
        imm = r.randrange(256)
        if k == 0:
            c.emit(0x83, imm, zp())
        elif k == 1:
            a = ram()
            c.emit(0x93, imm, a & 0xFF, a >> 8)
        elif k == 2:
            c.emit(0xA3, imm, r.randrange(0x10, 0x40))
        else:
            a = ram()
            c.emit(0xB3, imm, a & 0xFF, a >> 8)
    elif kind == 14:  # BBR/BBS over an instruction
        c.emit(r.choice(tuple(range(0x0F, 0x100, 0x10))), zp(), 1, r.choice(IMPLIED))
    elif kind == 15:  # block transfers
        op = r.choice((0x73, 0xC3, 0xD3, 0xF3))
        src, dst = r.randrange(0x2240, 0x22C0), r.randrange(0x2540, 0x25C0)
        n = r.randrange(1, 33)
        c.emit(op, src & 0xFF, src >> 8, dst & 0xFF, dst >> 8, n, 0)
    elif kind == 16:
        c.emit(r.choice((0x54, 0xD4)))
    elif kind == 17:  # a banked read through MPR5, and MPR read back
        c.emit(0xA9, r.choice((2, 3)), 0x53, 0x20)
        c.word(0xAD, 0xA000 + r.randrange(256))
        if r.random() < 0.5:
            c.emit(0x43, r.choice((0x20, 0x40, 0x80)))
    elif kind == 18:  # BSR
        c.emit(0x44, 2, 0x80, 2, 0xE8, 0x60)
    elif kind == 19:  # through the table
        c.emit(0xA2, 2 * r.randrange(4))
        if r.random() < 0.5:
            c.word(0x6C, TABLE + 8)
        else:
            target = c.pc() + 15  # JMP (abs,X) to the next instruction, through RAM
            c.emit(0xA9, target & 0xFF)
            c.word(0x8D, 0x2700)
            c.emit(0xA9, target >> 8)
            c.word(0x8D, 0x2701)
            c.emit(0xA2, 0x00)
            c.word(0x7C, 0x2700)
    elif kind == 20:  # RTS to an address pushed by hand
        target = c.pc() + 8
        c.emit(0xA9, (target - 1) >> 8, 0x48, 0xA9, (target - 1) & 0xFF, 0x48, 0x60, 0xEA)
    elif kind == 21:
        c.emit(0x00, 0xEA)
    elif kind == 22:
        c.emit(r.choice((0x58, 0x58, 0x78)))
    else:  # the routine in RAM, its immediate patched first
        c.word(0x8D, 0x2601)
        c.word(0x20, 0x2600)


def store(c, at):
    c.emit(0x08)
    c.word(0x8D, at)
    c.word(0x8E, at + 1)
    c.word(0x8C, at + 2)
    c.emit(0x48, 0xBA, 0xBD, 0x02, 0x21)  # the pushed P
    c.word(0x8D, at + 3)
    c.emit(0x68, 0x28)


def make_rom(seed) -> bytes:
    r = random.Random(seed)
    rom = bytearray(b"\xEA" * 0x8000)

    def place(c, bank=0):
        at = bank * 0x2000 + (c.org & 0x1FFF)
        assert (c.org & 0x1FFF) + len(c.b) <= 0x1FF0
        rom[at:at + len(c.b)] = c.b

    for i in range(0x4000):  # banks 2 and 3: data read through MPR5
        rom[0x4000 + i] = r.randrange(256)

    leaves = []
    lc = Code(0xF800)
    for _ in range(6):
        leaves.append(lc.pc())
        for _ in range(3):
            lc.emit(r.choice(IMPLIED))
        lc.emit(r.choice(BRANCHES), 1, 0x60, 0xC8, 0x60)
    place(lc)
    jumps = Code(0xF900)  # JMP (TABLE+8) lands on an RTS: the caller's caller
    jumps.emit(0x60)
    place(jumps)

    wram = Code(0xF980)  # copied to $2600: LDA #imm; EOR #n; STA $2410; RTS
    wram.emit(0xA9, 0x11, 0x49, r.randrange(256), 0x8D, 0x10, 0x24, 0x60)
    place(wram)

    def handler(at, counter, ack, store_ack):
        h = Code(at)
        h.emit(0x48)
        if ack is not None:
            h.word(0x8D if store_ack else 0xAD, ack)
        h.word(0xEE, counter)
        h.emit(0x68, 0x40)
        place(h)

    handler(0xFA00, 0x2720, 0x0000, False)  # VDC
    handler(0xFA40, 0x2721, 0x1403, True)   # timer
    handler(0xFA80, 0x2722, None, False)    # BRK

    routines = []
    for i, (org, bank) in enumerate(((0xE800, 0), (0xF000, 0), (0xC000, 1), (0xD000, 1))):
        c = Code(org)
        for _ in range(r.randrange(20, 60)):
            block(r, c, leaves)
        store(c, 0x2400 + i * 4)
        c.emit(0x60)
        place(c, bank)
        routines.append(c.org)

    c = Code(0xE000)
    c.emit(0x78, 0xD4, 0xD8, 0xA2, 0xFF, 0x9A)  # SEI CSH CLD LDX #$FF TXS
    c.emit(0xA9, 0xFF, 0x53, 0x01, 0xA9, 0xF8, 0x53, 0x02)  # I/O at 0, RAM at $2000
    c.emit(0xA9, 0x01, 0x53, 0x40, 0xA9, 0x02, 0x53, 0x20)  # bank 1 at $C000, 2 at $A000
    c.emit(0x62)
    c.word(0x8D, 0x2000)
    c.emit(0x73, 0x00, 0x20, 0x01, 0x20, 0xFF, 0x07)  # TII: clear the RAM
    c.emit(0x73, wram.org & 0xFF, wram.org >> 8, 0x00, 0x26, len(wram.b), 0)
    for reg, lo, hi in ((5, 0x08, 0x00),):  # VDC control: vertical blank interrupt
        c.emit(0xA9, reg)
        c.word(0x8D, 0x0000)
        c.emit(0xA9, lo)
        c.word(0x8D, 0x0002)
        c.emit(0xA9, hi)
        c.word(0x8D, 0x0003)
    c.emit(0xA9, 0x05)
    c.word(0x8D, 0x0C00)
    c.emit(0xA9, 0x01)
    c.word(0x8D, 0x0C01)
    c.emit(0xA9, 0x00)
    c.word(0x8D, 0x1402)
    c.emit(0xA9, ITERATIONS, 0x85, 0x90, 0x58)
    main = c.pc()
    for at in routines:
        for _ in range(3):
            block(r, c, leaves)
        c.word(0x20, at)
    store(c, 0x2440)
    c.emit(0xC6, 0x90, 0xF0, 3)
    c.word(0x4C, main)
    end = c.pc()
    c.word(0x4C, end)
    assert c.pc() < 0xE800
    place(c)

    for i in range(4):
        rom[0x1E00 + 2 * i:0x1E02 + 2 * i] = leaves[i].to_bytes(2, "little")
    rom[0x1E08:0x1E0A] = (0xF900).to_bytes(2, "little")
    for at, v in ((0x1FF6, 0xFA80), (0x1FF8, 0xFA00), (0x1FFA, 0xFA40), (0x1FFC, 0xFA80), (0x1FFE, 0xE000)):
        rom[at:at + 2] = v.to_bytes(2, "little")
    return bytes(rom)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--m0recomp", default=os.environ.get("M0RECOMP"))
    ap.add_argument("--seeds", default="1,2,3,4")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import test_pce_e2e as e2e
    e2e.M0RECOMP = args.m0recomp

    tmp = Path(tempfile.mkdtemp(prefix="pce_random_"))
    failed = []
    try:
        for seed in (int(s) for s in args.seeds.split(",")):
            d = tmp / str(seed)
            d.mkdir()
            rom = d / "random.pce"
            rom.write_bytes(make_rom(seed))
            frames = ("--frames", str(FRAMES))
            interp = e2e.project(rom, d / "interp", "--nes-interp")
            coverage = d / "run.cov"
            e2e.run(interp, *frames, "--coverage", coverage)
            reference = e2e.run_hash(e2e.run(interp, *frames))
            head, *lines = coverage.read_text().splitlines()
            drop = random.Random(seed)
            thin = d / "thin.cov"
            thin.write_text("\n".join([head] + [l for l in lines if drop.random() < 0.6]) + "\n")
            ends = {}
            for name, cov in (("full", coverage), ("thin", thin)):
                host = e2e.project(rom, d / name, "--meta-precise", "--coverage", cov)
                ends[name] = e2e.run_hash(e2e.run(host, *frames))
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
