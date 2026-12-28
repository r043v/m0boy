#!/usr/bin/env python3
"""Cortex-M0+ recompiler against its interpreter on random Thumb-1 code.

Each synthetic firmware is a loop of random instruction forms (ALU, shifts,
high registers including PC reads, load/store variants, literal loads,
PUSH/POP, LDM/STM, BL/BX, conditional skips, controlled PC writes and some
32-bit MRS/MSR fallbacks).  The interpreter and the recompiled native build
run the same number of instructions and must end on the same registers,
cycles, memory, PC and fault state.  Full coverage (every instruction start)
and a thinned coverage (a third of the heads dropped) are both tried.  No ROM
or game data is used."""
from __future__ import annotations
import random
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path


def run(*args: object, **kw: object) -> str:
    p = subprocess.run([str(a) for a in args], text=True, capture_output=True, **kw)
    if p.returncode:
        raise RuntimeError(" ".join(map(str, args)) + "\n" + p.stdout + p.stderr)
    return p.stdout


class ThumbAsm:
    def __init__(self, base: int):
        self.base = base
        self.code = bytearray()
        self.labels: dict[str, int] = {}
        self.fix: list[tuple] = []
        self.lits: list[object] = []
        self.starts: set[int] = set()

    @property
    def pc(self) -> int:
        return self.base + len(self.code)

    def h(self, hw: int) -> None:
        assert 0 <= hw <= 0xffff, hex(hw)
        self.code += struct.pack("<H", hw & 0xffff)

    def start_mark(self) -> None:
        self.starts.add(len(self.code))

    def label(self, name: str) -> None:
        assert name not in self.labels, name
        self.labels[name] = self.pc

    def cond(self, cc: int, target: str) -> None:
        self.start_mark()
        self.h(0xD000 | (cc << 8))
        pos = len(self.code)
        self.code += b"\0\0"
        self.fix.append(("cond", pos, target))

    def b(self, target: str) -> None:
        self.start_mark()
        self.h(0xE000)
        pos = len(self.code)
        self.code += b"\0\0"
        self.fix.append(("b", pos, target))

    def bl(self, target: str) -> None:
        self.start_mark()
        self.h(0xF000)
        self.h(0xD000)
        self.fix.append(("bl", len(self.code) - 4, target))

    def ldr_lit(self, rd: int, lit: int) -> None:
        self.start_mark()
        assert rd < 8
        self.h(0x4800 | (rd << 8))
        pos = len(self.code) - 2
        self.fix.append(("ldr", pos, lit))

    def lit(self, value: object) -> int:
        idx = len(self.lits)
        self.lits.append(value)
        return idx

    def word_raw(self, value: int) -> None:
        self.start_mark()
        self.code += struct.pack("<I", value & 0xffffffff)

    def finish(self) -> bytes:
        while len(self.code) % 4:
            self.h(0xBF00)
        pool = self.base + len(self.code)
        for i, value in enumerate(self.lits):
            self.labels[f"__lit{i}"] = pool + 4 * i
            if isinstance(value, tuple):
                name, delta = value
                v = (self.labels[name] + delta) & 0xffffffff
            else:
                v = int(value) & 0xffffffff
            self.code += struct.pack("<I", v)
        for kind, pos, label in self.fix:
            pc = self.base + pos - (2 if kind in ("cond", "b") else 0)
            if kind == "bl":
                pc = self.base + pos
            tgt = self.labels[f"__lit{label}" if isinstance(label, int) else label]
            if kind == "cond":
                off = tgt - (pc + 4)
                assert off % 2 == 0 and -256 <= off <= 254, (label, off)
                hw = struct.unpack_from("<H", self.code, pos - 2)[0]
                self.code[pos - 2:pos] = struct.pack("<H", (hw & 0xff00) | ((off >> 1) & 0xff))
            elif kind == "b":
                off = tgt - (pc + 4)
                assert off % 2 == 0 and -2048 <= off <= 2046, (label, off)
                self.code[pos - 2:pos] = struct.pack("<H", 0xE000 | ((off >> 1) & 0x7ff))
            elif kind == "bl":
                off = tgt - (pc + 4)
                assert off % 2 == 0 and -(1 << 24) <= off < (1 << 24), (label, off)
                u = off & 0x1ffffff
                s = (u >> 24) & 1
                i1 = (u >> 23) & 1
                i2 = (u >> 22) & 1
                imm10 = (u >> 12) & 0x3ff
                imm11 = (u >> 1) & 0x7ff
                j1 = 1 ^ i1 ^ s
                j2 = 1 ^ i2 ^ s
                self.code[pos:pos + 4] = struct.pack(
                    "<HH", 0xF000 | (s << 10) | imm10,
                    0xD000 | (j1 << 13) | (j2 << 11) | imm11)
            elif kind == "ldr":
                pc = self.base + pos
                aligned = (pc + 4) & ~3
                diff = tgt - aligned
                assert diff >= 0 and diff % 4 == 0 and diff // 4 <= 255, (label, diff)
                self.code[pos] = diff // 4
        return bytes(self.code)


