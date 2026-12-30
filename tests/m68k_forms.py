"""The program of m68k_forms_test: `m68k_forms.py IMAGE STARTS` writes a 512 KiB ROM and the addresses to compile.

Every form of the 68000's opcode map (illegal ones included) comes three times.  Alone, 16 bytes apart and closed by a
BRA to itself, with two sets of extension words: small ones, then ones that select a long address index, a bit number
above 15 and a wide MOVEM list.  Then 8 bytes apart with nothing between: the extension words that a form leaves are
instructions themselves, so sequences run whose flags, addresses and times depend on one another."""
import sys

SIZE = 0x80000
rom = bytearray(SIZE)
starts = []


def put(at, words):
    for w in words:
        rom[at:at + 2] = w.to_bytes(2, "big")
        at += 2


def forms():
    seen = set()
    for i in range(65536):
        op = i * 40503 & 0xffff
        top, mode = op >> 12, op >> 3 & 7
        # one register pair per form, addressing modes 7.x kept apart
        key = (op & 0xf1c0 if top in (0, 4, 5, 8, 9, 11, 12, 13, 14) else op & 0xffc0 if top != 7 else 0x7000,
               mode, op & 7 if mode == 7 else 0, op >> 9 & 7 if top in (0, 4) else 0,
               op & 0xff == 0 if top == 6 else 0)
        if key not in seen:
            seen.add(key)
            yield i, op
    # MOVE An to (An)+ and -(An) with the same register: the value is the one before
    for size in (2, 3):
        for mode in (2, 3, 4, 5):
            for reg in (0, 6, 7):
                yield 0, size << 12 | reg << 9 | mode << 6 | 8 | reg


# every exception handler is one RTE
for vector in range(2, 256):
    put(vector * 4, (0, 0x0800))
put(0x800, (0x4e73,))
at = 0x1000
table = list(forms())
for gap, first in ((16, 0x0004), (16, 0x9814), (8, 0x9814)):
    for i, op in table:
        put(at, (op, first, 0x1030 + (i & 0xe), 0x0004, 0x2340, 0x60fe, 0x60fe, 0x60fe)[:gap // 2])
        starts.append(at)
        at += gap
# Exercise odd DBcc targets in generated code for every condition.
for cc in range(16):
    put(at, (0x50c8 | (cc << 8), 0xfffd, 0x60fe, 0x60fe))
    starts.append(at)
    at += 8
# Odd JMP and JSR destinations, both constant and computed from an even An.
for words in ((0x4ef8, 0x1001), (0x4ef9, 0x1234, 0x5679), (0x4efa, 1), (0x4ee8, 1)):
    for opcode in (words[0], words[0] & ~0x40):
        put(at, (opcode, *words[1:]))
        starts.append(at)
        at += 8
# Odd displaced and absolute short operands, including both ALU directions.
for base in (0x4a00, 0x4600, 0x4400, 0x4000, 0x4200, 0xd000, 0xd100, 0x5000, 0x9000, 0x9100, 0x5100,
             0x8000, 0x8100, 0xb000, 0xb100, 0xc000, 0xc100):
    for form in (0x68, 0xa8, 0x78, 0xb8):
        put(at, (base | form, 1, 0x60fe))
        starts.append(at)
        at += 8
for base in (0x0000, 0x0200, 0x0400, 0x0600, 0x0a00, 0x0c00):
    for words in ((base | 0x68, 2, 1, 0x60fe), (base | 0xa8, 0, 2, 1)):
        put(at, words)
        starts.append(at)
        at += 8
# PC-relative sources, including address arithmetic and multiply/divide.
for base in (0x8000, 0x9000, 0xb000, 0xc000, 0xd000):
    for form in (0x7a, 0xba, 0xfa, 0x1fa):
        put(at, (base | form, 1, 0x60fe))
        starts.append(at)
        at += 8
for opcode in range(0xe0e8, 0xe800, 0x100):  # memory shifts and rotates
    put(at, (opcode, 1, 0x60fe))
    starts.append(at)
    at += 8
# RTS, RTR and RTE consume return addresses from the randomized stack.
for opcode in (0x4e75, 0x4e77, 0x4e73):
    put(at, (opcode,))
    starts.append(at)
    at += 8
put(at, (0x4e71, 0x60fc))   # NOP, BRA to it
assert at < SIZE, hex(at)
open(sys.argv[1], "wb").write(rom)
open(sys.argv[2], "w").write("".join(f"{a:x}\n" for a in starts))
print(len(table), "forms,", len(starts), "rows, up to", hex(at))
