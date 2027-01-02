#!/usr/bin/env python3
"""DOS flat x86 recompiler against its interpreter on random code.

Each synthetic LE program is a random sequence of translated 32-bit forms
(ALU and carry chains, inc/dec, test, shifts and rotates, flags, memory
loads/stores, movzx/movsx, xchg, push/pop, forward branches, REP string
operations and a short counted loop).  The generated host is run natively and with --interp at
several step budgets, including stops inside the loop: the printed state and
image hashes and the 16 MiB RAM dump must be identical.  No game data is used.
"""
from __future__ import annotations
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from dos_fixture import Asm, build_le  # noqa: E402

ENV = dict(os.environ, SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="dummy")
ENV.pop("DISPLAY", None)
ENV.pop("WAYLAND_DISPLAY", None)
# 32-bit ALU r/m32,r32 forms: ADD, OR, ADC, SBB, AND, SUB, XOR, CMP
ALU32 = (0x01, 0x09, 0x11, 0x19, 0x21, 0x29, 0x31, 0x39)


def run(*args, env=None):
    p = subprocess.run([str(a) for a in args], env=env or ENV, text=True, capture_output=True)
    if p.returncode:
        raise RuntimeError(" ".join(map(str, args)) + "\n" + p.stdout + p.stderr)
    return p.stdout + p.stderr


def summary(out):
    m = re.search(r"steps=(\d+) EIP=([0-9a-f]+) opcode=([0-9a-f]+) status=(\d+) "
                  r"video=([0-9a-f]+) run_hash=([0-9a-f]+) state_hash=([0-9a-f]+) "
                  r"audio_hash=([0-9a-f]+)", out)
    assert m, out
    return m.groups()


