#!/usr/bin/env python3
"""Seeded random 6502 differential: generated NES code against the interpreter.

Builds synthetic NROM and (optionally) UxROM cartridges from a seeded random
program: ALU and addressing modes, calls, indirect jump tables, manipulated
return stack, bounded loops, code copied to RAM then modified, UxROM bank
switches and random interrupt deadlines injected by the CPU probe.  Both
full and thinned deepeel coverage profiles are exercised:

  * interpreter-only project gives the reference run and the full profile;
  * precise generated build matches the interpreter (including interrupts);
  * fast generated build matches the interpreter on the same program;
  * a thinned profile falls back to the interpreter for the omitted
    addresses, exports those misses through M0_COVERAGE, and regenerating
    with the merged profile leaves no miss.

A mismatch is reduced by removing program descriptors while the same
mismatch survives; the reduced descriptor list and seed are printed.  No
cartridge, coverage or corpus is stored in the tree: everything lives under
the --work directory (inside the build tree for CTest).

Usage: nes_diff.py M0RECOMP [--seed N] [--work DIR] [--target nrom|uxrom]
                     [--no-cov-return]
"""
from __future__ import annotations

import argparse
import os
import random
import re
import shutil
import struct
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from nes_probe import (ENV, build_project, compile_probe, cov_lines, parse_state,
                       probe_run, run, same_state)  # noqa: E402

CYCLES = 60000


# --------------------------------------------------------------------------
# A tiny 6502 encoder / assembler with local labels and fixups
# --------------------------------------------------------------------------

class Asm:
    def __init__(self, image: bytearray, offset: int, base: int):
        self.image = image
        self.offset = offset
        self.base = base
        self.pos = 0
        self.labels: dict[str, int] = {}
        self.fixups: list[tuple] = []

    @property
    def pc(self) -> int:
        return self.base + self.pos

    def raw(self, *data):
        at = self.offset + self.pos
        self.image[at:at + len(data)] = bytes(data)
        self.pos += len(data)
        return at

    def label(self, name):
        self.labels[name] = self.pc

    def abs16(self, op, target):
        at = self.raw(op, 0, 0)
        self.fixups.append(("abs16", at + 1, target))

    def abs8(self, op, target):
        at = self.raw(op, 0, 0)
        self.fixups.append(("abs16", at + 1, target))

    def rel(self, op, target):
        pc_after = self.pc + 2
        at = self.raw(op, 0)
        self.fixups.append(("rel8", at + 1, target, pc_after))

    def resolve(self):
        for f in self.fixups:
            if f[0] == "abs16":
                _, at, target = f
                v = self.labels[target] if isinstance(target, str) else target
                struct.pack_into("<H", self.image, at, v & 0xFFFF)
            else:
                _, at, target, pc_after = f
                v = self.labels[target] if isinstance(target, str) else target
                delta = v - pc_after
                if not -128 <= delta <= 127:
                    raise ValueError(f"branch out of range: {target} {delta}")
                self.image[at] = delta & 0xFF


