#!/usr/bin/env python3
"""Pilot for Saturn R5: a nested direct call chain and a return after HBlank IRQ.

main calls F1, F1 calls F2, F2 calls F3 (sum 10+20+30), then F2 waits for the
HBlank handler's flag before returning.  The handler uses only R8/R9 so the
chain's live registers and PR must survive the interrupt and the C returns.
"""
import struct
import sys

MAIN = 0x06030000
F1 = 0x06030300
F2 = 0x06030400
F3 = 0x06030500
HANDLER = 0x06030800
STOP = 0x06030C00
OBS = 0x06050000
FLAG = 0x06050200
COUNT = 0x06050204


class Program:
    def __init__(self, base):
        self.base = base
        self.items = []
        self.labels = {}
        self.lit_tokens = []

    def pc(self):
        return self.base + 2 * len(self.items)

    def emit(self, word):
        self.items.append(("word", word))

    def lit(self, reg, value):
        self.items.append(("lit", reg, value))

    def branch(self, kind, label):
        self.items.append(("branch", kind, label))

    def label(self, name):
        self.labels[name] = len(self.items)

    def assemble(self):
        words = [item[1] if item[0] == "word" else 0 for item in self.items]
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
            chunks.append((chunk_pc + 2, NOP))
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
                if item[1] == "bsr":
                    assert -2048 <= disp < 2048
                    words[index] = 0xB000 | (disp & 0xFFF)
                elif item[1] == "bra":
                    assert -2048 <= disp < 2048
                    words[index] = 0xA000 | (disp & 0xFFF)
                elif item[1] == "bt":
                    assert -128 <= disp < 128
                    words[index] = 0x8900 | (disp & 0xFF)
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
def mov_l_load_disp(n, m, disp):
    assert disp % 4 == 0 and 0 <= disp <= 60
    return 0x5000 | n << 8 | m << 4 | (disp // 4)
def mov_imm(n, imm): return 0xE000 | n << 8 | (imm & 0xFF)
def add_imm(n, imm): return 0x7000 | n << 8 | (imm & 0xFF)
def add_reg(n, m): return 0x300C | n << 8 | m << 4
def mov_reg(n, m): return 0x6003 | n << 8 | m << 4
def tst_reg(n, m): return 0x2008 | n << 8 | m << 4
NOP, RTS, RTE = 0x0009, 0x000B, 0x002B
STS_PR = 0x4F22   # STS.L PR,@-R15
LDS_PR = 0x4F26   # LDS.L @R15+,PR


def row(pc, memory, base):
    off = pc - base
    raw = memory[off:off + 16]
    hi = int.from_bytes(raw[:8], "big")
    lo = int.from_bytes(raw[8:16], "big")
    return "%02x %04x 21 1 @%08x ~%016x ~%016x" % (pc >> 14, pc & 0x3FFF, pc, hi, lo)


def main():
    rows_path = sys.argv[1] if len(sys.argv) > 1 else None
    bin_path = sys.argv[2] if len(sys.argv) > 2 else None
    targets = {"f1": F1, "stop": STOP}
    main_items = [
        ("lit", 10, OBS),
        ("word", mov_imm(4, 10)),
        ("branch", "bsr", "f1"), ("word", NOP),
        ("word", mov_l_store(10, 0)),
        ("word", mov_l_store_disp(10, 4, 4)),
        ("lit", 0, 0x600D),
        ("word", mov_l_store_disp(10, 0, 8)),
        ("branch", "bra", "stop"), ("word", NOP),
    ]
    f1_items = [
        ("word", STS_PR),
        ("word", mov_imm(5, 20)),
        ("branch", "bsr", "f2"), ("word", NOP),
        ("word", add_imm(0, 1)),
        ("word", LDS_PR),
        ("word", RTS), ("word", NOP),
    ]
    f2_items = [
        ("word", STS_PR),
        ("word", mov_imm(6, 30)),
        ("branch", "bsr", "f3"), ("word", NOP),
        ("lit", 1, FLAG),
        ("label", "wait"),
        ("word", mov_l_load(2, 1)),
        ("word", tst_reg(2, 2)),
        ("branch", "bt", "wait"),
        ("word", add_imm(0, 2)),
        ("word", LDS_PR),
        ("word", RTS), ("word", NOP),
    ]
    handler_items = [
        ("lit", 8, FLAG),
        ("word", mov_imm(9, 1)),
        ("word", mov_l_store(8, 9)),
        ("lit", 8, COUNT),
        ("word", mov_l_load(9, 8)),
        ("word", add_imm(9, 1)),
        ("word", mov_l_store(8, 9)),
        ("word", RTE), ("word", NOP),
    ]
    stop_items = [("word", 0xAFFE), ("word", NOP)]
    targets_all = {"f1": F1, "f2": F2, "f3": F3, "wait": None, "stop": STOP}
    # Assemble each body with its local labels and cross-function targets.
    def asm(base, items):
        local = {}
        for it in items:
            if it[0] == "label":
                local[it[1]] = sum(1 for x in items[:items.index(it)] if x[0] != "label")
        # build Program directly
        p = Program(base)
        for it in items:
            if it[0] == "label":
                p.label(it[1])
            elif it[0] == "word":
                p.emit(it[1])
            elif it[0] == "lit":
                p.lit(it[1], it[2])
            elif it[0] == "branch":
                p.branch(it[1], it[2])
        for it in p.items:
            if it[0] == "branch":
                label = it[2]
                if label in p.labels:
                    pass
                elif label == "f1": p.labels[label] = (F1 - base) // 2
                elif label == "f2": p.labels[label] = (F2 - base) // 2
                elif label == "f3": p.labels[label] = (F3 - base) // 2
                elif label == "stop": p.labels[label] = (STOP - base) // 2
                elif label == "wait": pass
                else: raise ValueError(label)
        # Program.assemble uses p.labels offset; for external target label we need index relative base.
        return p.assemble()
    bodies = [
        (MAIN, asm(MAIN, main_items)),
        (F1, asm(F1, f1_items)),
        (F2, asm(F2, f2_items)),
        (F3, (lambda p: (p.emit(mov_reg(0, 4)), p.emit(add_reg(0, 5)), p.emit(add_reg(0, 6)), p.emit(RTS), p.emit(NOP), p.assemble())[-1])(Program(F3))),
        (HANDLER, asm(HANDLER, handler_items)),
        (STOP, (lambda p: (p.emit(0xAFFE), p.emit(NOP), p.assemble())[-1])(Program(STOP))),
    ]
    # contiguous image from MAIN to STOP + code
    last_base, (last_mem, last_addrs) = bodies[-1]
    size = last_base + len(last_mem) - MAIN
    image = bytearray(size)
    lines = ["# deepeel saturn coverage v1: bank offset flags hits @address ~context"]
    for base, (mem, addrs) in bodies:
        off = base - MAIN
        assert off >= 0 and off + len(mem) <= size, (hex(base), len(mem))
        image[off:off + len(mem)] = mem
        for pc in addrs:
            lines.append(row(pc, mem, base))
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
