#!/usr/bin/env python3
"""Rows of saturn_port_test: every sequential opcode class as a routine `op; op; RTS; NOP`, one per 32 bytes."""
import random, sys
rng = random.Random(1)
ops = []
def add(base, n=True, m=False, imm=0, count=6):
    for _ in range(count):
        op = base
        if n: op |= rng.randrange(15) << 8
        if m: op |= rng.randrange(15) << 4
        if imm: op |= rng.randrange(1 << imm)
        ops.append(op)
for low in (4, 5, 6, 7, 12, 13, 14, 15): add(low, m=True)
for v in (0x02, 0x12, 0x22, 0x0a, 0x1a, 0x2a, 0x29): add(v)
for v in (0x0008, 0x0018, 0x0028, 0x0019, 0x0009): add(v, n=False, count=1)
add(0x1000, m=True, imm=4); add(0x5000, m=True, imm=4)
for low in (0, 1, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15): add(0x2000 | low, m=True)
for low in (0, 2, 3, 4, 5, 6, 7, 8, 10, 11, 12, 13, 14, 15): add(0x3000 | low, m=True, count=12 if low == 4 else 6)
for low in range(16): add(0x6000 | low, m=True)
for v in (0x00, 0x01, 0x02, 0x04, 0x05, 0x06, 0x08, 0x09, 0x0a, 0x10, 0x11, 0x12, 0x13, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a,
          0x1b, 0x1e, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x2e, 0x03, 0x07, 0x0e): add(0x4000 | v)
add(0x400f, m=True)
add(0x7000, imm=8); add(0xe000, imm=8); add(0x9000, imm=3); add(0xd000, imm=2)
for n in (0, 1, 4, 5): add(0x8000 | n << 8, n=False, imm=8)
add(0x8800, n=False, imm=8)
for n in (0, 1, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15): add(0xc000 | n << 8, n=False, imm=8)
if sys.argv[1:] == ["edits"]:   # an edit that changes nothing, and one for another instruction than the profile's
    print("saturn-edits-v1\n# a comment")
    print("%08x %04x @ if (port_wide) r0 = 0;" % (0x06010000, ops[0]))
    print("%08x %04x r0 = 0x12345678;" % (0x06010020, ops[1] ^ 0x100))
    sys.exit()
def row(pc, raw):
    hi = int.from_bytes(raw[:8], "big")
    lo = int.from_bytes(raw[8:16], "big")
    return "%02x %04x 21 1 @%08x ~%016x ~%016x" % (pc >> 14, pc & 0x3fff, pc, hi, lo)
print("# deepeel saturn coverage v1: bank offset flags hits @address ~context")
for i, op in enumerate(ops):
    code = [op, op, 0x000b, 0x0009, 0x1234, 0x8765, 0xfedc, 0x4321]
    raw = b"".join(w.to_bytes(2, "big") for w in code) + bytes(16)
    for k in range(4):
        # the work RAM; the BIOS, cached and not: its literals, and a sample of the rest
        for base in (0x06010000, 0x00010000, 0x20010000) if op >> 12 in (9, 13) or i % 6 == 0 else (0x06010000,):
            print(row(base + 32 * i + 2 * k, raw[2 * k:2 * k + 16]))
# instructions the game writes over: the same routine with another first opcode
for i, forms in enumerate(((0x4621, 0x0009), (0xd201, 0x6233, 0x72ff))):
    for op in forms:
        code = [op, 0x7301, 0x000b, 0x0009, 0x1234, 0x8765, 0xfedc, 0x4321]
        raw = b"".join(w.to_bytes(2, "big") for w in code) + bytes(16)
        for k in range(4):
            print(row(0x06010000 + 32 * (len(ops) + i) + 2 * k, raw[2 * k:2 * k + 16]))