# official opcode table: mnemonic -> mode -> opcode
OPS = {
    "adc": {"imm": 0x69, "zp": 0x65, "zpx": 0x75, "abs": 0x6D, "absx": 0x7D, "absy": 0x79, "izx": 0x61, "izy": 0x71},
    "and": {"imm": 0x29, "zp": 0x25, "zpx": 0x35, "abs": 0x2D, "absx": 0x3D, "absy": 0x39, "izx": 0x21, "izy": 0x31},
    "asl": {"acc": 0x0A, "zp": 0x06, "zpx": 0x16, "abs": 0x0E, "absx": 0x1E},
    "bit": {"zp": 0x24, "abs": 0x2C},
    "cmp": {"imm": 0xC9, "zp": 0xC5, "zpx": 0xD5, "abs": 0xCD, "absx": 0xDD, "absy": 0xD9, "izx": 0xC1, "izy": 0xD1},
    "cpx": {"imm": 0xE0, "zp": 0xE4, "abs": 0xEC},
    "cpy": {"imm": 0xC0, "zp": 0xC4, "abs": 0xCC},
    "dec": {"zp": 0xC6, "zpx": 0xD6, "abs": 0xCE, "absx": 0xDE},
    "eor": {"imm": 0x49, "zp": 0x45, "zpx": 0x55, "abs": 0x4D, "absx": 0x5D, "absy": 0x59, "izx": 0x41, "izy": 0x51},
    "inc": {"zp": 0xE6, "zpx": 0xF6, "abs": 0xEE, "absx": 0xFE},
    "lda": {"imm": 0xA9, "zp": 0xA5, "zpx": 0xB5, "abs": 0xAD, "absx": 0xBD, "absy": 0xB9, "izx": 0xA1, "izy": 0xB1},
    "ldx": {"imm": 0xA2, "zp": 0xA6, "zpy": 0xB6, "abs": 0xAE, "absy": 0xBE},
    "ldy": {"imm": 0xA0, "zp": 0xA4, "zpx": 0xB4, "abs": 0xAC, "absx": 0xBC},
    "lsr": {"acc": 0x4A, "zp": 0x46, "zpx": 0x56, "abs": 0x4E, "absx": 0x5E},
    "ora": {"imm": 0x09, "zp": 0x05, "zpx": 0x15, "abs": 0x0D, "absx": 0x1D, "absy": 0x19, "izx": 0x01, "izy": 0x11},
    "rol": {"acc": 0x2A, "zp": 0x26, "zpx": 0x36, "abs": 0x2E, "absx": 0x3E},
    "ror": {"acc": 0x6A, "zp": 0x66, "zpx": 0x76, "abs": 0x6E, "absx": 0x7E},
    "sbc": {"imm": 0xE9, "zp": 0xE5, "zpx": 0xF5, "abs": 0xED, "absx": 0xFD, "absy": 0xF9, "izx": 0xE1, "izy": 0xF1},
    "sta": {"zp": 0x85, "zpx": 0x95, "abs": 0x8D, "absx": 0x9D, "absy": 0x99, "izx": 0x81, "izy": 0x91},
    "stx": {"zp": 0x86, "zpy": 0x96, "abs": 0x8E},
    "sty": {"zp": 0x84, "zpx": 0x94, "abs": 0x8C},
    "jmp": {"abs": 0x4C, "ind": 0x6C}, "jsr": {"abs": 0x20},
}
IMPLIED = {
    "brk": 0x00, "php": 0x08, "clc": 0x18, "plp": 0x28, "sec": 0x38,
    "rti": 0x40, "pha": 0x48, "cli": 0x58, "rts": 0x60, "pla": 0x68,
    "sei": 0x78, "dey": 0x88, "txa": 0x8A, "tya": 0x98, "txs": 0x9A,
    "tay": 0xA8, "tax": 0xAA, "clv": 0xB8, "tsx": 0xBA, "iny": 0xC8,
    "dex": 0xCA, "cld": 0xD8, "inx": 0xE8, "nop": 0xEA, "sed": 0xF8,
}
BRANCH = {"bpl": 0x10, "bmi": 0x30, "bvc": 0x50, "bvs": 0x70,
          "bcc": 0x90, "bcs": 0xB0, "bne": 0xD0, "beq": 0xF0}

DATA_PAGE = 0x0200
ZP_PTR = 0xE0          # 8 initialized pointer slots (2 bytes each)
RAM_CODE = 0x0340      # copy-and-modify target
DATA_ROM = 0xE000      # 256-byte constant table in the fixed window
SUB_BASE = 0xF000      # fixed helper routines


def fixed_addresses(spec):
    prg_off = 0x4000 if spec["target"] == "nrom" else 0xC000
    return {
        "fixed": 0xC000,
        "prg_off": prg_off,
        "data": DATA_ROM,
        "sub": SUB_BASE,
        "data_file": prg_off + (DATA_ROM - 0xC000),
        "sub_file": prg_off + (SUB_BASE - 0xC000),
    }


