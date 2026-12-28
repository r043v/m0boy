#!/usr/bin/env python3
"""Pilot for Saturn R6: master and slave SH-2 sharing WRAM flags and mailbox.

The master publishes M1, releases the slave, waits for S1, publishes M2,
releases the slave again and waits for S2 before publishing M3.  The slave
waits for each release and publishes S1/S2.  Sound 68000 rows add a small
looping task that increments D0 and stores it in sound RAM at $2000.
"""
import struct
import sys

MAIN = 0x06030000
SLAVE = 0x06032000
LOG = 0x06050000
FLAG0 = 0x06050200
FLAG1 = 0x06050204
FLAG2 = 0x06050208
FLAG3 = 0x0605020C
MAIL_TO = 0x06050210
MAIL_FROM = 0x06050214
DONE = 0x06050218
SLAVE_DONE = 0x0605021C
SOUND_PC = 0x1000
SOUND_CODE = bytes.fromhex("7007520011c0200060f8")


class Program:
    def __init__(self, base):
        self.base = base
        self.items = []
        self.labels = {}

    def label(self, name):
        self.labels[name] = len(self.items)

    def emit(self, word):
        self.items.append(("word", word))

    def lit(self, reg, value):
        self.items.append(("lit", reg, value))

    def branch(self, kind, label):
        self.items.append(("branch", kind, label))

    def assemble(self):
        words = [it[1] if it[0] == "word" else 0 for it in self.items]
        code_end = self.base + 2 * len(words)
        cursor = (code_end + 3) & ~3
        chunks, literal_words, token_addr = [], [], {}
        tokens = [i for i, it in enumerate(self.items) if it[0] == "lit"]
        for start in range(0, len(tokens), 3):
            group = tokens[start:start + 3]
            chunk_pc = cursor
            lit_pc = chunk_pc + 4
            for k, tok in enumerate(group):
                token_addr[tok] = lit_pc + 4 * k
            after = chunk_pc + 4 + 4 * len(group)
            disp = (after - (chunk_pc + 4)) // 2
            chunks.append((chunk_pc, 0xA000 | (disp & 0xFFF)))
            chunks.append((chunk_pc + 2, 0x0009))
            for k, tok in enumerate(group):
                literal_words.append((lit_pc + 4 * k, self.items[tok][2]))
            cursor = (after + 3) & ~3
        for index, item in enumerate(self.items):
            pc = self.base + 2 * index
            if item[0] == "lit":
                reg = item[1]
                addr = token_addr[index]
                base = (pc + 4) & ~3
                delta = addr - base
                assert delta >= 0 and delta % 4 == 0 and delta // 4 <= 255, (hex(pc), hex(addr))
                words[index] = 0xD000 | reg << 8 | (delta // 4)
            elif item[0] == "branch":
                target = self.base + 2 * self.labels[item[2]]
                disp = (target - (pc + 4)) // 2
                if item[1] == "bt":
                    assert -128 <= disp < 128
                    words[index] = 0x8900 | (disp & 0xFF)
                elif item[1] == "bra":
                    assert -2048 <= disp < 2048
                    words[index] = 0xA000 | (disp & 0xFFF)
                else:
                    raise ValueError(item[1])
        high = max([self.base + 2 * len(words)] + [pc + 2 for pc, _ in chunks])
        memory = bytearray(high - self.base + 16)

        def store(addr, value, width=2):
            off = addr - self.base
            memory[off:off + width] = value.to_bytes(width, "big")

        for index, word in enumerate(words):
            store(self.base + 2 * index, word)
        for pc, value in chunks:
            store(pc, value)
        for pc, value in literal_words:
            store(pc, value, 4)
        addrs = [self.base + 2 * i for i in range(len(words))] + [pc for pc, _ in chunks]
        return memory, addrs


def mov_l_load(n, m): return 0x6002 | n << 8 | m << 4
def mov_l_store(n, m): return 0x2002 | n << 8 | m << 4
def mov_l_store_disp(n, m, disp):
    assert disp % 4 == 0 and 0 <= disp <= 60
    return 0x1000 | n << 8 | m << 4 | (disp // 4)
def mov_imm(n, imm): return 0xE000 | n << 8 | (imm & 0xFF)
def tst_reg(n, m): return 0x2008 | n << 8 | m << 4

NOP = 0x0009


def master_program():
    p = Program(MAIN)
    p.lit(10, LOG)
    p.lit(1, 0x4D31)
    p.emit(mov_l_store_disp(10, 1, 0))            # LOG[0] = M1
    p.lit(1, MAIL_TO); p.lit(2, 0x12345678); p.emit(mov_l_store(1, 2))
    p.lit(1, FLAG0); p.emit(mov_imm(2, 1)); p.emit(mov_l_store(1, 2))
    p.lit(1, FLAG1)
    p.label("w1")
    p.emit(mov_l_load(2, 1)); p.emit(tst_reg(2, 2)); p.branch("bt", "w1")
    p.lit(1, 0x4D32); p.emit(mov_l_store_disp(10, 1, 8))   # LOG[2] = M2
    p.lit(1, FLAG3); p.emit(mov_imm(2, 1)); p.emit(mov_l_store(1, 2))
    p.lit(1, FLAG2)
    p.label("w2")
    p.emit(mov_l_load(2, 1)); p.emit(tst_reg(2, 2)); p.branch("bt", "w2")
    p.lit(1, 0x4D33); p.emit(mov_l_store_disp(10, 1, 16))  # LOG[4] = M3
    p.lit(1, DONE); p.lit(2, 0x600D); p.emit(mov_l_store(1, 2))
    p.emit(0xAFFE); p.emit(NOP)
    return p


def slave_program():
    p = Program(SLAVE)
    p.lit(10, LOG)
    p.lit(1, FLAG0)
    p.label("ws0")
    p.emit(mov_l_load(2, 1)); p.emit(tst_reg(2, 2)); p.branch("bt", "ws0")
    p.lit(1, MAIL_TO); p.emit(mov_l_load(2, 1))
    p.lit(1, MAIL_FROM); p.emit(mov_l_store(1, 2))
    p.lit(1, 0x5331); p.emit(mov_l_store_disp(10, 1, 4))   # LOG[1] = S1
    p.lit(1, FLAG1); p.emit(mov_imm(2, 1)); p.emit(mov_l_store(1, 2))
    p.lit(1, FLAG3)
    p.label("ws3")
    p.emit(mov_l_load(2, 1)); p.emit(tst_reg(2, 2)); p.branch("bt", "ws3")
    p.lit(1, 0x5332); p.emit(mov_l_store_disp(10, 1, 12))  # LOG[3] = S2
    p.lit(1, FLAG2); p.emit(mov_imm(2, 1)); p.emit(mov_l_store(1, 2))
    p.lit(1, SLAVE_DONE); p.lit(2, 0xD0D0); p.emit(mov_l_store(1, 2))
    p.emit(0xAFFE); p.emit(NOP)
    return p


def row(pc, memory, base):
    off = pc - base
    raw = memory[off:off + 16]
    hi = int.from_bytes(raw[:8], "big")
    lo = int.from_bytes(raw[8:16], "big")
    return "%02x %04x 21 1 @%08x ~%016x ~%016x" % (pc >> 14, pc & 0x3FFF, pc, hi, lo)


def main():
    rows_path = sys.argv[1] if len(sys.argv) > 1 else None
    bin_path = sys.argv[2] if len(sys.argv) > 2 else None
    main_mem, main_addrs = master_program().assemble()
    slave_mem, slave_addrs = slave_program().assemble()
    assert MAIN + len(main_mem) <= SLAVE, (hex(MAIN + len(main_mem)), hex(SLAVE))
    size = SLAVE + len(slave_mem) - MAIN
    image = bytearray(size)
    image[:len(main_mem)] = main_mem
    so = SLAVE - MAIN
    image[so:so + len(slave_mem)] = slave_mem
    lines = ["# deepeel saturn coverage v1: bank offset flags hits @address ~context"]
    for base, mem, addrs in ((MAIN, main_mem, main_addrs), (SLAVE, slave_mem, slave_addrs)):
        for pc in addrs:
            lines.append(row(pc, mem, base))
    # sound 68000 task rows (flags: sound 0x40 + start 0x20 + executed 1)
    sound_mem = bytearray(0x40)
    sound_mem[:len(SOUND_CODE)] = SOUND_CODE
    for off in (0x0, 0x2, 0x4, 0x8):
        pc = SOUND_PC + off
        raw = sound_mem[off:off + 16]
        hi = int.from_bytes(raw[:8], "big")
        lo = int.from_bytes(raw[8:16], "big")
        lines.append("%02x %04x 61 1 @%08x ~%016x ~%016x" % (pc >> 14, pc & 0x3FFF, pc, hi, lo))
    text = "\n".join(lines) + "\n"
    if rows_path:
        with open(rows_path, "w") as out:
            out.write(text)
        if bin_path:
            with open(bin_path, "wb") as out:
                out.write(image)
    else:
        sys.stdout.write(text)


if __name__ == "__main__":
    main()
