#!/usr/bin/env python3
"""Pilot code for Saturn R3: HBlank/VBlank line-effect scene and a countdown delay loop."""
import struct
import sys

MAIN = 0x06030000
DELAY = 0x06030200
HBLANK = 0x06031000
VBLANK = 0x06031040
BUFFER_H = 0x06050000
BUFFER_V = 0x06050004


def put(mem, base, offset, word):
    struct.pack_into(">H", mem, base + offset, word)


def handler(address, buffer_addr):
    code = bytearray(0x40)
    put(code, 0, 0x00, 0xD103)       # MOV.L @(0x0c,PC),R1
    put(code, 0, 0x02, 0x6012)       # MOV.L @R1,R0
    put(code, 0, 0x04, 0x7001)       # ADD #1,R0
    put(code, 0, 0x06, 0x2102)       # MOV.L R0,@R1
    put(code, 0, 0x08, 0x002B)       # RTE
    put(code, 0, 0x0A, 0x0009)       # NOP
    struct.pack_into(">I", code, 0x10, buffer_addr)
    return code


def main_code():
    code = bytearray(0x40)
    put(code, 0, 0x00, 0xD103)       # MOV.L @(0x0c,PC),R1 -> TVSTAT
    put(code, 0, 0x02, 0x6011)       # MOV.W @R1,R0
    put(code, 0, 0x04, 0xC804)       # TST #4,R0 (HBlank)
    put(code, 0, 0x06, 0x89FC)       # BT back to 0x02
    put(code, 0, 0x08, 0xAFFB)       # BRA 0x02
    put(code, 0, 0x0A, 0x0009)       # NOP
    struct.pack_into(">I", code, 0x10, 0x05F80004)
    return code


def delay_code():
    code = bytearray(0x40)
    put(code, 0, 0x00, 0xE164)       # MOV #100,R1
    put(code, 0, 0x02, 0x71FF)       # ADD #-1,R1
    put(code, 0, 0x04, 0x2118)       # TST R1,R1
    put(code, 0, 0x06, 0x8BFC)       # BF 0x02
    put(code, 0, 0x08, 0x000B)       # RTS
    put(code, 0, 0x0A, 0x0009)       # NOP
    return code


def row(pc, mem):
    start = pc - MAIN
    raw = mem[start:start + 16]
    hi = int.from_bytes(raw[:8], "big")
    lo = int.from_bytes(raw[8:16], "big")
    return "%02x %04x 21 1 @%08x ~%016x ~%016x" % (pc >> 14, pc & 0x3FFF, pc, hi, lo)


def main():
    memory = bytearray(0x4000)
    for base, code in ((MAIN, main_code()), (DELAY, delay_code()),
                       (HBLANK, handler(HBLANK, BUFFER_H)),
                       (VBLANK, handler(VBLANK, BUFFER_V))):
        memory[base - MAIN:base - MAIN + len(code)] = code
    lines = ["# deepeel saturn coverage v1: bank offset flags hits @address ~context"]
    for base in (MAIN, DELAY, HBLANK, VBLANK):
        for offset in range(0, 12, 2):
            lines.append(row(base + offset, memory))
    text = "\n".join(lines) + "\n"
    if len(sys.argv) > 1:
        with open(sys.argv[1], "w") as out:
            out.write(text)
    else:
        sys.stdout.write(text)


if __name__ == "__main__":
    main()