def random_program(seed: int):
    rnd = random.Random(seed)
    a = Asm(0x10000)
    DATA = 0x20000
    regs = [0, 1, 2, 3, 5, 6, 7]  # never ESP (4)

    def r32() -> int:
        return rnd.choice(regs)

    def data_addr() -> int:
        return DATA + 4 * rnd.randrange(0, 256)

    def modrm_rr(reg: int, rm: int) -> int:
        return 0xC0 | ((reg & 7) << 3) | (rm & 7)

    def modrm_abs(reg: int) -> list[int]:
        return [((reg & 7) << 3) | 5]

    def imm32(v: int) -> list[int]:
        return a.u32(v)

    def patched():
        """Only the immediate of the next instruction changes (a register is stored over it): code already
        translated must not keep the old constant."""
        source, target = r32(), r32()
        a.e(0x89, 0x05 | (source << 3), a.u32(a.here() + 6 + 1))     # mov [imm of the next mov], source
        a.e(0xB8 + target, imm32(rnd.getrandbits(32)))               # mov target, imm32 (rewritten)

    def simple(allow_control=False):
        if rnd.random() < 0.06:
            return patched()
        k = rnd.randrange(18)
        if k == 0:      # mov r32, imm32
            a.e(0xB8 + r32(), imm32(rnd.getrandbits(32)))
        elif k == 1:    # mov r32, r32
            r, s = r32(), r32()
            a.e(0x89, modrm_rr(s, r))
        elif k == 2:    # mov [abs], r32 / mov r32, [abs]
            r = r32()
            if rnd.randrange(2):
                a.e(0x89, *modrm_abs(r), imm32(data_addr()))
            else:
                a.e(0x8B, *modrm_abs(r), imm32(data_addr()))
        elif k == 3:    # ALU r,r
            op = rnd.choice(ALU32)
            r, s = r32(), r32()
            a.e(op, modrm_rr(s, r))
        elif k == 4:    # ALU r, imm32 (81) or imm8 sign extended (83)
            op = rnd.randrange(8)
            r = r32()
            if rnd.randrange(2):
                a.e(0x81, modrm_rr(op, r), imm32(rnd.getrandbits(32)))
            else:
                a.e(0x83, modrm_rr(op, r), rnd.randrange(256))
        elif k == 5:    # ALU r/m32[abs], r32 or r32, r/m32[abs]
            op = rnd.choice(ALU32)
            r = r32()
            if rnd.randrange(2):
                a.e(op, *modrm_abs(r), imm32(data_addr()))      # [abs], r
            else:
                a.e(op + 2, *modrm_abs(r), imm32(data_addr()))  # r, [abs]
        elif k == 6:    # test r,r and test r/m32, imm32
            if rnd.randrange(2):
                r, s = r32(), r32()
                a.e(0x85, modrm_rr(s, r))
            else:
                r = r32()
                a.e(0xF7, modrm_rr(0, r), imm32(rnd.getrandbits(32)))
        elif k == 7:    # inc/dec r32 and memory
            r = r32()
            if rnd.randrange(2):
                a.e(rnd.choice([0x40, 0x48]) + r)
            else:
                a.e(0xFF, *modrm_abs(rnd.choice([0, 1])), imm32(data_addr()))
        elif k == 8:    # shift/rotate reg or [abs] by imm8 / 1
            op = rnd.randrange(8)
            r = r32()
            if rnd.randrange(2):
                if rnd.randrange(2):
                    a.e(0xC1, modrm_rr(op, r), rnd.randrange(1, 32))
                else:
                    a.e(0xD1, modrm_rr(op, r))
            else:
                if rnd.randrange(2):
                    a.e(0xC1, *modrm_abs(op), imm32(data_addr()), rnd.randrange(1, 32))
                else:
                    a.e(0xD1, *modrm_abs(op), imm32(data_addr()))
        elif k == 9:    # movzx / movsx from memory abs or register
            dst = r32()
            ext = rnd.choice([0xB6, 0xB7, 0xBE, 0xBF])
            if rnd.randrange(2):
                a.e(0x0F, ext, *modrm_abs(dst), imm32(data_addr()))
            else:
                a.e(0x0F, ext, modrm_rr(dst, r32()))
        elif k == 10:   # xchg r,r
            r, s = r32(), r32()
            a.e(0x87, modrm_rr(s, r))
        elif k == 11:   # push/pop pair (keeps ESP balanced)
            r = r32()
            a.e(0x50 + r)
            a.e(0x58 + r32())
        elif k == 12:   # flags then adc/sbb
            if rnd.randrange(2):
                a.e(rnd.choice([0xF8, 0xF9]))  # clc / stc
            op = rnd.choice([0x11, 0x19])           # adc / sbb r,r
            r, s = r32(), r32()
            a.e(op, modrm_rr(s, r))
        elif k == 13:   # lea r,[base+index*scale+disp8]
            dst, base, idx = r32(), r32(), r32()
            scale = rnd.randrange(4)
            a.e(0x8D, 0x40 | ((dst & 7) << 3) | 4,
                (scale << 6) | ((idx & 7) << 3) | (base & 7), rnd.randrange(1, 128))
        elif k == 14:   # test al/ax/eax imm via A9
            a.e(0xA9, imm32(rnd.getrandbits(32)))
        elif k == 15:   # not / neg reg
            r = r32()
            if rnd.randrange(2):
                a.e(0xF7, modrm_rr(2, r))  # not
            else:
                a.e(0xF7, modrm_rr(3, r))  # neg
        elif k == 16:   # mul / imul one-operand reg (keep small operands)
            r = r32()
            a.e(0xF7, modrm_rr(rnd.choice([4, 5]), r))
        else:
            # 8-bit forms to exercise byte widths and partial registers
            if rnd.randrange(2):
                a.e(0x04 + 8 * rnd.randrange(8), rnd.randrange(256))  # ALU AL, imm8
            else:
                op = rnd.choice([0x00, 0x08, 0x10, 0x18, 0x20, 0x28, 0x30, 0x38])
                a.e(op, modrm_rr(r32(), r32()))  # 8-bit ALU r8,r8

    def rep_string():
        """REP MOVS/STOS/LODS/CMPS/SCAS of every size, both directions, source and destination overlapping."""
        width = rnd.choice([1, 2, 4])
        op = rnd.choice([0xA4, 0xAA, 0xAC, 0xA6, 0xAE]) + (width != 1)
        prefix = rnd.choice([0xF3, 0xF2]) if op & 0xF6 == 0xA6 else 0xF3
        count = rnd.randrange(0, 40)
        backward = rnd.randrange(2)
        start = DATA + 0x400 + rnd.randrange(0, 0x100)
        a.e(0xB9, imm32(count))
        a.e(0xBE, imm32(start))
        a.e(0xBF, imm32(start + rnd.choice([-8, -4, -1, 0, 1, 4, 8, 0x100])))
        if backward:
            a.e(0xFD)                   # std
        a.e(*([prefix] + ([0x66] if width == 2 else []) + [op]))
        if backward:
            a.e(0xFC)                   # cld

    def rep_over_itself():
        """REP STOSB that rewrites its own bytes: the next iteration must fetch the new ones."""
        a.e(0xB0, 0x90)                                                 # mov al, nop
        a.e(0xB9, imm32(rnd.randrange(2, 8)))
        a.e(0xBF, imm32(a.here() + 5 - rnd.randrange(0, 3)))            # at or before the rep
        a.e(0xF3, 0xAA)

    a.e(0x1E)                           # push ds
    a.e(0x07)                           # pop es: string destinations use the flat data segment
    # random register setup
    for r in regs:
        a.e(0xB8 + r, imm32(rnd.getrandbits(32)))

    # forward branches with simple skipped straight-line code
    for _ in range(12):
        cc = rnd.randrange(16)
        if rnd.randrange(4) == 0:       # LOOPNE / LOOPE / JECXZ over straight code
            target = f"skip{_}"
            if rnd.randrange(2):
                a.e(0x31, 0xC9)         # xor ecx,ecx
            a.rel8(rnd.choice([0xE0, 0xE1, 0xE3]), target)
            simple()
            a.label(target)
        elif rnd.randrange(2):
            target = f"skip{_}"
            if rnd.randrange(2):
                a.rel8(0x70 | cc, target)
            else:
                a.starts.append(a.here())
                a.b += bytes([0x0F, 0x80 | cc]) + b"\0\0\0\0"
                a.fix.append((a.here(), "rel32", target, len(a.b) - 4))
            for _ in range(rnd.randrange(1, 4)):
                simple()
            a.label(target)
        else:
            simple()

    for _ in range(6):
        rep_string()
        simple()
    rep_over_itself()

    # short counted loop: does not touch ECX inside
    counter = rnd.randrange(2, 12)
    a.e(0xB9, imm32(counter))
    a.label("loop")
    outer_regs = list(regs)
    inner_regs = [r for r in outer_regs if r != 1]
    try:
        regs[:] = inner_regs
        patched()       # at least once a lap, with a value that changes
        for _ in range(rnd.randrange(3, 12)):
            simple()
    finally:
        regs[:] = outer_regs
    if rnd.randrange(2):
        a.rel8(0xE2, "loop")   # loop
    else:
        a.e(0x49)              # dec ecx
        a.rel8(0x75, "loop")   # jnz loop
    # terminate through INT 21h
    a.e(0xB8, imm32(0x4C00), 0xCD, 0x21)
    code = a.resolve()
    starts = sorted(set(0x300 + (at - 0x10000) for at in a.starts))
    return build_le(code), starts


