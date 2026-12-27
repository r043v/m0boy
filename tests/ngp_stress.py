"""Seeded random TLCS-900H programs for the translated code's parity check:
every instruction form the NGP emitter specialises (and a few it leaves to the
interpreter), in an endless loop under the V-INT, optionally with the H-INT
timer, the sound timer and the sound Z80 interrupting.  Everything is
assembled here; no ROM or ROM-derived data."""
import random

ENTRY = 0x200100


def le(v, n):
    return bytes((v >> (8 * i)) & 0xFF for i in range(n))


class Program:
    def __init__(self, seed):
        self.r = random.Random(seed)
        self.rom = bytearray(b"\xFF" * 0x80000)
        self.pc = ENTRY

    def emit(self, *b):
        data = b"".join(bytes((x & 0xFF,)) if isinstance(x, int) else x for x in b)
        off = self.pc - 0x200000
        self.rom[off:off + len(data)] = data
        self.pc += len(data)

    # ---- operands ----------------------------------------------------------
    def reg(self, size):
        """a register the program may write (XIX, XIY and XSP are pointers)"""
        return self.r.randrange(8) if size == 0 else self.r.choice((0, 1, 2, 3, 6))

    def imm(self, size):
        n = 1 << size
        v = self.r.choice((0, 1, (1 << (8 * n - 1)) - 1, 1 << (8 * n - 1), (1 << (8 * n)) - 1,
                           self.r.getrandbits(8 * n)))
        return le(v, n)

    def reg_prefix(self, size):
        """the first byte(s) naming a register operand"""
        if self.r.random() < 0.15:  # the register-code form
            i = self.reg(size)
            code = (0xF0 if i >= 4 else 0xE0) + 4 * (i & 3) if size else 0xE0 + 4 * (i >> 1) + (0 if i & 1 else 1)
            return bytes((0xC7 + 16 * size, code))
        return bytes((0xC8 + 16 * size + self.reg(size),))

    # ---- instructions --------------------------------------------------------
    def reg_op(self):
        r, size = self.r, self.r.randrange(3)
        kind = r.randrange(16)
        p = self.reg_prefix(size)
        R = self.reg(size)
        if kind < 5:
            self.emit(p, r.choice((0x80, 0x90, 0xA0, 0xB0, 0xC0, 0xD0, 0xE0, 0xF0)) + R)
        elif kind == 5:
            self.emit(p, r.choice((0x88, 0x98, 0xB8)) + R)
        elif kind == 6:
            self.emit(p, 0xC8 + r.randrange(8), self.imm(size))
        elif kind == 7:
            self.emit(p, 0x60 + r.randrange(16))
        elif kind == 8:
            self.emit(p, 0xA8 + r.randrange(8))
        elif kind == 9 and size < 2:
            self.emit(p, 0xD8 + r.randrange(8))
        elif kind == 10:
            self.emit(p, r.choice((0x12, 0x13)))
        elif kind == 11 and size < 2:
            self.emit(p, 0x30 + r.randrange(4), r.randrange(16))
        elif kind == 12:
            self.emit(p, 0xE8 + r.randrange(8), r.randrange(16))
        elif kind == 13:
            self.emit(p, 0x03, self.imm(size))
        elif kind == 14:
            self.emit(p, r.choice((0x06, 0x07, 0x0E, 0x70 + r.randrange(16))))  # interpreted
        else:
            self.emit(r.choice((0x10, 0x11, 0x12, 0x13, 0x00)) if r.random() < 0.5 else 0x20 + r.randrange(8))
            if self.rom[self.pc - 0x200001] in range(0x20, 0x28):
                self.emit(self.imm(0))

    def mem_prefix(self, size, dst=False):
        """a (mem) operand in the work RAM around 0x5000; XIY is reloaded first"""
        r = self.r
        base = 0xB0 if dst else 0x80 + 16 * size
        explicit = 0xF0 if dst else 0xC0 + 16 * size
        mode = r.randrange(7)
        if mode == 0:
            return bytes((base + 4,))                       # (XIX)
        if mode == 1:
            return bytes((base + 8 + 4, r.randrange(-64, 64) & 0xFF))
        if mode == 2:
            return bytes((explicit + 1,)) + le(0x5000 + r.randrange(-64, 64), 2)
        if mode == 3:
            return bytes((explicit + 2,)) + le(0x5000 + r.randrange(-64, 64), 3)
        if mode == 4:
            return bytes((explicit + 3, 0x03, 0xF0, 0xE0))  # (XIX+A)
        self.emit(0x45, le(0x5100 + r.randrange(-16, 16), 4))  # LD XIY
        return bytes((explicit + (4 if mode == 5 else 5), 0xF4 + r.randrange(3)))

    def src_op(self):
        r, size = self.r, self.r.randrange(3)
        kind = r.randrange(8)
        R = self.reg(size)
        if kind < 3:
            p = self.mem_prefix(size)
            self.emit(p, r.choice((0x80, 0x88, 0x90, 0x98, 0xA0, 0xA8, 0xC0, 0xC8,
                                   0xD0, 0xD8, 0xE0, 0xE8, 0xF0, 0xF8)) + R)
        elif kind == 3:
            self.emit(self.mem_prefix(size), 0x20 + R)
        elif kind == 4 and size < 2:
            p = self.mem_prefix(size)
            self.emit(p, 0x38 + r.randrange(8), self.imm(size))
        elif kind == 5 and size < 2:
            self.emit(self.mem_prefix(size), 0x60 + r.randrange(16))
        elif kind == 6:
            self.emit(self.mem_prefix(size), 0x04)          # PUSH (mem)
            self.emit(0x15 if size == 0 else 0x48 + 16 * (size - 1) + r.choice((0, 1, 2, 3)))  # POP
        else:
            # ROM, the raster line and the pad latch: direct or through the interpreter
            where = r.choice((0x200100, 0x8009, 0x8008, 0x6F82, 0x6F81, 0x9000, 0xA010, 0x8200, 0x8800, 0x0070))
            self.emit(0xC2 + 16 * size, le(where, 3), 0x20 + R)

    def dst_op(self):
        r = self.r
        kind = r.randrange(7)
        if kind == 0:
            self.emit(self.mem_prefix(0, True), 0x00, self.imm(0))
        elif kind == 1:
            self.emit(self.mem_prefix(0, True), 0x02, self.imm(1))
        elif kind == 2:
            size = r.randrange(3)
            self.emit(self.mem_prefix(0, True), 0x40 + 16 * size + self.reg(size))
        elif kind == 3:
            self.emit(self.mem_prefix(0, True), r.choice((0x20, 0x30)) + r.choice((0, 1, 2, 3)))
        elif kind == 4:
            self.emit(self.mem_prefix(0, True), r.choice((0xB0, 0xB8, 0xC0, 0xC8)) + r.randrange(8))
        elif kind == 5:
            where = r.choice((0x9000, 0x9800, 0xA030, 0x8200, 0x8284, 0x8801, 0x8C02, 0x8032, 0x8033, 0x8118))
            self.emit(0xF2, le(where, 3), 0x41)             # LD (nn),A
        else:
            self.emit(self.mem_prefix(0, True), 0x14, le(0x5000, 2))  # LD (mem),(nn): interpreted

    def stack_op(self):
        r, size = self.r, self.r.randrange(3)
        if size == 0:
            self.emit(r.choice((b"\x14", b"\x09" + self.imm(0))), 0x15)
        elif size == 1:
            self.emit(r.choice((bytes((0x28 + r.randrange(8),)), b"\x0B" + self.imm(1))), 0x48 + self.reg(1))
        else:
            self.emit(0x38 + r.randrange(8), 0x58 + self.reg(2))

    def simple(self):
        k = self.r.randrange(10)
        (self.reg_op if k < 4 else self.src_op if k < 6 else self.dst_op if k < 8 else self.stack_op)()

    def block(self, subs):
        r = self.r
        kind = r.randrange(12)
        if kind == 0:  # a conditional forward jump over one instruction
            at = self.pc
            form = r.randrange(3)
            self.pc += (2, 3, 5)[form]
            self.simple()
            end, self.pc = self.pc, at
            if form == 0:
                self.emit(0x60 + r.randrange(16), end - at - 2)
            elif form == 1:
                self.emit(0x70 + r.randrange(16), le(end - at - 3, 2))
            else:
                self.emit(0xF2, le(end, 3), 0xD0 + r.randrange(16))
            self.pc = end
        elif kind == 1:  # a counted loop
            self.emit(0x22, r.randrange(1, 9))              # LD B,#n
            top = self.pc
            self.emit(0xC8, 0x80 + r.choice((0, 1)))        # ADD W/A,W
            if r.random() < 0.5:
                self.emit(0x95, 0x80)                       # ADD WA,(XIY) word
            self.emit(0xCA, 0x1C, (top - (self.pc + 3)) & 0xFF)
        elif kind == 2:
            sub = r.choice(subs)
            form = r.randrange(3)
            if form == 0:
                self.emit(0x1D, le(sub, 3))
            elif form == 1:
                self.emit(0x1E, le(sub - (self.pc + 3), 2))
            else:
                self.emit(0xF2, le(sub, 3), 0xE0 + r.randrange(16))
        else:
            self.simple()


