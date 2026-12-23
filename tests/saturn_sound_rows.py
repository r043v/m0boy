"""Writes the `M` rows of saturn_sound_test: one instruction every 32 bytes, opcodes from the whole 68000 map."""
print("saturn-code-v1")
seen = set()
at = 0x1000
# MOVE An to (An)+ and -(An) with the same register first: the value is the one before
same = [size << 12 | reg << 9 | mode << 6 | 8 | reg for size in (2, 3) for mode in (2, 3, 4, 5) for reg in (0, 6, 7)]
for i in range(65536 + len(same)):
    op = same[i] if i < len(same) else (i - len(same)) * 40503 & 0xffff
    # one register pair per form of instruction, addressing modes 7.x kept apart
    mode = op >> 3 & 7
    form = (op & 0xf1c0 if op >> 12 in (0, 4, 5, 8, 9, 11, 12, 13, 14) else op & 0xffc0 if op >> 12 != 7 else 0x7000,
            mode, op & 7 if mode == 7 or i < len(same) else 0, op >> 9 & 7 if op >> 12 in (0, 4) else 0, op & 0xff == 0 if op >> 12 == 6 else 0)
    if form in seen or at >= 0x3f000:
        continue
    seen.add(form)
    words = (op, 0x0004, 0x1030 + (i & 0xe), 0x0004, 0x2340, 0x4e71, 0x4e71, 0x4e71)
    print(f"M {1:08x}{at:08x}" + "".join(f"{w:04x}" for w in words))
    at += 32