def lsls_imm(rd: int, rm: int, imm: int) -> int:
    return 0x0000 | ((imm & 31) << 6) | ((rm & 7) << 3) | (rd & 7)


def high_op(kind: int, dst: int, src: int) -> int:
    return (0x4400 | (kind << 8) | ((dst & 8) << 4) | ((src & 15) << 3) | (dst & 7)) & 0xffff


def firmware(seed: int, board: str) -> tuple[bytes, list[int]]:
    rnd = random.Random(seed)
    base = 0 if board == "pokitto" else 0x4000
    ram = 0x10000000 if board == "pokitto" else 0x20000000
    a = ThumbAsm(base + 8)
    low = list(range(6))
    high = list(range(8, 13))

    def reg() -> int:
        return rnd.choice(low)

    def src_reg() -> int:
        return rnd.choice(low + high)

    def simple_alu() -> None:
        a.start_mark()
        k = rnd.randrange(12)
        if k == 0:
            a.h(0x2000 | (reg() << 8) | rnd.randrange(256))
        elif k == 1:
            a.h(rnd.choice((0x2800, 0x3000, 0x3800)) | (reg() << 8) | rnd.randrange(256))
        elif k == 2:
            a.h(0x1800 | (reg() << 6) | (reg() << 3) | reg())
        elif k == 3:
            a.h(0x1A00 | (reg() << 6) | (reg() << 3) | reg())
        elif k == 4:
            a.h(0x1C00 | (rnd.randrange(8) << 6) | (reg() << 3) | reg())
        elif k == 5:
            a.h(0x1E00 | (rnd.randrange(8) << 6) | (reg() << 3) | reg())
        elif k == 6:
            a.h(0x0000 | (rnd.randrange(1, 32) << 6) | (reg() << 3) | reg())
        elif k == 7:
            a.h(0x0800 | (rnd.randrange(32) << 6) | (reg() << 3) | reg())
        elif k == 8:
            a.h(0x1000 | (rnd.randrange(1, 32) << 6) | (reg() << 3) | reg())
        elif k == 9:
            fn = rnd.choice((0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15))
            a.h(0x4000 | (fn << 6) | (reg() << 3) | reg())
        elif k == 10:
            a.h(rnd.choice((0xB200, 0xBA00)) | (rnd.choice((0, 1, 3)) << 6) | (reg() << 3) | reg())
        else:
            kind = rnd.choice((0, 1, 2))
            dst = rnd.choice(low + high)
            src = rnd.choice(low + high + [15]) if rnd.random() < 0.25 else src_reg()
            if dst == 15:
                dst = reg()
            a.h(high_op(kind, dst, src))

    label_no = [0]

    def fresh(prefix: str) -> str:
        label_no[0] += 1
        return f"{prefix}{label_no[0]}"

    def instruction() -> None:
        roll = rnd.random()
        if roll < 0.34:
            simple_alu()
        elif roll < 0.62:
            # memory forms with safe addresses on r7 (RAM base), index r6 = 0
            k = rnd.randrange(7)
            r = reg()
            if k == 0:
                a.start_mark(); a.h(rnd.choice((0x6000, 0x6800)) | (rnd.randrange(16) << 6) | (7 << 3) | r)
            elif k == 1:
                a.start_mark(); a.h(rnd.choice((0x7000, 0x7800)) | (rnd.randrange(16) << 6) | (7 << 3) | r)
            elif k == 2:
                a.start_mark(); a.h(rnd.choice((0x8000, 0x8800)) | (rnd.randrange(16) << 6) | (7 << 3) | r)
            elif k == 3:
                a.start_mark(); a.h(0x5000 | (rnd.randrange(8) << 9) | (6 << 6) | (7 << 3) | r)
            elif k == 4:
                a.start_mark(); a.h(rnd.choice((0x9000, 0x9800)) | (r << 8) | rnd.randrange(16))
            elif k == 5:
                a.start_mark(); a.h(0xA000 | (r << 8) | rnd.randrange(16))
            else:
                mask = rnd.randrange(1, 32) & 0x1f
                load = rnd.randrange(2) == 0
                a.start_mark(); a.h((0xC800 if load else 0xC000) | (7 << 8) | mask)
                a.start_mark(); a.h(0x2000 | (7 << 8) | (0x10 if board == "pokitto" else 0x02))
                a.start_mark(); a.h(lsls_imm(7, 7, 24 if board == "pokitto" else 28))
        elif roll < 0.70:
            # PUSH/POP pair with the same count keeps SP balanced
            mask = rnd.randrange(1, 32) & 0x1f
            a.start_mark(); a.h(0xB400 | mask)
            n = bin(mask).count("1")
            bits = list(range(5)); rnd.shuffle(bits)
            pop = sum(1 << b for b in bits[:n])
            a.start_mark(); a.h(0xBC00 | pop)
        elif roll < 0.78:
            # conditional skip over a few simple instructions
            cc = rnd.randrange(14)
            label = fresh("skip")
            a.cond(cc, label)
            for _ in range(rnd.randrange(1, 4)):
                simple_alu()
            a.label(label)
        elif roll < 0.83:
            # BL to the shared helper and BX LR return
            a.bl("helper")
        elif roll < 0.86:
            # literal load from the pool
            lit = 0x12345678 ^ rnd.getrandbits(32)
            idx = a.lit(lit)
            a.ldr_lit(reg(), idx)
        elif roll < 0.89:
            # controlled BX/BLX to the next label with the Thumb bit set
            target = fresh("bx")
            idx = a.lit((target, 1))
            a.ldr_lit(5, idx)
            a.start_mark()
            a.h((0x4780 if rnd.randrange(2) else 0x4700) | (5 << 3))
            a.label(target)
        elif roll < 0.92:
            # controlled MOV pc, r4 to the next label (even target)
            target = fresh("movpc")
            idx = a.lit((target, 0))
            a.ldr_lit(4, idx)
            a.start_mark(); a.h(high_op(2, 15, 4))  # MOV pc, r4
            a.label(target)
        elif roll < 0.94:
            # controlled POP {pc} with an odd return address
            target = fresh("poppc")
            idx = a.lit((target, 1))
            a.ldr_lit(3, idx)
            a.start_mark(); a.h(0xB408)             # PUSH {r3}
            a.start_mark(); a.h(0xBD00)             # POP {pc}
            a.label(target)
        elif roll < 0.97:
            # CPS bits and 32-bit MRS/MSR fallbacks
            a.start_mark()
            if rnd.randrange(2):
                a.h(rnd.choice((0xB662, 0xB672)))
            else:
                r = reg()
                if rnd.randrange(2) == 0:
                    a.h(0xF3EF); a.h(0x8000 | (r << 8))          # MRS r, APSR
                else:
                    a.h(0xF380 | r); a.h(0x8800)                  # MSR APSR, r
        elif roll < 0.985:
            a.start_mark(); a.h(rnd.choice((0xBF00, 0xBF10, 0xBF20, 0xBF30, 0xBF40)))
        else:
            a.start_mark(); a.h(rnd.choice((0x5600, 0x5A00, 0x5C00, 0x5E00)) | (6 << 6) | (7 << 3) | reg())

    # initial state: r7 = ram base, r6 = 0
    a.start_mark(); a.h(0x2000 | (7 << 8) | (0x10 if board == "pokitto" else 0x02))
    a.start_mark(); a.h(lsls_imm(7, 7, 24 if board == "pokitto" else 28))
    a.start_mark(); a.h(0x2000 | (6 << 8) | 0)
    a.label("main")
    for _ in range(rnd.randrange(55, 95)):
        instruction()
    a.b("main")
    a.label("helper")
    for _ in range(rnd.randrange(2, 7)):
        simple_alu()
    a.start_mark(); a.h(0x4770)               # BX LR
    code = a.finish()
    reset = base + 8
    fw = bytearray(8)
    struct.pack_into("<II", fw, 0, ram + 0x8000, reset | 1)
    fw += code
    # pad so a 32-bit instruction at the end never runs off the flash
    fw += b"\x00\xbf" * 8
    starts = sorted({8 + off for off in a.starts if 8 + off + 2 <= len(fw)})
    return bytes(fw), starts