def stress(seed, timers=False, z80=False, length=900):
    p = Program(seed)
    r = p.r
    rom = p.rom
    rom[0x00:0x1C] = b"m0boy NGP stress".ljust(0x1C, b"\0")
    rom[0x1C:0x20] = le(ENTRY, 4)
    rom[0x23] = 0x10
    rom[0x24:0x30] = b"M0BOYSTRESS "

    def store(addr, value):
        p.emit(0xF2, le(addr, 3), 0x00, value)

    def vector(slot, handler):
        p.emit(0xF2, le(0x6FB8 + 4 * slot, 3), 0x02, le(handler & 0xFFFF, 2))
        store(0x6FB8 + 4 * slot + 2, handler >> 16)

    # subroutines and handlers first, past the main program
    p.pc = 0x204000
    subs = []
    for _ in range(6):
        subs.append(p.pc)
        for _ in range(r.randrange(1, 12)):
            p.simple()
        if r.random() < 0.5:
            p.emit(0xB0, 0xF0 + r.randrange(16))            # RET cc
        p.emit(0x0E)
    handlers = []
    for n in range(4):
        handlers.append(p.pc)
        p.emit(0x38, 0x39)                                  # PUSH XWA, XBC
        p.emit(0xD2, le(0x4000 + 2 * n, 3), 0x61)           # INCW 1,(nn)
        p.emit(0xD2, le(0x4000 + 2 * n, 3), 0x20)           # LD WA,(nn)
        p.emit(0xC9, 0xCC, 0x03)                            # AND A,#3
        p.emit(0xF2, le(0x9002 + 2 * n, 3), 0x41)           # a map entry
        p.emit(0x59, 0x58, 0x07)                            # POP, RETI

    p.pc = ENTRY
    p.emit(0x47, le(0x6C00, 4))                             # LD XSP
    p.emit(0x44, le(0x5000, 4))                             # LD XIX
    for i in (0, 1, 2, 3, 5, 6):
        p.emit(0x40 + i, le(r.getrandbits(32), 4))
    vector(5, handlers[0])                                  # V-INT
    for a, v in ((0x8000, 0xC0), (0x8006, 0xC6), (0x8118, 0x80), (0x8005, 0xFF), (0x8004, 0xA0),
                 (0x8109, 1), (0x810A, 2), (0x810B, 3)):
        store(a, v)
    for i in range(16):
        store(0xA010 + i, 0x55)
    if timers:
        vector(7, handlers[1])                              # timer 0: every 3 H-INTs
        vector(10, handlers[2])                             # timer 3: a rate
        store(0x73, 0x03)
        store(0x74, 0x30)
        store(0x22, 3)
        store(0x27, 5)
        store(0x24, 0)
        store(0x28, 0x04)
        store(0x20, 0x89)
    if z80:
        vector(6, handlers[3])
        store(0x71, 0x32)                                   # Z80 3, V-INT 2
        for i, b in enumerate(bytes.fromhex("3A00083C320008E63F20F53200C0320040" "18ED")):
            store(0x7000 + i, b)
        store(0xB8, 0x55)
        store(0xB9, 0x55)
    p.emit(0x06, 0x02)                                      # EI 2
    loop = p.pc
    for _ in range(length):
        p.block(subs)
    assert p.pc < 0x204000
    p.emit(0x1B, le(loop, 3))
    return bytes(rom)


