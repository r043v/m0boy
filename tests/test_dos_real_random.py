#!/usr/bin/env python3
"""Real-mode translated code against the interpreter on random COM programs.

16-bit ALU, memory and stack forms, segment prefixes, REP string moves
(DS: and CS: sources), forward branches, a counted loop, near calls, far calls
through an alias of the code segment, and a rewritten immediate.  Coverage
comes from the interpreter run; the translated host must end every step budget
with the same registers, image hash and RAM.  No game data is used.
"""
from __future__ import annotations
import os
import random
import re
import shutil
import struct
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_dos_random import ENV, run, summary  # noqa: E402
from test_dos_real import build  # noqa: E402

ORG = 0x100
ALU = (0x01, 0x09, 0x11, 0x19, 0x21, 0x29, 0x31, 0x39)   # r/m16, r16
SREG_PREFIX = (0x26, 0x2E, 0x36, 0x3E)


def random_program(seed: int) -> bytes:
    rnd = random.Random(seed)
    code = bytearray()

    def emit(*bytes_):
        code.extend(bytes_)

    def word(value: int):
        code.extend(struct.pack("<H", value & 0xFFFF))

    free = (0, 2)                     # AX, DX: values
    pointers = (3, 6, 7, 5)           # BX, SI, DI, BP: small addresses

    def reg() -> int:
        return rnd.choice(free)

    def rr(r: int, m: int) -> int:
        return 0xC0 | (r << 3) | m

    def memory(r: int):
        """ModRM for a small address: [abs16] or [ptr+disp8]."""
        if rnd.randrange(2):
            emit(0x06 | (r << 3))
            word(rnd.randrange(0, 0x800))
        else:
            emit(0x40 | (r << 3) | rnd.randrange(8), rnd.randrange(0, 64))

    def pointer_setup():
        for p in pointers:
            emit(0xB8 + p)
            word(rnd.randrange(0, 0x400) & ~1)

    def simple():
        k = rnd.randrange(19)
        if k == 14:                                   # decimal adjusts, AAM, AAD, CMC
            emit(*rnd.choice(((0x27,), (0x2F,), (0x37,), (0x3F,), (0xF5,),
                              (0xD4, rnd.randrange(1, 256)), (0xD5, rnd.randrange(256)))))
        elif k == 15:                                 # XLAT
            emit(0xD7)
        elif k == 16:                                 # LES / LDS of a pointer with the same segment
            sreg = rnd.choice((0, 3))                 # es, ds
            emit(0x8C, 0xC0 | (sreg << 3) | 2)        # mov dx, sreg
            emit(0x89, 0x16)
            word(0x0902)
            emit(0xC7, 0x06)
            word(0x0900)
            word(rnd.getrandbits(16))
            emit(0xC4 if sreg == 0 else 0xC5, 0x06)
            word(0x0900)
        elif k == 17:                                 # ENTER / LEAVE
            emit(0xC8)
            word(rnd.randrange(0, 32) & ~1)
            emit(rnd.randrange(0, 3))
            emit(0x52, 0x5A, 0xC9)
        elif k == 18:                                 # direct far jump over a trap (cs = 0x1000)
            emit(0xEA)
            word(ORG + len(code) + 4 + 2)
            word(0x1000)
            emit(0xCD, 0x20)
        elif k == 0:
            emit(0xB8 + reg())
            word(rnd.getrandbits(16))
        elif k == 1:
            emit(rnd.choice(ALU), rr(reg(), reg()))
        elif k == 2:                                  # ALU / MOV with memory, maybe prefixed
            if rnd.randrange(3) == 0:
                emit(rnd.choice((0x26, 0x3E)))
            op = rnd.choice(ALU + (0x89,))
            emit(op + (2 if rnd.randrange(2) else 0))
            memory(reg())
        elif k == 3:                                  # ALU r/m16, imm
            if rnd.randrange(2):
                emit(0x81, rr(rnd.randrange(8), reg()))
                word(rnd.getrandbits(16))
            else:
                emit(0x83, rr(rnd.randrange(8), reg()), rnd.randrange(256))
        elif k == 4:                                  # inc/dec register and memory
            if rnd.randrange(2):
                emit(rnd.choice((0x40, 0x48)) + reg())
            else:
                emit(0xFF)
                memory(rnd.randrange(2))
        elif k == 5:                                  # shifts and rotates
            emit(0xD1 if rnd.randrange(2) else 0xD3)
            if rnd.randrange(2):
                emit(rr(rnd.randrange(8), reg()))
            else:
                memory(rnd.randrange(8))
        elif k == 6:                                  # flags into arithmetic
            emit(rnd.choice((0xF8, 0xF9, 0xF5)))
            emit(rnd.choice((0x11, 0x19)), rr(reg(), reg()))
        elif k == 7:
            emit(0x50 + reg(), 0x58 + reg())
        elif k == 8:                                  # 8-bit forms
            if rnd.randrange(2):
                emit(0x04 + 8 * rnd.randrange(8), rnd.randrange(256))
            else:
                emit(8 * rnd.randrange(8), rr(rnd.randrange(8) & 6, rnd.randrange(8) & 6))
        elif k == 9:                                  # LEA, XCHG
            if rnd.randrange(2):
                emit(0x8D)
                memory(reg())
            else:
                emit(0x87, rr(reg(), reg()))
        elif k == 10:                                 # NOT / NEG / MUL
            emit(0xF7, rr(rnd.choice((2, 3, 4, 5)), reg()))
        elif k == 11:                                 # read the code segment (CS: override)
            emit(0x2E, 0x8B, 0x06 | (reg() << 3))
            word(ORG + rnd.randrange(0, 32))
        elif k == 12:                                 # MOVZX-like 8-bit memory read
            emit(0x8A)
            memory(rnd.choice((0, 2, 4, 6)))
        else:                                         # pushf / popf around an operation
            emit(0x9C, rnd.choice(ALU), rr(reg(), reg()), 0x9D)

    def string_move():
        emit(0xBE)
        word(rnd.randrange(0, 0x200))
        emit(0xBF)
        word(rnd.randrange(0x200, 0x400))
        emit(0xB9)
        word(rnd.randrange(0, 200))
        emit(0xFC)
        if rnd.randrange(3) == 0:
            emit(0x2E)                                # copy from the code segment
        if rnd.randrange(4):
            emit(0xF3)
        emit(rnd.choice((0xA4, 0xA5, 0xAA, 0xAB, 0xAC, 0xAD)))
        pointer_setup()

    calls: list[tuple[int, int]] = []                 # (patch offset, subroutine)
    fars: list[tuple[int, int]] = []
    direct: list[int] = []                            # CALL FAR ptr16:16 offsets to patch
    far_pop = 0

    # ds = es = cs + 0x200 paragraphs: random writes stay clear of code and stack
    emit(0x8C, 0xC8, 0x05, 0x00, 0x02, 0x8E, 0xD8, 0x8E, 0xC0)
    pointer_setup()
    for r in free:
        emit(0xB8 + r)
        word(rnd.getrandbits(16))
    for _ in range(14):
        k = rnd.randrange(9)
        if k == 0:                                    # conditional branch over straight code
            emit(0x70 | rnd.randrange(16), 0)
            at = len(code)
            for _ in range(rnd.randrange(1, 4)):
                simple()
            code[at - 1] = len(code) - at
        elif k == 1:
            string_move()
        elif k == 2:
            emit(0xE8)
            calls.append((len(code), rnd.randrange(2)))
            word(0)
        elif k == 3:                                  # far call through CS+4: same bytes, other segment
            emit(0x8C, 0xC8, 0x05, 0x04, 0x00)        # ax = cs + 4
            emit(0x2E, 0xA3)
            seg_at = len(code)
            word(0)
            emit(0x2E, 0xFF, 0x1E)                    # call far [cs:ptr]
            fars.append((len(code), seg_at))
            word(0)
        elif k == 8:                                  # direct far call, RETF imm16
            emit(0x50, 0x9A)
            word(ORG + far_pop - 0x40 if far_pop else 0)
            direct.append(len(code) - 2)
            word(0x1004)
        elif k == 4:                                  # only the next immediate changes
            emit(0x2E, 0xA3)
            word(ORG + len(code) + 2 + 1)
            emit(0xB8 + reg())
            word(rnd.getrandbits(16))
        else:
            simple()

    emit(0xB9)
    word(rnd.randrange(2, 12))
    top = len(code)
    emit(0x51)                                        # push cx
    emit(0x2E, 0x89, 0x0E)
    word(ORG + len(code) + 2 + 1)
    emit(0xBA)
    word(0)                                           # mov dx, imm: rewritten every lap
    for _ in range(rnd.randrange(3, 10)):
        simple()
    emit(0x59)                                        # pop cx
    if rnd.randrange(2) and top - len(code) - 2 >= -128:
        emit(0xE2, (top - len(code) - 2) & 0xFF)
    else:
        emit(0x49, 0x74, 0x03, 0xE9)                  # dec cx; jz +3; jmp near
        word(top - len(code) - 2)
    emit(0xB8, 0x00, 0x4C, 0xCD, 0x21)

    near = []
    for _ in range(2):
        near.append(len(code))
        for _ in range(rnd.randrange(1, 4)):
            simple()
        emit(0xC3)
    far_sub = len(code)
    for _ in range(rnd.randrange(1, 4)):
        simple()
    emit(0xCB)
    far_pop = len(code)
    simple()
    emit(0xCA, 0x02, 0x00)
    for at in direct:
        struct.pack_into("<H", code, at, ORG + far_pop - 0x40)
    for at, sub in calls:
        struct.pack_into("<H", code, at, (near[sub] - (at + 2)) & 0xFFFF)
    for ptr_at, seg_at in fars:
        ptr = len(code)
        word(ORG + far_sub - 0x40)                    # offset in CS+4
        word(0)                                       # segment, stored at run time
        struct.pack_into("<H", code, ptr_at, ORG + ptr)
        struct.pack_into("<H", code, seg_at, ORG + ptr + 2)
    assert ORG + len(code) < 0x2000 and (not fars or ORG + far_sub >= 0x40)
    return bytes(code)