def cov_text(board: str, starts: list[int], base: int) -> str:
    lines = [f"# deepeel {board} coverage v1: bank offset flags hits @address ~context"]
    for off in starts:
        lines.append(f"{off >> 14:02x} {off & 0x3fff:04x} 21 1 @{base + off:08x} ~0")
    return "\n".join(lines) + "\n"


def summary(out: str) -> dict[str, str]:
    m = re.search(r"run_hash=([0-9a-f]+) steps=(\d+) native=(\d+) pc=([0-9a-f]+) fault=(\d+) bus_fault=(\d+)", out)
    assert m, out
    return {"run_hash": m.group(1), "steps": m.group(2), "pc": m.group(4),
            "fault": m.group(5), "bus_fault": m.group(6)}


def build_host(cli: Path, root: Path, board: str, fw: bytes, name: str, cov: str) -> Path:
    rom = root / f"{name}.bin"
    rom.write_bytes(fw)
    covp = root / f"{name}.cov"
    covp.write_text(cov)
    project = root / f"{name}_proj"
    build = root / f"{name}_build"
    run(cli, rom, "--system", board, "--target", "pc", "--output-prefix", "rnd",
        "-o", project, "--coverage", covp)
    run("cmake", "-G", "Ninja", "-S", project, "-B", build,
        "-DCMAKE_BUILD_TYPE=Release", "-DM0BOY_LTO=OFF")
    run("ninja", "-j1", "-C", build, "m0_native_pc")
    return build / "m0_native_pc"