def bench(kind="loops", z80=False):
    """The measuring program (host instructions per guest instruction):
    "loops" copies, sums, calls and compares without end under the V-INT;
    "idle" halts instead, for the cost of the video and the line ticks."""
    p = Program(0)
    rom = p.rom
    rom[0x00:0x1C] = b"m0boy NGP bench".ljust(0x1C, b"\0")
    rom[0x1C:0x20] = le(ENTRY, 4)
    rom[0x23] = 0x10
    rom[0x24:0x30] = b"M0BOYBENCH  "
    handler, sub, zhandler = 0x200800, 0x200900, 0x200840
    p.pc = handler
    p.emit(0x38, 0xD2, le(0x4000, 3), 0x61, 0x58, 0x07)    # PUSH XWA; INCW; POP; RETI
    p.pc = zhandler
    p.emit(0xD2, le(0x4002, 3), 0x61, 0x07)
    p.pc = sub
    p.emit(0xD9, 0x80, 0xC9, 0xCC, 0x0F, 0xC9, 0xD8, 0x66, 0x02, 0xD9, 0x61, 0x0E)
    p.pc = ENTRY

    def store(addr, value):
        p.emit(0xF2, le(addr, 3), 0x00, value)

    def vector(slot, at):
        p.emit(0xF2, le(0x6FB8 + 4 * slot, 3), 0x02, le(at & 0xFFFF, 2))
        store(0x6FB8 + 4 * slot + 2, at >> 16)

    p.emit(0x47, le(0x6C00, 4))
    vector(5, handler)
    store(0x8000, 0xC0)
    store(0x8006, 0xC6)
    if z80:
        vector(6, zhandler)
        store(0x71, 0x32)
        for i, b in enumerate(bytes.fromhex("3A00083C320008E63F20F53200C0320040" "18ED")):
            store(0x7000 + i, b)
        store(0xB8, 0x55)
        store(0xB9, 0x55)
    p.emit(0x06, 0x02)                                      # EI 2
    top = p.pc
    if kind == "idle":
        p.emit(0x05, 0x68, (top - (p.pc + 3)) & 0xFF)       # HALT; JR
        return bytes(rom)
    p.emit(0x44, le(0x5000, 4), 0x45, le(0x5200, 4))       # LD XIX, XIY
    p.emit(0x31, le(64, 2))                                 # LD BC,#64
    copy = p.pc
    p.emit(0xC5, 0xF0, 0x21, 0xF5, 0xF4, 0x41)             # LD A,(XIX+); LD (XIY+),A
    p.emit(0xC9, 0x82, 0xD9, 0x69)                          # ADD C?,A; DEC 1,BC
    p.emit(0xD9, 0xD8, 0x6E, (copy - (p.pc + 4)) & 0xFF)    # CP BC,#0; JR NZ
    p.emit(0x30, le(0x1234, 2), 0x21, 32)                   # LD WA,#; LD A,#32
    alu = p.pc
    p.emit(0xD8, 0x81, 0xD9, 0xD0, 0xEA, 0x88, 0xD8, 0xC8, le(3, 2), 0x1D, le(sub, 3))
    p.emit(0x94, 0x22, 0xB4, 0x52)                          # LD DE,(XIX); LD (XIX),DE
    p.emit(0xCB, 0x69, 0x6E, (alu - (p.pc + 4)) & 0xFF)     # DEC 1,C; JR NZ
    p.emit(0x1B, le(top, 3))
    return bytes(rom)


def coverage(trace):
    """deepeel coverage lines from a host's --trace output"""
    pcs = sorted({int(line.split()[1], 16) for line in trace.splitlines() if line[:1].isdigit()})
    offs = (pc - 0x200000 for pc in pcs if 0x200000 <= pc < 0x400000)
    return ("# deepeel ngp coverage v1: bank offset flags hits @address ~context\n"
            + "".join(f"{off >> 14:x} {off & 0x3FFF:x} 21 1\n" for off in offs))


if __name__ == "__main__":
    import sys
    open(sys.argv[1], "wb").write(stress(int(sys.argv[2]), "timers" in sys.argv, "z80" in sys.argv))