def make_spec(target):
    return {"target": target, "prg_banks": 2 if target == "nrom" else 4}


def item_code_bytes(r, ident, force=None):
    """A plain instruction or short self-contained construct as raw bytes."""
    kind = force or r.choices(
        ["alu", "load", "store", "rmw", "flag", "stack", "branch", "loop",
         "izx", "ldy_izy", "call", "jump_ind", "stack_ret", "ram_code", "bank"],
        weights=[10, 9, 8, 5, 3, 3, 4, 4, 3, 4, 4, 2, 2, 2, 0 if ident[0] == "nrom" else 3],
    )[0]
    if kind == "bank" and ident[0] == "nrom":
        kind = "alu"
    op = ident[1]
    if kind == "alu":
        mnem = r.choice(["adc", "sbc", "and", "ora", "eor", "cmp"])
        return encode_random(r, op, mnem, ident[2], prefix="alu")
    if kind == "load":
        mnem = r.choice(["lda", "ldx", "ldy"])
        return encode_random(r, op, mnem, ident[2], prefix="load")
    if kind == "store":
        mnem = r.choice(["sta", "stx", "sty"])
        return encode_random(r, op, mnem, ident[2], prefix="store", store=True)
    if kind == "rmw":
        mnem = r.choice(["asl", "lsr", "rol", "ror", "inc", "dec"])
        return encode_random(r, op, mnem, ident[2], prefix="rmw")
    if kind == "flag":
        mnem = r.choice(["clc", "sec", "clv", "cld", "sed", "sei", "cli"])
        return bytes([IMPLIED[mnem]])
    if kind == "stack":
        # balanced stack pair; PLP restores a defined P pushed by PHP
        if r.randrange(2):
            return bytes([IMPLIED["php"], IMPLIED["plp"]])
        return bytes([IMPLIED["pha"], IMPLIED["plp"] if False else IMPLIED["pla"]])
    if kind == "branch":
        cond = r.choice(list(BRANCH))
        body = bytes(r.choice([IMPLIED["nop"], IMPLIED["inx"], IMPLIED["dex"],
                               IMPLIED["tax"], IMPLIED["txa"]]) for _ in range(r.randrange(1, 4)))
        return bytes([BRANCH[cond], len(body)]) + body
    if kind == "loop":
        body = bytes([IMPLIED["inx"], IMPLIED["txa"],
                      0x69, r.randrange(256)])
        count = r.randrange(2, 6)
        # LDY #count; loop: body; DEY; BNE loop
        back = -(3 + len(body))
        assert -128 <= back <= 127
        return bytes([OPS["ldy"]["imm"], count]) + body + bytes([IMPLIED["dey"], BRANCH["bne"], back & 0xFF])
    if kind == "izx":
        slot = r.randrange(8) * 2
        x = r.randrange(256)
        mnem = r.choice(["lda", "adc", "eor", "cmp", "sta"])
        mode = "izx"
        return bytes([OPS["ldx"]["imm"] if False else 0xA2, x,
                      OPS[mnem][mode], ZP_PTR + slot])
    if kind == "ldy_izy":
        y = r.randrange(256)
        slot = r.randrange(8) * 2
        mnem = r.choice(["lda", "adc", "eor", "cmp", "sta"])
        return bytes([OPS["ldy"]["imm"], y, OPS[mnem]["izy"], ZP_PTR + slot])
    if kind == "call":
        sub = r.randrange(3)
        return bytes([0x20, (SUB_BASE + sub * 16) & 0xFF, (SUB_BASE + sub * 16) >> 8])
    if kind == "jump_ind":
        return ("jump_ind", r.randrange(4))
    if kind == "stack_ret":
        return ("stack_ret", r.randrange(0x40), r.randrange(256))
    if kind == "ram_code":
        return ("ram_code", op & 0xFF, r.randrange(256), r.randrange(256), r.randrange(256),
                DATA_PAGE + r.randrange(0x300), DATA_PAGE + r.randrange(0x300))
    if kind == "bank":
        return ("bank", 1 + r.randrange(2), DATA_PAGE + r.randrange(0x300))
    return bytes([IMPLIED["nop"]])


