#!/usr/bin/env python3
"""Pilot for Saturn R7: a direct call and an indirect JSR through a literal address.

F1 (0x06030300) returns 1; F2 (0x06030400) returns 2.  The profile only
contains those forms; tests load other contents at F1 and an unknown target
0x06030500 to check identity guards, fallback reporting and strict mode.
"""
import sys

MAIN = 0x06030000
F1 = 0x06030300
F2 = 0x06030400
OBS = 0x06050000


class Program:
    def __init__(self, base, external=None):
        self.base = base
        self.items = []
        self.labels = {}
        self.external = external or {}

    def label(self, name):
        self.labels[name] = len(self.items)

    def emit(self, word):
        self.items.append(("word", word))

    def lit(self, reg, value):
        self.items.append(("lit", reg, value))

    def branch(self, kind, target):
        self.items.append(("branch", kind, target))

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
                assert delta >= 0 and delta % 4 == 0 and delta // 4 <= 255
                words[index] = 0xD000 | reg << 8 | (delta // 4)
            elif item[0] == "branch":
                kind, label = item[1], item[2]
                if label in self.labels:
                    target = self.base + 2 * self.labels[label]
                else:
                    target = self.external[label]
                disp = (target - (pc + 4)) // 2
                if kind == "bsr":
                    assert -2048 <= disp < 2048
                    words[index] = 0xB000 | (disp & 0xFFF)
                elif kind == "bra":
                    assert -2048 <= disp < 2048
                    words[index] = 0xA000 | (disp & 0xFFF)
                else:
                    raise ValueError(kind)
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
        return memory, [self.base + 2 * i for i in range(len(words))] + [pc for pc, _ in chunks]


def mov_l_store(n, m): return 0x2002 | n << 8 | m << 4
def mov_l_store_disp(n, m, disp):
    assert disp % 4 == 0 and 0 <= disp <= 60
    return 0x1000 | n << 8 | m << 4 | (disp // 4)
def mov_imm(n, imm): return 0xE000 | n << 8 | (imm & 0xFF)
def jsr(reg): return 0x400B | reg << 8
NOP, RTS = 0x0009, 0x000B


def row(pc, memory, base):
    off = pc - base
    raw = memory[off:off + 16]
    hi = int.from_bytes(raw[:8], "big")
    lo = int.from_bytes(raw[8:16], "big")
    return "%02x %04x 21 1 @%08x ~%016x ~%016x" % (pc >> 14, pc & 0x3FFF, pc, hi, lo)


def main():
    rows_path = sys.argv[1] if len(sys.argv) > 1 else None
    bin_path = sys.argv[2] if len(sys.argv) > 2 else None
    p = Program(MAIN, {"f1": F1})
    p.lit(10, OBS)
    p.branch("bsr", "f1"); p.emit(NOP)             # direct call to F1
    p.emit(mov_l_store_disp(10, 0, 0))             # OBS[0] = R0
    p.lit(4, F2)
    p.emit(jsr(4)); p.emit(NOP)                    # indirect call to F2
    p.emit(mov_l_store_disp(10, 0, 4))             # OBS[1] = R0
    p.lit(0, 0x600D)
    p.emit(mov_l_store_disp(10, 0, 8))
    p.emit(0xAFFE); p.emit(NOP)
    main_mem, main_addrs = p.assemble()

    f1 = Program(F1); f1.emit(mov_imm(0, 1)); f1.emit(RTS); f1.emit(NOP)
    f1_mem, f1_addrs = f1.assemble()
    f2 = Program(F2); f2.emit(mov_imm(0, 2)); f2.emit(RTS); f2.emit(NOP)
    f2_mem, f2_addrs = f2.assemble()
    size = F2 + len(f2_mem) - MAIN
    image = bytearray(size)
    for base, mem in ((MAIN, main_mem), (F1, f1_mem), (F2, f2_mem)):
        off = base - MAIN
        image[off:off + len(mem)] = mem
    lines = ["# deepeel saturn coverage v1: bank offset flags hits @address ~context"]
    for base, mem, addrs in ((MAIN, main_mem, main_addrs), (F1, f1_mem, f1_addrs), (F2, f2_mem, f2_addrs)):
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