def main():
    cli = Path(sys.argv[1])
    seeds = [1, 2, 3, 4] if len(sys.argv) < 3 else [int(x) for x in sys.argv[2:]]
    work = Path(tempfile.mkdtemp(prefix="dos_real_random_"))
    try:
        for seed in seeds:
            root = work / f"s{seed}"
            root.mkdir()
            program = root / "RAND.COM"
            program.write_bytes(random_program(seed))
            os.chdir(root)
            _, plain = build(cli, root / "plain", program)
            cov = root / "rand.cov"
            full = summary(run(plain, "--steps", 100000, env=dict(ENV, M0_COVERAGE=str(cov))))
            assert full[3] != "0" and 40 < int(full[0]) < 100000, (seed, full)
            out, native = build(cli, root / "native", program, "--coverage", cov)
            m = re.search(r"instructions:\s+(\d+) translated", out)
            assert m and int(m.group(1)) > 20, out
            for steps in (1, 2, 3, 7, 31, 71, 137, 251, 500, 1009, 100000):
                ram_n, ram_i = root / f"n{steps}.ram", root / f"i{steps}.ram"
                out_n = run(native, "--steps", steps, "--ram-dump", ram_n)
                out_i = run(native, "--steps", steps, "--interp", "--ram-dump", ram_i)
                if summary(out_n) != summary(out_i):
                    raise AssertionError(f"seed {seed} steps {steps}: native != interp\n{out_n}\n{out_i}")
                assert ram_n.read_bytes() == ram_i.read_bytes(), f"seed {seed} steps {steps}: RAM differs"
            print(f"dos real random seed {seed}: ok ({m.group(1)} translated, {full[0]} steps)")
    finally:
        os.chdir("/")
        shutil.rmtree(work, ignore_errors=True)
    print("dos real random: ok")


if __name__ == "__main__":
    main()