def main():
    cli = Path(sys.argv[1])
    seeds = [1, 2, 3, 4, 5, 6] if len(sys.argv) < 3 else [int(x) for x in sys.argv[2:]]
    work = Path(tempfile.mkdtemp(prefix="dos_random_"))
    try:
        for seed in seeds:
            root = work / f"s{seed}"
            root.mkdir()
            le, starts = random_program(seed)
            program = root / "RAND.EXE"
            program.write_bytes(le)
            cov = root / "rand.cov"
            cov.write_text("# deepeel dos coverage v1: bank offset flags hits run\n" +
                           "".join(f"{off >> 14:x} {off:x} 21 1 1\n" for off in starts))
            project = root / "proj"
            out = run(cli, program, "--system", "dos", "--target", "desktop",
                      "--coverage", cov, "--output-prefix", "rand", "-o", project)
            m = re.search(r"instructions:\s+(\d+) translated", out)
            assert m and int(m.group(1)) > 20, out
            build = root / "build"
            run("cmake", "-G", "Ninja", "-S", project / "host", "-B", build,
                "-DCMAKE_BUILD_TYPE=Release", "-DM0BOY_LTO=OFF")
            run("cmake", "--build", build, "--parallel", "1")
            exe = build / "rand_host"
            assert exe.is_file(), exe
            for steps in (1, 2, 3, 7, 31, 137, 500, 2000, 100000):
                ram_n, ram_i = root / f"n{steps}.ram", root / f"i{steps}.ram"
                out_n = run(exe, "--steps", steps, "--ram-dump", ram_n)
                out_i = run(exe, "--steps", steps, "--interp", "--ram-dump", ram_i)
                sn, si = summary(out_n), summary(out_i)
                if sn != si:
                    raise AssertionError(f"seed {seed} steps {steps}: native != interp\n{out_n}\n{out_i}")
                if ram_n.read_bytes() != ram_i.read_bytes():
                    raise AssertionError(f"seed {seed} steps {steps}: RAM differs")
            print(f"dos random seed {seed}: ok ({len(starts)} heads, {m.group(1)} translated)")
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("dos random: ok")


if __name__ == "__main__":
    main()
