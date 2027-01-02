#!/usr/bin/env python3
"""Writes runtime/p8_font.h from the official PICO-8 font sheet, which
Lexaloffle publishes under CC0 (https://www.lexaloffle.com/pico-8.php?page=faq,
image /gfx/pico-8_font_022.png, 512x512: 16x16 cells of 8x8 pixels, scaled 4x).

usage: font.py pico-8_font_022.png p8_font.h
"""
import sys

from PIL import Image

HEAD = """#ifndef P8_FONT_H
#define P8_FONT_H

/* The PICO-8 font, CC0 (Lexaloffle): 128x128 pixels, 4 bits each, left pixel in
 * the low nibble, ink in colour 7. Written by tools/font.py from the official
 * sheet. */
#include <stdint.h>
#include "p8_rom.h"

static const uint8_t font_map[] P8_ROM = {
"""


def main():
    sheet = Image.open(sys.argv[1]).convert("L")
    if sheet.size != (512, 512):
        raise SystemExit("unexpected sheet size")
    ink = lambda x, y: 7 if sheet.getpixel((x * 4 + 1, y * 4 + 1)) > 127 else 0
    rows = []
    for y in range(128):
        row = [ink(x, y) | ink(x + 1, y) << 4 for x in range(0, 128, 2)]
        rows.append("    " + "".join(f"0x{v:02x}," for v in row))
    with open(sys.argv[2], "w") as out:
        out.write(HEAD + "\n".join(rows) + "\n};\n\n#endif\n")


if __name__ == "__main__":
    main()
