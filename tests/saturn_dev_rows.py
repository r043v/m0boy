#!/usr/bin/env python3
"""Pilot for Saturn R4: device accesses and a direct SCU DMA with a programmed end.

The main routine probes SCU, SMPC, CD, sound and VDP registers through
literal-loaded addresses, starts a 4 KiB SCU DMA from work RAM to VDP2 VRAM,
and records what it reads before, during and after the transfer.  The end
interrupt handler runs from vector 0x49 and records the state it sees.
"""
import struct
import sys

MAIN = 0x06030000
HANDLER = 0x06030400
STOP = 0x06030800
OBS = 0x06050000
FLAG_RUN = 0x06050200
FLAG_DONE = 0x06050204
SRC = 0x06060000
DST = 0x05E40000
SCU_IST = 0x05FE00A4
SIZE = 0x1000

# Word encodings used by the pilot.
def mov_l_lit(reg, value):
    return ("lit", reg, value)

def mov_l_load(n, m):        # MOV.L @Rm,Rn
    return 0x6002 | n << 8 | m << 4

def mov_l_store(n, m):       # MOV.L Rm,@Rn
    return 0x2002 | n << 8 | m << 4

def mov_l_store_disp(n, m, disp):   # MOV.L Rm,@(disp,Rn)
    assert disp % 4 == 0 and 0 <= disp <= 60
    return 0x1000 | n << 8 | m << 4 | (disp // 4)

def mov_w_load(n, m):        # MOV.W @Rm,Rn
    return 0x6001 | n << 8 | m << 4

def mov_w_store(n, m):       # MOV.W Rm,@Rn
    return 0x2001 | n << 8 | m << 4

def mov_b_load(n, m):        # MOV.B @Rm,Rn
    return 0x6000 | n << 8 | m << 4

def mov_b_store(n, m):       # MOV.B Rm,@Rn
    return 0x2000 | n << 8 | m << 4

def mov_imm(n, imm):         # MOV #imm,Rn
    return 0xE000 | n << 8 | (imm & 0xFF)

def add_imm(n, imm):         # ADD #imm,Rn
    return 0x7000 | n << 8 | (imm & 0xFF)

def tst_reg(n, m):           # TST Rm,Rn
    return 0x2008 | n << 8 | m << 4

def mov_l_push(reg):         # MOV.L Rm,@-R15
    return 0x2006 | 15 << 8 | reg << 4

def mov_l_pop(reg):          # MOV.L @R15+,Rn
    assert reg != 15
    return 0x6006 | reg << 8 | 15 << 4

NOP = 0x0009
RTS = 0x000B
RTE = 0x002B


class Program:
    def __init__(self, base):
        self.base = base
        self.items = []          # ("word", w) or ("lit", reg, value) or ("branch", kind, label)
        self.labels = {}
        self.lits = []           # (index in items, value, literal token address)

    def pc(self):
        return self.base + 2 * len(self.items)

    def label(self, name):
        self.labels[name] = len(self.items)

    def emit(self, word):
        assert isinstance(word, int)
        self.items.append(("word", word))

    def lit(self, reg, value):
        self.items.append(("lit", reg, value))

    def branch(self, kind, label):
        self.items.append(("branch", kind, label))

    def patch(self, kind, pc, target):
        disp = (target - (pc + 4)) // 2
        if kind == "bra":
            assert -2048 <= disp < 2048
            return 0xA000 | (disp & 0xFFF)
        if kind == "bt":
            assert -128 <= disp < 128
            return 0x8900 | (disp & 0xFF)
        if kind == "bf":
            assert -128 <= disp < 128
            return 0x8B00 | (disp & 0xFF)
        raise ValueError(kind)

    def assemble(self):
        words = []
        for item in self.items:
            if item[0] == "word":
                words.append(item[1])
            elif item[0] == "lit":
                words.append(0)          # patched below
            else:
                words.append(0)
        code_end = self.base + 2 * len(words)
        cursor = (code_end + 3) & ~3
        # literal chunks: BRA skip; NOP; up to 3 long words.  The NOP row's 16-byte
        # context contains the literals, so the coverage profile carries their bytes.
        chunks = []
        literal_words = []
        tokens = [i for i, item in enumerate(self.items) if item[0] == "lit"]
        token_addr = {}
        for start in range(0, len(tokens), 3):
            group = tokens[start:start + 3]
            chunk_pc = cursor
            lit_pc = chunk_pc + 4
            for k, tok in enumerate(group):
                token_addr[tok] = lit_pc + 4 * k
            after = chunk_pc + 4 + 4 * len(group)
            over = after if start + 3 < len(tokens) else after
            # branch over this chunk's literals
            disp = (after - (chunk_pc + 4)) // 2
            chunks.append((chunk_pc, 0xA000 | (disp & 0xFFF)))
            chunks.append((chunk_pc + 2, NOP))
            for k, tok in enumerate(group):
                literal_words.append((lit_pc + 4 * k, self.items[tok][2]))
            cursor = after
            cursor = (cursor + 3) & ~3
        # patch literals and branches in the instruction stream
        for index, item in enumerate(self.items):
            pc = self.base + 2 * index
            if item[0] == "lit":
                reg, value = item[1], item[2]
                addr = token_addr[index]
                base = (pc + 4) & ~3
                delta = addr - base
                assert delta >= 0 and delta % 4 == 0 and delta // 4 <= 255, (hex(pc), hex(addr))
                words[index] = 0xD000 | reg << 8 | (delta // 4)
            elif item[0] == "branch":
                target = self.base + 2 * self.labels[item[2]]
                words[index] = self.patch(item[1], pc, target)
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
        code_addrs = [self.base + 2 * i for i in range(len(words))]
        chunk_addrs = [pc for pc, _ in chunks]
        return memory, code_addrs + chunk_addrs


def main_program():
    p = Program(MAIN)
    # Observation pointer.
    p.lit(10, OBS)
    # VDP2: display on, back screen at VRAM 0x40000, the same values the test preloads.
    p.lit(1, 0x05F80000); p.lit(0, 0x8000); p.emit(mov_w_store(1, 0))
    p.lit(1, 0x05F800AC); p.emit(mov_imm(0, 2)); p.emit(mov_w_store(1, 0))
    p.lit(1, 0x05F800AE); p.emit(mov_imm(0, 0)); p.emit(mov_w_store(1, 0))
    # BEFORE the transfer.
    p.lit(1, DST); p.emit(mov_l_load(0, 1)); p.emit(mov_l_store_disp(10, 0, 0))
    p.lit(1, SCU_IST); p.emit(mov_l_load(0, 1)); p.emit(mov_l_store_disp(10, 0, 4))
    p.lit(1, 0x05FE00A0); p.emit(mov_l_load(0, 1)); p.emit(mov_l_store_disp(10, 0, 8))
    p.lit(1, 0x00100063); p.emit(mov_imm(0, 1)); p.emit(mov_b_store(1, 0)); p.emit(mov_b_load(0, 1)); p.emit(mov_l_store_disp(10, 0, 12))
    p.lit(1, 0x0589000C); p.emit(mov_imm(0, 0x10)); p.emit(mov_w_store(1, 0)); p.emit(mov_w_load(0, 1)); p.emit(mov_l_store_disp(10, 0, 16))
    p.lit(1, 0x05A04000); p.lit(2, 0x1234); p.emit(mov_w_store(1, 2)); p.emit(mov_w_load(0, 1)); p.emit(mov_l_store_disp(10, 0, 20))
    p.lit(1, 0x05E7F000); p.lit(2, 0x4321); p.emit(mov_w_store(1, 2)); p.emit(mov_w_load(0, 1)); p.emit(mov_l_store_disp(10, 0, 24))
    # SCU channel 2, 4 KiB from SRC (WRAM_H) to DST (VDP2 VRAM), immediate factor, incrementing.
    p.lit(3, 0x05FE0040)
    p.lit(2, SRC); p.emit(mov_l_store_disp(3, 2, 0))
    p.lit(2, DST); p.emit(mov_l_store_disp(3, 2, 4))
    p.lit(2, SIZE); p.emit(mov_l_store_disp(3, 2, 8))
    p.lit(2, 0x101); p.emit(mov_l_store_disp(3, 2, 12))
    p.lit(2, 7); p.emit(mov_l_store_disp(3, 2, 20))
    p.lit(2, 0x101); p.emit(mov_l_store_disp(3, 2, 16))    # enable: the transfer starts
    # DURING.
    p.lit(1, FLAG_RUN); p.emit(mov_imm(0, 1)); p.emit(mov_l_store(1, 0))
    p.lit(1, DST); p.emit(mov_l_load(0, 1)); p.emit(mov_l_store_disp(10, 0, 28))
    p.lit(1, SCU_IST); p.emit(mov_l_load(0, 1)); p.emit(mov_l_store_disp(10, 0, 32))
    p.lit(1, OBS + 48); p.emit(mov_l_load(0, 1)); p.emit(mov_l_store_disp(10, 0, 36))
    # Wait for the handler's done flag.
    p.lit(1, FLAG_DONE)
    p.label("wait")
    p.emit(mov_l_load(0, 1)); p.emit(tst_reg(0, 0)); p.branch("bt", "wait")
    # AFTER.
    p.lit(1, DST); p.emit(mov_l_load(0, 1)); p.emit(mov_l_store_disp(10, 0, 52))
    p.lit(1, SCU_IST); p.emit(mov_l_load(0, 1)); p.emit(mov_l_store_disp(10, 0, 56))
    p.lit(0, 0x600D); p.emit(mov_l_store_disp(10, 0, 60))
    p.branch("bra", "stop")
    p.emit(NOP)
    p.label("stop")
    p.items.append(("absbra", STOP))
    p.emit(NOP)
    return p


def handler_program():
    p = Program(HANDLER)
    p.emit(mov_l_push(0)); p.emit(mov_l_push(1))
    p.lit(8, FLAG_RUN); p.emit(mov_l_load(0, 8))
    p.lit(9, OBS); p.emit(mov_l_store_disp(9, 0, 40))
    p.lit(8, DST); p.emit(mov_l_load(0, 8)); p.emit(mov_l_store_disp(9, 0, 44))
    p.lit(8, OBS + 48); p.emit(mov_l_load(0, 8)); p.emit(add_imm(0, 1)); p.emit(mov_l_store(8, 0))
    p.lit(8, FLAG_DONE); p.emit(mov_imm(0, 1)); p.emit(mov_l_store(8, 0))
    p.emit(mov_l_pop(1)); p.emit(mov_l_pop(0))
    p.emit(RTE); p.emit(NOP)
    return p


def stop_program():
    p = Program(STOP)
    p.items.append(("absbra", STOP)); p.emit(NOP)
    return p


def assemble_with_abs(prog):
    # Expand absolute self-branches before the normal assembler.
    for i, item in enumerate(prog.items):
        if item[0] == "absbra":
            pc = prog.base + 2 * i
            disp = (item[1] - (pc + 4)) // 2
            prog.items[i] = ("word", 0xA000 | (disp & 0xFFF))
    return prog.assemble()


def row(pc, memory, base):
    off = pc - base
    raw = memory[off:off + 16]
    hi = int.from_bytes(raw[:8], "big")
    lo = int.from_bytes(raw[8:16], "big")
    return "%02x %04x 21 1 @%08x ~%016x ~%016x" % (pc >> 14, pc & 0x3FFF, pc, hi, lo)


def main():
    rows_path = sys.argv[1] if len(sys.argv) > 1 else None
    bin_path = sys.argv[2] if len(sys.argv) > 2 else None
    main_p = main_program()
    handler_p = handler_program()
    stop_p = stop_program()
    main_mem, main_addrs = assemble_with_abs(main_p)
    handler_mem, handler_addrs = assemble_with_abs(handler_p)
    stop_mem, stop_addrs = assemble_with_abs(stop_p)
    assert MAIN + len(main_mem) <= HANDLER, (hex(MAIN + len(main_mem)), hex(HANDLER))
    assert HANDLER + len(handler_mem) <= STOP, (hex(HANDLER + len(handler_mem)), hex(STOP))
    # Contiguous pilot image from MAIN through STOP + code.
    size = STOP + len(stop_mem) - MAIN
    image = bytearray(size)
    image[:len(main_mem)] = main_mem
    ho = HANDLER - MAIN
    image[ho:ho + len(handler_mem)] = handler_mem
    so = STOP - MAIN
    image[so:so + len(stop_mem)] = stop_mem
    lines = ["# deepeel saturn coverage v1: bank offset flags hits @address ~context"]
    for base, mem, addrs in ((MAIN, main_mem, main_addrs), (HANDLER, handler_mem, handler_addrs), (STOP, stop_mem, stop_addrs)):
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