def encode_random(r, op, mnem, operand_id, prefix="", store=False):
    modes = [m for m in OPS[mnem] if m not in ("acc", "ind")]
    if mnem in ("stx",):
        modes = [m for m in modes if m in ("zp", "zpy", "abs")]
    if mnem in ("sty",):
        modes = [m for m in modes if m in ("zp", "zpx", "abs")]
    # keep izx/izy in their dedicated descriptors so X/Y and pointer stay sane
    if mnem in ("sta", "lda", "adc", "sbc", "and", "ora", "eor", "cmp"):
        modes = [m for m in modes if m not in ("izx", "izy")]
    mode = r.choice(modes)
    if mode == "imm":
        return bytes([OPS[mnem][mode], r.randrange(256)])
    if mode == "acc":
        return bytes([OPS[mnem][mode]])
    if mode in ("zp", "zpx", "zpy"):
        operand = r.randrange(0x10, 0xE0)
        if store:
            operand = r.randrange(0x10, 0xE0)
        return bytes([OPS[mnem][mode], operand])
    if mode in ("abs",):
        base = DATA_PAGE + r.randrange(0x500 - 0x20)
        if r.randrange(5) == 0:
            base = DATA_ROM + r.randrange(0x100)
        return bytes([OPS[mnem][mode], base & 0xFF, base >> 8])
    if mode in ("absx", "absy"):
        # include page crossing bases frequently
        if r.randrange(3) == 0:
            base = DATA_PAGE + r.randrange(0x400, 0x500)
            base = (base & 0xFF00) | (0x100 - r.randrange(1, 0x20))
        else:
            base = DATA_PAGE + r.randrange(0x400)
        return bytes([OPS[mnem][mode], base & 0xFF, base >> 8])
    raise ValueError((mnem, mode))


def make_items(spec, seed, count=28):
    r = random.Random(seed * 100003 + (1 if spec["target"] == "nrom" else 2))
    required = ["alu", "load", "store", "rmw", "branch", "loop", "call",
                "jump_ind", "stack_ret", "ram_code", "izx", "ldy_izy"]
    if spec["target"] == "uxrom":
        required += ["bank", "bank"]
    if count < len(required):
        count = len(required)
    items = []
    bank_no = 0
    for i in range(count):
        ident = (spec["target"], i, r.randrange(1 << 30))
        force = required[i] if i < len(required) else None
        if force == "bank" and spec["target"] == "uxrom":
            bank_no += 1
            bank = 1 if bank_no == 1 else 2
            data = ("bank", bank, DATA_PAGE + r.randrange(0x300))
            kind = "bank"
        else:
            data = item_code_bytes(r, ident, force=force)
            kind = force or (data[0] if isinstance(data, tuple) else "raw")
        items.append({"id": i, "kind": kind, "data": data,
                      "seed": ident[2]})
    return items