def thin_cov(text: str, seed: int) -> str:
    rnd = random.Random(seed)
    lines = text.splitlines()
    kept = [lines[0]]
    for line in lines[1:]:
        if rnd.random() > 0.33:
            kept.append(line)
    return "\n".join(kept) + "\n"


def run_allow(*args: object) -> str:
    p = subprocess.run([str(a) for a in args], text=True, capture_output=True)
    return p.stdout + p.stderr


def fault_case(cli: Path, root: Path) -> None:
    # BX to an even address must fault on the same PC, cycles and RAM in both modes.
    words = [0x2000 | (0 << 8) | 0x10, 0x4700]   # MOVS r0, #0x10 ; BX r0
    fw = bytearray(8)
    struct.pack_into("<II", fw, 0, 0x10008000, 8 | 1)
    for w in words:
        fw += struct.pack("<H", w)
    fw += b"\x00\xbf" * 4
    cov = cov_text("pokitto", [8, 10], 0)
    exe = build_host(cli, root, "pokitto", bytes(fw), "pokitto_fault", cov)
    native = summary(run_allow(exe, "--steps", 8))
    oracle = summary(run_allow(exe, "--steps", 8, "--interp"))
    if native != oracle or native["fault"] != "1":
        raise SystemExit(f"fault case: native {native}, interpreter {oracle}")


def main() -> None:
    cli = Path(sys.argv[1]).resolve()
    root = Path(sys.argv[2] if len(sys.argv) > 2 else tempfile.mkdtemp(prefix="m0_random_"))
    seeds = int(sys.argv[3]) if len(sys.argv) > 3 else 4
    root.mkdir(parents=True, exist_ok=True)
    base = 0
    for seed in range(seeds):
        for board in ("pokitto",):
            fw, starts = firmware(seed, board)
            base = 0 if board == "pokitto" else 0x4000
            full = cov_text(board, starts, base)
            variants = (("full", full), ("thin", thin_cov(full, seed)))
            for tag, cov in variants:
                name = f"{board}_{seed}_{tag}"
                exe = build_host(cli, root, board, fw, name, cov)
                steps = 1800
                native = summary(run(exe, "--steps", steps))
                oracle = summary(run(exe, "--steps", steps, "--interp"))
                if native != oracle:
                    raise SystemExit(f"{name}: native {native}, interpreter {oracle}")
                if native["fault"] != "0":
                    raise SystemExit(f"{name}: unexpected fault {native}")
    fault_case(cli, root)
    print(f"m0plus random ok: {seeds} seeds x pokitto x full/thin + fault case")


if __name__ == "__main__":
    main()
