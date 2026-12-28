#!/usr/bin/env python3
"""Pilot functions for Saturn wait-loop recognition (R2).

Each wait function polls one register with MOV.W @R1,R0; TST #mask,R0; BF loop,
then sets R2=0x5a and returns.  The compute function counts five iterations and
accumulates R1 into R2 without any hardware poll.
"""
import struct
import sys

BASE = 0x06020000
STRIDE = 0x40
WAITS = [
    ("vblank", 0x05F80004, 0x08),
    ("hblank", 0x05F80004, 0x04),
    ("timer", 0xFFFFFE12, 0x01),
    ("drawing", 0x05D00004, 0x01),
    ("dma", 0x05FE007C, 0x01),
    ("cd", 0x05890008, 0x10),
    ("sound", 0x05B0042C, 0x01),
    ("shared", 0x06030000, 0x01),
]
AMBIGUOUS = 8
COMPUTE = 9
SCU_WAITS = [(10, 0x05FE00A4, 0x01), (11, 0x05FE00A4, 0x04)]  # SCU IST: V-Blank-IN, H-Blank-IN


def wait_function(base, address, mask):
    code = bytearray(STRIDE)
    struct.pack_into(">H", code, 0, 0xD103)          # MOV.L @(0x0c,PC),R1
    struct.pack_into(">H", code, 2, 0x6011)          # MOV.W @R1,R0
    struct.pack_into(">H", code, 4, 0xC800 | mask)   # TST #mask,R0
    struct.pack_into(">H", code, 6, 0x89FC)          # BT back to +2 (wait while the bit is clear)
    struct.pack_into(">H", code, 8, 0xE25A)          # MOV #0x5a,R2 (side effect)
    struct.pack_into(">H", code, 10, 0x000B)         # RTS
    struct.pack_into(">H", code, 12, 0x0009)         # NOP (slot)
    struct.pack_into(">I", code, 16, address)        # literal, aligned
    return code


def ambiguous_function(base):
    code = bytearray(STRIDE)
    struct.pack_into(">H", code, 0, 0x6011)          # MOV.W @R1,R0, R1 unknown at entry
    struct.pack_into(">H", code, 2, 0xC801)          # TST #1,R0
    struct.pack_into(">H", code, 4, 0x89FC)          # BT back to +0
    struct.pack_into(">H", code, 6, 0x000B)          # RTS
    struct.pack_into(">H", code, 8, 0x0009)          # NOP
    return code


def compute_function(base):
    code = bytearray(STRIDE)
    struct.pack_into(">H", code, 0, 0xE105)          # MOV #5,R1
    struct.pack_into(">H", code, 2, 0xE200)          # MOV #0,R2
    struct.pack_into(">H", code, 4, 0x321C)          # ADD R1,R2
    struct.pack_into(">H", code, 6, 0x71FF)          # ADD #-1,R1
    struct.pack_into(">H", code, 8, 0x2118)          # TST R1,R1
    struct.pack_into(">H", code, 10, 0x8BFB)         # BF back to +4
    struct.pack_into(">H", code, 12, 0x000B)         # RTS
    struct.pack_into(">H", code, 14, 0x0009)         # NOP
    return code


def row(pc, memory):
    if pc + 16 > len(memory):
        raise SystemExit("row out of range")
    raw = memory[pc:pc + 16]
    hi = int.from_bytes(raw[:8], "big")
    lo = int.from_bytes(raw[8:16], "big")
    return "%02x %04x 21 1 @%08x ~%016x ~%016x" % (pc >> 14, pc & 0x3FFF, pc, hi, lo)


def main():
    functions = []
    for index, (_, address, mask) in enumerate(WAITS):
        functions.append((BASE + index * STRIDE, wait_function(BASE + index * STRIDE, address, mask), 16))
    functions.append((BASE + AMBIGUOUS * STRIDE, ambiguous_function(BASE + AMBIGUOUS * STRIDE), 16))
    functions.append((BASE + COMPUTE * STRIDE, compute_function(BASE + COMPUTE * STRIDE), 16))
    for index, address, mask in SCU_WAITS:
        functions.append((BASE + index * STRIDE, wait_function(BASE + index * STRIDE, address, mask), 16))
    lines = ["# deepeel saturn coverage v1: bank offset flags hits @address ~context"]
    for base, code, length in functions:
        memory = bytearray(base + STRIDE + 32)
        memory[base:base + len(code)] = code
        # instruction rows only; the literal is visible inside the 16-byte window
        if base == BASE + AMBIGUOUS * STRIDE:
            limit = 10
        elif base == BASE + COMPUTE * STRIDE:
            limit = 16
        else:
            limit = 14
        for offset in range(0, limit, 2):
            lines.append(row(base + offset, memory))
    text = "\n".join(lines) + "\n"
    if len(sys.argv) > 1:
        with open(sys.argv[1], "w") as out:
            out.write(text)
    else:
        sys.stdout.write(text)


if __name__ == "__main__":
    main()