def build_rom(spec, items, seed):
    target = spec["target"]
    prg_banks = spec["prg_banks"]
    data = bytearray([0xFF]) * (prg_banks * 0x4000)
    fas = fixed_addresses(spec)
    r = random.Random(seed * 31 + 7)
    for i in range(256):
        data[fas["data_file"] + i] = r.randrange(256)
    helper = {
        0: bytes([0xE6, 0xD0, 0xA5, 0xD1, 0x69, 0x03, 0x85, 0xD1, 0x60]),
        1: bytes([0xAD, 0x00, 0xE0, 0x49, 0x5A, 0x85, 0xD2, 0x60]),
        2: bytes([0x18, 0x65, 0xD0, 0x85, 0xD3, 0xE6, 0xD3, 0x60]),
    }
    for i, code in helper.items():
        off = fas["sub_file"] + i * 16
        data[off:off + len(code)] = code
    if target == "uxrom":
        for bank in (1, 2):
            base = bank * 0x4000
            dst = 0x05F8 + bank
            code = bytes([0xAD, 0x00, 0x81, 0x4D, dst & 0xFF, dst >> 8,
                          0x8D, dst & 0xFF, dst >> 8, 0xEE, 0xF4, 0x05, 0x60])
            data[base:base + len(code)] = code
            data[base + 0x100] = 0x30 + bank * 0x11
    image = data
    a = Asm(image, fas["prg_off"], fas["fixed"])
    a.label("reset")
    a.raw(IMPLIED["sei"], IMPLIED["cld"])
    a.raw(OPS["ldx"]["imm"], 0xFF, IMPLIED["txs"])
    init_rng = random.Random(seed * 131 + 3)
    for _ in range(12):
        addr = DATA_PAGE + init_rng.randrange(0x280)
        a.raw(OPS["lda"]["imm"], init_rng.randrange(256))
        a.raw(OPS["sta"]["abs"], addr & 0xFF, addr >> 8)
    for slot in range(8):
        ptr = 0x0300 + slot * 0x20
        a.raw(OPS["lda"]["imm"], ptr & 0xFF)
        a.raw(OPS["sta"]["zp"], ZP_PTR + slot * 2)
        a.raw(OPS["lda"]["imm"], ptr >> 8)
        a.raw(OPS["sta"]["zp"], ZP_PTR + slot * 2 + 1)
    for at in (0xD0, 0xD1, 0xD2, 0xD3, 0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF8, 0xF9, 0xFA, 0xFB):
        a.raw(OPS["ldx"]["imm"], 0)
        a.raw(OPS["stx"]["abs"], at, 0)
    for at in (0x05F0, 0x05F1, 0x05F2, 0x05F4, 0x05F9, 0x05FA):
        a.raw(OPS["stx"]["abs"], at & 0xFF, at >> 8)
    a.raw(IMPLIED["cli"])
    extra_fixups = []
    for item in items:
        d = item["data"]
        iid = item["id"]
        if isinstance(d, bytes):
            a.raw(*d)
            continue
        tag = d[0]
        if tag == "jump_ind":
            target_lbl = f"jtarget_{iid}"
            a.raw(OPS["lda"]["imm"], 0)
            low_at = a.offset + a.pos - 1
            a.raw(OPS["sta"]["zp"], 0xF8)
            a.raw(OPS["lda"]["imm"], 0)
            high_at = a.offset + a.pos - 1
            a.raw(OPS["sta"]["zp"], 0xF9)
            a.raw(OPS["jmp"]["ind"], 0xF8, 0x00)
            a.raw(OPS["inc"]["abs"], 0xFE, 0x04)
            if d[1] & 1:
                a.raw(IMPLIED["inx"])
            a.label(target_lbl)
            a.raw(OPS["inc"]["abs"], 0xFD, 0x04)
            extra_fixups += [("imm_lo", low_at, target_lbl), ("imm_hi", high_at, target_lbl)]
            continue
        if tag == "stack_ret":
            imm, extra = d[1], d[2]
            sub = f"ssub_{iid}"
            done = f"sdone_{iid}"
            a.abs16(OPS["jsr"]["abs"], sub)
            a.raw(IMPLIED["brk"], IMPLIED["nop"])
            a.abs16(OPS["jmp"]["abs"], done)
            a.label(sub)
            a.raw(IMPLIED["tsx"])
            a.raw(OPS["lda"]["imm"], 0)
            lo_at = a.offset + a.pos - 1
            a.raw(OPS["sta"]["absx"], 0x01, 0x01)
            a.raw(OPS["lda"]["imm"], 0)
            hi_at = a.offset + a.pos - 1
            a.raw(OPS["sta"]["absx"], 0x02, 0x01)
            a.raw(IMPLIED["rts"])
            a.label(done)
            a.raw(OPS["inc"]["abs"], 0xFD, 0x04)
            extra_fixups += [("dec_lo", lo_at, done), ("dec_hi", hi_at, done)]
            continue
        if tag == "ram_code":
            _, imm1, imm2, imm3, eff, slot, dest = d[:7]
            routine = bytes([OPS["lda"]["imm"], imm1 & 0xFF, IMPLIED["clc"],
                             OPS["adc"]["imm"], imm2 & 0xFF,
                             OPS["sta"]["abs"], dest & 0xFF, dest >> 8, IMPLIED["rts"]])
            for k, b in enumerate(routine):
                a.raw(OPS["lda"]["imm"], b)
                a.raw(OPS["sta"]["abs"], (RAM_CODE + k) & 0xFF, (RAM_CODE + k) >> 8)
            a.raw(OPS["jsr"]["abs"], RAM_CODE & 0xFF, RAM_CODE >> 8)
            a.raw(OPS["lda"]["imm"], imm3 & 0xFF)
            a.raw(OPS["sta"]["abs"], (RAM_CODE + 1) & 0xFF, (RAM_CODE + 1) >> 8)
            a.raw(OPS["jsr"]["abs"], RAM_CODE & 0xFF, RAM_CODE >> 8)
            a.raw(OPS["inc"]["abs"], 0xFC, 0x04)
            continue
        if tag == "bank":
            _, bank, dest = d[:3]
            a.raw(OPS["lda"]["imm"], bank)
            a.raw(OPS["sta"]["abs"], 0x00, 0x80)
            a.raw(OPS["jsr"]["abs"], 0x00, 0x80)
            a.raw(OPS["inc"]["abs"], 0xFB, 0x04)
            continue
    a.raw(IMPLIED["cli"])
    a.label("idle")
    a.abs16(OPS["jmp"]["abs"], "idle")
    a.label("nmi")
    a.raw(IMPLIED["pha"])
    a.raw(OPS["inc"]["abs"], 0xF6, 0x07)
    a.raw(IMPLIED["pla"], IMPLIED["rti"])
    a.label("irq")
    a.raw(IMPLIED["pha"])
    a.raw(OPS["inc"]["abs"], 0xF7, 0x07)
    a.raw(IMPLIED["pla"], IMPLIED["rti"])
    a.resolve()
    for f in extra_fixups:
        kind, at, lbl = f
        v = a.labels[lbl] + (-1 if kind in ("dec_lo", "dec_hi") else 0)
        data[at] = (v & 0xFF) if kind in ("imm_lo", "dec_lo") else ((v >> 8) & 0xFF)
    def vec(addr, lbl):
        at = fas["prg_off"] + (addr - 0xC000)
        struct.pack_into("<H", data, at, a.labels[lbl])
    vec(0xFFFA, "nmi")
    vec(0xFFFC, "reset")
    vec(0xFFFE, "irq")
    # CHR-ROM (8 KiB zero) so the generator accepts a plain NROM/UxROM image
    header = bytes([0x4E, 0x45, 0x53, 0x1A, prg_banks, 1,
                    (0 if target == "nrom" else 2) << 4, 0] + [0] * 8)
    return header + bytes(data) + bytes(8192)


