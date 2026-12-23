#!/usr/bin/env python3
"""The Cx4's constant ROM from its formulas (fullsnes, "CX4ROM"):
   python3 tools/snes_cx4_rom.py > targets/snes/runtime/snes_cx4_rom.inc"""
from math import asin, cos, isqrt, pi, sin, tan

angle = [i * pi / 256 for i in range(128)]
words = [0xFFFFFF] + [0x800000 // i for i in range(1, 256)]
words += [isqrt(i << 40) for i in range(256)]
words += [int(0x1000000 * sin(a)) for a in angle]
words += [int(0x800000 * asin(i / 128) / (pi / 2)) for i in range(128)]
words += [int(0x10000 * tan(a)) for a in angle]
words += [min(0xFFFFFF, int(0x1000000 * cos(a))) for a in angle]
for at in range(0, 1024, 8):
    print("    " + " ".join("0x%06x," % w for w in words[at:at + 8]))
