#!/usr/bin/env python3
"""A small synthetic GBA cartridge: mode 3 bitmap filled with a moving colour
pattern, so the PC window has a real non-blank picture to compare."""
import struct


def fixture():
    # mov r0,#0x04000000; mov r1,#0x400; add r1,r1,#3; strh r1,[r0]
    # mov r2,#0x06000000; mov r3,#0; mov r5,#160
    # outer: mov r6,#240; strh r3,[r2]; add r2,r2,#2; add r3,r3,#1
    #        subs r6,r6,#1; bne inner; subs r5,r5,#1; bne outer; b .
    code = [
        0xE3A00301, 0xE3A01B01, 0xE2811003, 0xE1C010B0,
        0xE3A02406, 0xE3A03000, 0xE3A050A0,
        0xE3A060F0, 0xE1C230B0, 0xE2822002, 0xE2833001,
        0xE2566001, 0x1AFFFFFA, 0xE2555001, 0x1AFFFFF7,
        0xEAFFFFFE,
    ]
    head = bytearray(struct.pack("<I", 0xEA00002E).ljust(0xC0, b"\0"))
    head[0xA0:0xA8] = b"GBA TEST"
    head[0xB2] = 0x96
    return bytes(head) + b"".join(struct.pack("<I", w) for w in code)