# --------------------------------------------------------------------------
# One differential case
# --------------------------------------------------------------------------

class Mismatch(Exception):
    def __init__(self, tag, detail):
        super().__init__(detail)
        self.tag = tag
        self.detail = detail


def run_mode(cli, spec, rom: Path, work: Path, mode: str, seed, cov_return=True):
    """Build the projects for one case and compare each build to the
    interpreter.  mode is 'precise' or 'fast' (which failure to expose)."""
    work.mkdir(parents=True, exist_ok=True)
    # interpreter-only project: reference + full coverage
    src_i, _ = build_project(cli, rom, work / "interp", (), ("--nes-interp",))
    exe_i = compile_probe(src_i, work / "probe_interp", native=False)
    full = work / "full.cov"
    args = ["--slice", "32", "--irq-seed", str(seed)]
    out_i = probe_run(exe_i, CYCLES, "--coverage", full, *args)
    si = parse_state(out_i)
    entries = cov_lines(full)
    if not entries:
        raise Mismatch("coverage", "interpreter produced no coverage")
    if si["nmi"] == 0 or si["irq"] == 0:
        raise Mismatch("coverage", f"interrupt handlers not both exercised: nmi={si['nmi']} irq={si['irq']}")
    if spec["target"] == "uxrom":
        bank_ids = {line.split()[0] for line in entries}
        if not {"01", "02"} <= bank_ids:
            raise Mismatch("coverage", f"UxROM bank contexts not both played: {sorted(bank_ids)}")

    # full precise and fast builds from the complete profile
    exes = {}
    for tag, extra in (("precise", ("--meta-precise",)), ("fast", ())):
        src, report = build_project(cli, rom, work / f"{tag}_full",
                                    (full,), extra)
        m = re.search(r"instructions:\s+(\d+) compiled", report)
        if not m or int(m.group(1)) == 0:
            raise Mismatch(tag, f"nothing compiled from the full profile\n{report}")
        exe = compile_probe(src, work / f"probe_{tag}_full", native=True)
        out_n = probe_run(exe, CYCLES, *args)
        sn = parse_state(out_n)
        if not same_state(sn, si):
            raise Mismatch(tag, f"{tag} native != interpreter\n{out_n}\n{out_i}")
        if sn["calls"] == 0:
            raise Mismatch(tag, f"{tag} never entered generated code\n{out_n}")
        if tag == "precise" and sn["cycles"] != si["cycles"]:
            raise Mismatch(tag, f"precise cycles {sn['cycles']} != {si['cycles']}\n{out_n}\n{out_i}")
        # the same binary with --interp must equal the interpreter-only run
        out_ref = probe_run(exe, CYCLES, "--interp", *args)
        if not same_state(parse_state(out_ref), si):
            raise Mismatch(tag, f"{tag} --interp != interpreter-only\n{out_ref}\n{out_i}")
        exes[tag] = (exe, sn)

    if not cov_return:
        return si, entries

    # thinned profile: only a random subset of addresses is compiled; misses
    # it falls back to must be exported and merge back into a complete build
    thin = work / "thin.cov"
    rnd = random.Random(seed * 7 + 3)
    kept = []
    for line in entries:
        if rnd.random() < 0.62:
            kept.append(line)
    thin.write_text("# deepeel nes coverage v1: bank offset flags hits @address ~context\n"
                    + "\n".join(kept) + "\n")
    # thin build: precise so the missing-address report is not masked by latency
    src_t, report_t = build_project(cli, rom, work / "thin",
                                    (thin,), ("--meta-precise",))
    exe_t = compile_probe(src_t, work / "probe_thin", native=True)
    miss1 = work / "miss1.cov"
    env = {"M0_COVERAGE": str(miss1)}
    out_t = run(exe_t, CYCLES, *args, env=env)
    st = parse_state(out_t)
    if not same_state(st, si):
        raise Mismatch("thin", f"thin native != interpreter\n{out_t}\n{out_i}")
    # thin --interp is also the reference
    out_ti = probe_run(exe_t, CYCLES, "--interp", *args)
    if not same_state(parse_state(out_ti), si):
        raise Mismatch("thin", f"thin --interp != reference\n{out_ti}\n{out_i}")
    miss1_lines = cov_lines(miss1)
    if not miss1_lines:
        raise Mismatch("thin", "thinned build reported no missing address")
    merged = work / "merged.cov"
    merged.write_text(thin.read_text() + "\n".join(miss1_lines) + "\n")
    src_r, report_r = build_project(cli, rom, work / "regen",
                                    (merged,), ("--meta-precise",))
    exe_r = compile_probe(src_r, work / "probe_regen", native=True)
    miss2 = work / "miss2.cov"
    out_r = run(exe_r, CYCLES, *args, env={"M0_COVERAGE": str(miss2)})
    sr = parse_state(out_r)
    if not same_state(sr, si):
        raise Mismatch("regen", f"regenerated native != interpreter\n{out_r}\n{out_i}")
    left = cov_lines(miss2)
    if left:
        raise Mismatch("regen", f"{len(left)} misses remain after regeneration: {left[:4]}")
    return si, entries, len(miss1_lines), len(left)


# --------------------------------------------------------------------------
# Failure reduction
# --------------------------------------------------------------------------

def reduce_case(cli, spec, seed, items, work, mode, limit=80):
    """Greedily drop descriptors while the same mismatch (native != interp)
    survives, down to a 1-minimal list.  Each trial is a full generated
    project; the limit bounds a pathological case and is reported."""
    trials = 0

    def still_fails(candidate):
        nonlocal trials
        if trials >= limit:
            return False
        trials += 1
        trial_work = work / f"reduce_{trials}"
        if trial_work.exists():
            shutil.rmtree(trial_work)
        trial_work.mkdir(parents=True)
        rom = trial_work / "reduced.nes"
        rom.write_bytes(build_rom(spec, candidate, seed))
        try:
            run_mode(cli, spec, rom, trial_work, mode, seed, cov_return=False)
            return False
        except Mismatch as e:
            return mode in e.tag or e.tag in ("precise", "fast")

    current = list(items)
    if not still_fails(current):
        return current, trials
    # ddmin without complements: remove chunks of decreasing size
    chunk = max(1, len(current) // 2)
    while chunk >= 1:
        i = 0
        changed = False
        while i < len(current):
            candidate = current[:i] + current[i + chunk:]
            if candidate and still_fails(candidate):
                current = candidate
                changed = True
            else:
                i += chunk
        if not changed:
            chunk //= 2
        else:
            chunk = min(chunk, max(1, len(current) // 2))
    return current, trials


# --------------------------------------------------------------------------
# Main
# --------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cli")
    ap.add_argument("--target", choices=("nrom", "uxrom"), default="nrom")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--work")
    ap.add_argument("--no-cov-return", action="store_true")
    ap.add_argument("--count", type=int, default=28)
    a = ap.parse_args()
    cli = Path(a.cli).resolve()
    if a.work is None:
        root = os.environ.get("TMPDIR") or None
        work = Path(os.environ.get("TMPDIR", "/tmp")) / f"nes_diff_{a.target}_{a.seed}_{os.getpid()}"
    else:
        work = Path(a.work)
    spec = make_spec(a.target)
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    items = make_items(spec, a.seed, a.count)
    rom = work / "prog.nes"
    rom.write_bytes(build_rom(spec, items, a.seed))
    try:
        result = run_mode(cli, spec, rom, work, "precise", a.seed,
                          cov_return=not a.no_cov_return)
        if a.no_cov_return:
            si, entries = result
            extra = f"coverage entries {len(entries)}"
        else:
            si, entries, n1, n2 = result
            extra = f"coverage entries {len(entries)}, thin misses {n1}, remaining {n2}"
        print(f"nes_diff {a.target} seed {a.seed}: ok pc=${si['pc']:04x} "
              f"cycles={si['cycles']} state={si['state_hash']:08x}; {extra}")
        return 0
    except Mismatch as first:
        print(f"nes_diff {a.target} seed {a.seed}: MISMATCH {first.tag}: {first.detail}",
              file=sys.stderr)
        mode = "fast" if first.tag == "fast" else "precise"
        reduced, trials = reduce_case(cli, spec, a.seed, items, work, mode)
        ids = [it["id"] for it in reduced]
        print(f"reduced to {len(reduced)} of {len(items)} descriptors "
              f"(ids {ids}, {trials} trials):", file=sys.stderr)
        for it in reduced:
            print(f"  id={it['id']} kind={it['kind']} data={it['data']}", file=sys.stderr)
        (work / "reduced.nes").write_bytes(build_rom(spec, reduced, a.seed))
        return 1


if __name__ == "__main__":
    sys.exit(main())
