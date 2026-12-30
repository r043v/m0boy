#!/usr/bin/env python3
"""Shared differential check of recompiled Z80 code against the interpreter.

Synthetic cartridges only: a seeded random Z80 program (ALU and loads/stores,
CALL/RET, indirect jumps, CB/ED/DD/FD forms, bank switches where the mapper
exists, code copied to RAM, hardware interrupts) is built for each Z80 target.
The generated host runs it natively (full and thinned coverage, precise and
fast where the target has them) and with --interp; the state fingerprints must
match.  A thinned build reports its interpreted instructions in deepeel's
coverage v1 (M0_COVERAGE); after regenerating with those misses the target CPU
must report no remaining miss.

Usage:
  z80_diff.py M0RECOMP TARGET [--seed N] [--work DIR] [--no-cov-return]

Targets: sg1000, sms, gg, msx, neogeo, megadrive, ngp.
"""
from __future__ import annotations

import argparse
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zipfile
from pathlib import Path

ENV = dict(os.environ, SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="dummy",
           CMAKE_BUILD_PARALLEL_LEVEL="1")
ENV.pop("DISPLAY", None)
ENV.pop("WAYLAND_DISPLAY", None)
ENV.pop("M0_COVERAGE", None)


def run(*args, env=None, timeout=1800):
    e = dict(ENV)
    if env:
        e.update(env)
    p = subprocess.run([str(a) for a in args], env=e, text=True,
                       capture_output=True, timeout=timeout)
    if p.returncode:
        raise RuntimeError(" ".join(map(str, args)) + "\n" + p.stdout + p.stderr)
    return p.stdout + p.stderr


def wait_compilers():
    """Wait while two or more cc1/cc1plus processes run (M0BOY_NO_WAIT_CC=1 disables)."""
    if os.environ.get("M0BOY_NO_WAIT_CC") or not shutil.which("pgrep"):
        return
    while True:
        p = subprocess.run("pgrep -x cc1plus; pgrep -x cc1", shell=True,
                           text=True, capture_output=True)
        if len([x for x in p.stdout.splitlines() if x.strip()]) < 2:
            return
        time.sleep(5)


def host_name(cmake_file: Path) -> str:
    return re.search(r"add_executable\((\S+)", cmake_file.read_text()).group(1)


def build_project(cli, system, target, rom, out: Path, coverages=(), extra=()):
    out = Path(out)
    if out.exists():
        shutil.rmtree(out)
    args = [cli, rom, "--system", system, "--target", target,
            "--output-prefix", "rnd", "-o", out]
    for cov in coverages:
        args += ["--coverage", cov]
    args += list(extra)
    report = run(*args)
    if (out / "host" / "CMakeLists.txt").is_file():
        source = out / "host"
    elif (out / "CMakeLists.txt").is_file():
        source = out
    else:
        raise RuntimeError(f"{system}: no CMake project generated:\n{report}")
    build = out / "build"
    run("cmake", "-G", "Ninja", "-S", source, "-B", build,
        "-DCMAKE_BUILD_TYPE=Release", "-DM0BOY_LTO=OFF")
    wait_compilers()
    run("cmake", "--build", build, "--parallel", "1")
    name = host_name(source / "CMakeLists.txt")
    exe = build / name
    if not exe.is_file():
        raise RuntimeError(f"{system}: {exe} missing")
    return exe, report, source


# --------------------------------------------------------------------------
# Z80 code builder
# --------------------------------------------------------------------------

class Code:
    """One Z80 code region in an image (ROM or RAM), with label fixups."""

    def __init__(self, image: bytearray, offset: int, pc: int):
        self.image = image
        self.offset = offset
        self.base = pc
        self.pos = 0
        self.starts = []      # (pc, image offset, bytes)
        self.labels = {}
        self.fixups = []

    @property
    def pc(self) -> int:
        return (self.base + self.pos) & 0xffff

    def emit(self, *parts, record=True):
        data = bytearray()
        for p in parts:
            if isinstance(p, int):
                data.append(p & 0xff)
            else:
                data.extend(p)
        at = self.offset + self.pos
        pc = self.pc
        if record:
            self.starts.append((pc, at, bytes(data)))
        if at + len(data) > len(self.image):
            raise ValueError("code overflow")
        self.image[at:at + len(data)] = data
        self.pos += len(data)
        return pc

    def label(self, name: str):
        self.labels[name] = self.pc

    def here(self) -> int:
        return self.pc

    def _abs(self, op: int, name: str):
        self.emit(op, 0, 0)
        self.fixups.append(("abs16", self.offset + self.pos - 2, name))

    def _rel(self, op: int, name: str):
        pc_after = (self.pc + 2) & 0xffff
        self.emit(op, 0)
        self.fixups.append(("rel8", self.offset + self.pos - 1, name, pc_after))

    def jp(self, name: str, cc: int | None = None):
        self._abs(0xC3 if cc is None else (0xC2 | (cc << 3)), name)

    def call(self, name: str, cc: int | None = None):
        self._abs(0xCD if cc is None else (0xC4 | (cc << 3)), name)

    def jr(self, name: str, cc: int | None = None):
        self._rel(0x18 if cc is None else (0x20 | (cc << 3)), name)

    def djnz(self, name: str):
        self._rel(0x10, name)

    def resolve(self):
        for f in self.fixups:
            kind, at, name, *rest = f
            target = self.labels[name]
            if kind == "abs16":
                self.image[at:at + 2] = struct.pack("<H", target & 0xffff)
            else:
                delta = target - rest[0]
                if not -128 <= delta <= 127:
                    raise ValueError(f"relative branch out of range: {name} {delta}")
                self.image[at] = delta & 0xff


def imm16(n: int) -> bytes:
    return bytes((n & 0xff, (n >> 8) & 0xff))


# --------------------------------------------------------------------------
# Random program
# --------------------------------------------------------------------------

SPECS = {
    # 1 KiB of RAM, mirrored: the data stays below the stack
    "sg1000": dict(system="sg1000", target="desktop", kind="sega",
                   image_size=0x4000, main_off=0x100, main_pc=0x100, vectors=True,
                   data_lo=0xC100, data_hi=0xC2C0, stack=0xC400, irq_counter=0xC0F0,
                   banked=False, frames=3, vdp_port=0xBF, isr_off=0x38, isr_pc=0x38,
                   ram_src_off=0x3E00, ram_src_pc=0x3E00, ram_dest=0xC080),
    "sms": dict(system="sms", target="desktop", kind="sega",
                image_size=0xC000, main_off=0x100, main_pc=0x100, vectors=True,
                data_lo=0xC100, data_hi=0xCE60, stack=0xDF00, irq_counter=0xC0F0,
                banked=True, frames=3, vdp_port=0xBF, isr_off=0x38, isr_pc=0x38,
                ram_src_off=0x3E00, ram_src_pc=0x3E00, ram_dest=0xC080),
    "gg": dict(system="gg", target="desktop", kind="sega",
               image_size=0xC000, main_off=0x100, main_pc=0x100, vectors=True,
               data_lo=0xC100, data_hi=0xCE60, stack=0xDF00, irq_counter=0xC0F0,
               banked=True, frames=3, vdp_port=0xBF, isr_off=0x38, isr_pc=0x38,
               ram_src_off=0x3E00, ram_src_pc=0x3E00, ram_dest=0xC080),
    "msx": dict(system="msx", target="desktop", kind="msx",
                image_size=0x4000, main_off=0x10, main_pc=0x4010, vectors=False,
                data_lo=0xC100, data_hi=0xCE60, stack=0xDF00, irq_counter=0xC0F0,
                banked=False, frames=3, vdp_port=0x99, isr_off=0x3F00, isr_pc=0x7F00,
                ram_src_off=0x3E00, ram_src_pc=0x7E00, ram_dest=0xC080),
    "neogeo": dict(system="neogeo", target="desktop", kind="neogeo",
                   image_size=0x8000, main_off=0x100, main_pc=0x100, vectors=True,
                   data_lo=0xF800, data_hi=0xFE60, stack=0xFF80, irq_counter=0xFB00,
                   banked=False, frames=2, vdp_port=None, isr_off=0x38, isr_pc=0x38,
                   ram_src_off=0x3E00, ram_src_pc=0x3E00, ram_dest=0xFF00),
    "megadrive": dict(system="megadrive", target="pc", kind="md",
                      image_size=0x2000, main_off=0x100, main_pc=0x100, vectors=True,
                      data_lo=0x1000, data_hi=0x1E60, stack=0x1F80, irq_counter=0x1EE0,
                      banked=False, frames=4, vdp_port=None, isr_off=0x38, isr_pc=0x38,
                      ram_src_off=0x0D80, ram_src_pc=0x0D80, ram_dest=0x0E80),
    "ngp": dict(system="ngp", target="desktop", kind="ngp",
                image_size=0x1000, main_off=0x100, main_pc=0x100, vectors=True,
                data_lo=0x0800, data_hi=0x0E60, stack=0x0F80, irq_counter=0x0E80,
                banked=False, frames=4, vdp_port=None, isr_off=0x38, isr_pc=0x38,
                ram_src_off=0x0600, ram_src_pc=0x0600, ram_dest=0x0680),
}


class Program:
    def __init__(self, target: str, seed: int, strict: bool = False,
                 features=None):
        self.target = target
        self.spec = dict(SPECS[target])
        self.seed = seed
        self.strict = strict
        self.features = set(features if features is not None else (
            {"bank", "ram_copy", "io", "irq", "ram_src"}))
        if target in ("sg1000", "msx"):
            self.features.discard("bank")
        if strict and target in ("megadrive", "ngp", "neogeo"):
            self.features.discard("io")
            self.features.discard("irq")
        if "ram_src" in self.features and "ram_copy" not in self.features:
            self.features.discard("ram_src")
        self.rnd = random.Random(seed * 1009 + sum(map(ord, target)))
        fill = 0x00 if self.spec["kind"] in ("md", "ngp") else 0xFF
        self.image = bytearray([fill]) * self.spec["image_size"]
        self.main = Code(self.image, self.spec["main_off"], self.spec["main_pc"])
        self.extra_codes = []
        self.ram_copy = None
        self.ram_copy_starts = []
        self.label_no = 0
        self.bank_turn = 0

    # ---- helpers ---------------------------------------------------------
    def data_addr(self, align=True) -> int:
        s = self.spec
        a = self.rnd.randrange(s["data_lo"], s["data_hi"])
        return a & ~1 if align else a

    def ptr(self, reg: str):
        c = self.main
        a = self.data_addr()
        if reg == "hl": c.emit(0x21, *imm16(a))
        elif reg == "de": c.emit(0x11, *imm16(a))
        elif reg == "bc": c.emit(0x01, *imm16(a))
        elif reg == "ix": c.emit(0xDD, 0x21, *imm16(a))
        elif reg == "iy": c.emit(0xFD, 0x21, *imm16(a))

    def fresh(self, prefix: str) -> str:
        self.label_no += 1
        return f"{prefix}{self.label_no}"

    # ---- one random instruction -----------------------------------------
    def random_ins(self):
        r, c = self.rnd, self.main
        k = r.randrange(34)
        if k == 0:                                    # LD r,n
            reg = r.randrange(8)
            if reg == 6: self.ptr("hl")
            c.emit(0x06 | (reg << 3), r.randrange(256))
        elif k == 1:                                  # LD r,r'
            a, b = r.randrange(8), r.randrange(8)
            if a == 6 and b == 6: b = 7
            if a == 6 or b == 6: self.ptr("hl")
            c.emit(0x40 | (a << 3) | b)
        elif k == 2:                                  # ALU A,r
            reg = r.randrange(8)
            if reg == 6: self.ptr("hl")
            c.emit(0x80 | (r.randrange(8) << 3) | reg)
        elif k == 3:                                  # ALU A,n
            c.emit(0xC6 | (r.randrange(8) << 3), r.randrange(256))
        elif k == 4:                                  # INC/DEC r
            reg = r.randrange(8)
            if reg == 6: self.ptr("hl")
            c.emit(r.choice((0x04, 0x05)) | (reg << 3))
        elif k == 5:                                  # LD rr,nn
            rr = r.randrange(3)
            c.emit(0x01 + 16 * rr, *imm16(r.randrange(65536)))
        elif k == 6:                                  # INC/DEC rr
            rr = r.randrange(3)
            c.emit(r.choice((0x03, 0x0B)) + 16 * rr)
        elif k == 7:                                  # ADD HL,rr
            c.emit(0x09 + 16 * r.randrange(4))
        elif k == 8:                                  # rot/DAA/CPL/SCF/CCF
            c.emit(r.choice((0x07, 0x0F, 0x17, 0x1F, 0x27, 0x2F, 0x37, 0x3F)))
        elif k == 9:                                  # direct (nn) A
            nn = self.data_addr()
            c.emit(r.choice((0x32, 0x3A)), *imm16(nn))
        elif k == 10:                                 # direct (nn) HL
            nn = self.data_addr()
            c.emit(r.choice((0x22, 0x2A)), *imm16(nn))
        elif k == 11:                                 # (BC)/(DE)/(HL) access
            which = r.randrange(3)
            if which == 0:
                self.ptr("bc"); c.emit(r.choice((0x02, 0x0A)))
            elif which == 1:
                self.ptr("de"); c.emit(r.choice((0x12, 0x1A)))
            else:
                self.ptr("hl")
                reg = r.randrange(7)
                c.emit(r.choice((0x70 | reg, 0x46 | (reg << 3))))
        elif k == 12:                                 # PUSH/POP pair
            c.emit(0xC5 + 16 * r.randrange(4))
            c.emit(0xC1 + 16 * r.randrange(4))
        elif k == 13:                                 # exchanges (SP untouched)
            c.emit(r.choice((0xEB, 0x08, 0xD9)))
        elif k == 14:                                 # CB operation
            reg = r.randrange(8)
            if reg == 6: self.ptr("hl")
            if r.randrange(2):
                c.emit(0xCB, (r.randrange(8) << 3) | reg)
            else:
                c.emit(0xCB, r.choice((0x40, 0x80, 0xC0)) | (r.randrange(8) << 3) | reg)
        elif k == 15:                                 # ED arithmetic/exchange/16-bit
            choice = r.randrange(8)
            if choice == 0:
                c.emit(0xED, 0x44)
            elif choice == 1:
                c.emit(0xED, (0x4A if r.randrange(2) else 0x42) | 16 * r.randrange(4))
            elif choice == 2:
                c.emit(0xED, 0x4F if r.randrange(2) else 0x47)
            elif choice == 3:
                if self.spec["kind"] in ("sega", "msx"):
                    c.emit(0x00)                      # LD A,I/R timing tied to IRQ
                else:
                    c.emit(0xED, r.choice((0x57, 0x5F)))
            elif choice == 4:
                self.ptr("hl"); c.emit(0xED, r.choice((0x67, 0x6F)))
            elif choice == 5:
                nn = self.data_addr()
                c.emit(0xED, r.choice((0x43, 0x53, 0x63, 0x73)), *imm16(nn))
            else:
                nn = self.data_addr()
                c.emit(0xED, r.choice((0x4B, 0x5B, 0x6B)), *imm16(nn))
        elif k == 16:                                 # ED block operations
            choice = r.randrange(4)
            if choice == 0:
                self.ptr("hl"); self.ptr("de")
                c.emit(0x01, 0x02, 0x00)
                c.emit(0xED, 0xA0 if r.randrange(2) else 0xA8)
            elif choice == 1:
                self.ptr("hl"); self.ptr("de")
                c.emit(0x01, 0x02, 0x00)
                c.emit(0xED, 0xB0 if r.randrange(2) else 0xB8)
            elif choice == 2:
                self.ptr("hl"); c.emit(0x01, 0x02, 0x00)
                c.emit(0xED, 0xA1 if r.randrange(2) else 0xA9)
            else:
                self.ptr("hl"); c.emit(0x01, 0x03, 0x00)
                c.emit(0xED, 0xB1 if r.randrange(2) else 0xB9)
        elif k == 17:                                 # IX/IY indexed forms
            pre = r.choice((0xDD, 0xFD))
            self.ptr("ix" if pre == 0xDD else "iy")
            d = r.randrange(256)
            form = r.randrange(7)
            if form == 0: c.emit(pre, 0x36, d, r.randrange(256))
            elif form == 1: c.emit(pre, 0x70 | r.randrange(8), d)
            elif form == 2: c.emit(pre, 0x46 | (r.randrange(8) << 3), d)
            elif form == 3: c.emit(pre, r.choice((0x34, 0x35)), d)
            elif form == 4: c.emit(pre, 0x86 | (r.randrange(8) << 3), d)
            elif form == 5:
                c.emit(pre, 0xE5); c.emit(pre, 0xE1)
            else:
                c.emit(pre, 0x09 + 16 * r.randrange(4))
        elif k == 18:                                 # DDCB/FDCB
            pre = r.choice((0xDD, 0xFD))
            self.ptr("ix" if pre == 0xDD else "iy")
            d = r.randrange(256)
            x = r.randrange(4)
            if x == 1: op = 0x46 | (r.randrange(8) << 3)
            elif x == 2: op = 0x80 | (r.randrange(8) << 3)
            elif x == 3: op = 0xC0 | (r.randrange(8) << 3)
            else: op = (r.randrange(8) << 3) | 6
            c.emit(pre, 0xCB, d, op)
        elif k == 19:                                 # IX/IY loads/stores
            pre = r.choice((0xDD, 0xFD))
            choice = r.randrange(3)
            if choice == 0:
                c.emit(pre, 0x21, *imm16(self.data_addr()))
            elif choice == 1:
                nn = self.data_addr()
                c.emit(pre, 0x22 if r.randrange(2) else 0x2A, *imm16(nn))
            else:
                c.emit(0x00)
        elif k == 20:                                 # IM modes
            c.emit(0xED, r.choice((0x46, 0x56, 0x5E)))
        elif k == 21:                                 # I/O
            if "io" in self.features and not self.strict:
                if self.spec["kind"] in ("sega",):
                    port = r.choice((0xBE, 0xBF, 0x7E, 0x7F))
                elif self.spec["kind"] == "msx":
                    port = r.choice((0x98, 0x99, 0xA0, 0xA1))
                else:
                    port = r.choice((0x00, 0x04, 0x05, 0x08, 0x0C, 0x10))
                if r.randrange(3) == 0:
                    c.emit(0xDB, port)
                elif self.spec["kind"] in ("sega", "msx"):
                    c.emit(0xD3, port)
                elif r.randrange(2):
                    c.emit(0xED, 0x41 | (r.randrange(8) << 3))  # OUT (C),r
                else:
                    c.emit(0xED, 0x40 | (r.randrange(8) << 3))  # IN r,(C)
            else:
                c.emit(0x00)
        elif k == 22:                                 # ADD IX/IY,SP
            pre = r.choice((0xDD, 0xFD))
            c.emit(pre, 0x39)
        elif k == 23:                                 # IXH/IXL undocumented
            pre = r.choice((0xDD, 0xFD))
            op = r.choice((0x26, 0x2E, 0x24, 0x25))
            if op in (0x26, 0x2E):
                c.emit(pre, op, r.randrange(256))
            else:
                c.emit(pre, op)
        elif k == 24:                                 # DJNZ 3-iteration loop
            c.emit(0x06, 3)
            name = self.fresh("d")
            c.label(name)
            c.emit(r.choice((0x3C, 0x2F, 0x37, 0x3F, 0x07, 0x0F)))
            c.djnz(name)
        elif k == 25:                                 # CB SLL
            reg = r.randrange(8)
            if reg == 6: self.ptr("hl")
            c.emit(0xCB, 0x30 | reg)
        elif k == 26:                                 # ED OUTI/INI
            if "io" in self.features and not self.strict:
                c.emit(0xED, r.choice((0xA2, 0xA3, 0xAA, 0xAB)))
            else:
                c.emit(0x00)
        elif k == 27:                                 # INC/DEC/ALU (HL)
            self.ptr("hl")
            form = r.randrange(5)
            if form == 0: c.emit(r.choice((0x34, 0x35)))
            elif form == 1: c.emit(0x36, r.randrange(256))
            elif form == 2: c.emit(0x86 | (r.randrange(8) << 3))
            elif form == 3: c.emit(0x70 | r.randrange(7))
            else: c.emit(0x46 | (r.randrange(8) << 3))
        elif k == 28:                                 # POP/PUSH AF
            c.emit(0xF5); c.emit(0xF1)
        elif k == 29:                                 # conditional JR over NOPs
            name = self.fresh("jr")
            c.jr(name, cc=r.randrange(8))
            for _ in range(r.randrange(1, 4)):
                c.emit(0x00)
            c.label(name)
        elif k == 30:                                 # LD (nn),A / A,(nn) at PSG-ish
            nn = self.data_addr(False)
            c.emit(r.choice((0x32, 0x3A)), *imm16(nn))
        elif k == 31:                                 # RST? no; IM/DI/DI safe
            c.emit(0xED, 0x44)
        elif k == 32:                                 # LD (nn),rr via DD/FD
            pre = r.choice((0xDD, 0xFD))
            nn = self.data_addr()
            c.emit(pre, 0x22 if r.randrange(2) else 0x2A, *imm16(nn))
        else:                                         # LD rr,(nn) alternate
            nn = self.data_addr()
            c.emit(0xED, r.choice((0x4B, 0x5B, 0x6B)), *imm16(nn))

    # ---- control-flow items --------------------------------------------
    def conditional_skip(self):
        r, c = self.rnd, self.main
        name = self.fresh("skip")
        if r.randrange(2):
            c.jr(name, cc=r.randrange(8))
        else:
            c.jp(name, cc=r.randrange(8))
        for _ in range(r.randrange(1, 4)):
            self.random_ins()
        c.label(name)

    def indirect_jump_next2(self):
        r, c = self.rnd, self.main
        name = self.fresh("ij")
        kind = r.randrange(4)
        if kind == 0:
            c.emit(0x21, 0, 0)
            c.fixups.append(("abs16", c.offset + c.pos - 2, name))
            c.emit(0xE9)
        elif kind == 1:
            c.emit(0xDD, 0x21, 0, 0)
            c.fixups.append(("abs16", c.offset + c.pos - 2, name))
            c.emit(0xDD, 0xE9)
        elif kind == 2:
            c.emit(0xFD, 0x21, 0, 0)
            c.fixups.append(("abs16", c.offset + c.pos - 2, name))
            c.emit(0xFD, 0xE9)
        else:
            c.emit(0x21, 0, 0)
            c.fixups.append(("abs16", c.offset + c.pos - 2, name))
            c.emit(0xE5, 0xC9)
        c.label(name)

    def stack_jump_next(self):
        c = self.main
        name = self.fresh("sj")
        c.emit(0x21, 0, 0)
        c.fixups.append(("abs16", c.offset + c.pos - 2, name))
        c.emit(0xE5, 0xE3, 0xE3, 0xC9)
        c.label(name)

    def call_random_sub(self):
        c = self.main
        if not self.sub_labels:
            c.emit(0x00)
            return
        sub = self.rnd.choice(self.sub_labels)
        if self.rnd.randrange(2):
            c.call(sub)
        else:
            c.call(sub, cc=self.rnd.randrange(8))

    def bank_slot(self, page: int):
        c = self.main
        c.emit(0x3E, page)
        c.emit(0x32, 0xFE, 0xFF)       # LD ($FFFE),A
        c.emit(0xCD, 0x00, 0x40)       # CALL $4000 (recorded as one instruction? CD is 3 bytes)

    def random_body(self, count: int):
        for _ in range(count):
            roll = self.rnd.random()
            if roll < 0.10:
                self.conditional_skip()
            elif roll < 0.15:
                self.indirect_jump_next2()
            elif roll < 0.20:
                self.call_random_sub()
            elif roll < 0.23:
                self.stack_jump_next()
            elif roll < 0.27 and self.spec.get("banked") and "bank" in self.features:
                self.bank_turn = (self.bank_turn % 2) + 1
                self.bank_slot(self.bank_turn)
            else:
                self.random_ins()

    # ---- build ----------------------------------------------------------
    def build(self):
        s = self.spec
        c = self.main
        img = self.image
        self.sub_labels = []
        # vectors
        if s["kind"] != "msx":
            if s["kind"] in ("sega", "md", "ngp", "neogeo"):
                v = Code(img, 0, 0)
                v.emit(0xC3, *imm16(s["main_pc"]))
                v.resolve()
        else:
            img[0] = ord("A"); img[1] = ord("B")
            struct.pack_into("<H", img, 2, s["main_pc"])
        # prologue
        c.emit(0xF3)                                  # DI
        if s["kind"] in ("sega", "msx"):
            c.emit(0xED, 0x56)                        # IM 1
        c.emit(0x31, *imm16(s["stack"]))              # LD SP,stack
        for reg in ("hl", "de", "bc"):
            self.ptr(reg)
        if s["kind"] == "sega":
            # VDP reg1: display + frame interrupt
            c.emit(0x3E, 0x60); c.emit(0xD3, s["vdp_port"])
            c.emit(0x3E, 0x81); c.emit(0xD3, s["vdp_port"])
            c.emit(0xFB)                              # EI
        elif s["kind"] == "msx":
            c.emit(0x3E, 0xC3)
            c.emit(0x32, 0x9F, 0xFD)
            c.emit(0x21, *imm16(s["isr_pc"]))
            c.emit(0x22, 0xA0, 0xFD)
            c.emit(0x3E, 0x60); c.emit(0xD3, 0x99)
            c.emit(0x3E, 0x81); c.emit(0xD3, 0x99)
            c.emit(0xFB)                              # EI
        elif s["kind"] == "md":
            if "irq" in self.features:
                c.emit(0xED, 0x56)                    # IM 1
                c.emit(0xFB)                          # EI
        elif s["kind"] == "ngp":
            if "irq" in self.features:
                c.emit(0xED, 0x56)
                c.emit(0xFB)
        elif s["kind"] == "neogeo":
            pass
        # ram code copy setup (create bytes and source)
        if "ram_src" in self.features and "ram_copy" in self.features:
            src_off = s["ram_src_off"]
            src_pc = s["ram_src_pc"]
            dst = s["ram_dest"]
            r = self.rnd
            tmp = bytearray(16)
            rc = Code(tmp, 0, dst)
            rc.emit(0x3E, r.randrange(256))
            rc.emit(0x32, dst & 0xff, (dst + 1) & 0xff)
            rc.emit(0x3C)
            rc.emit(0xC9)
            rcode = bytes(tmp[:rc.pos])
            img[src_off:src_off + len(rcode)] = rcode
            self.ram_copy = (src_pc, dst, rcode)
            self.ram_copy_starts = [(pc, data) for pc, off, data in rc.starts]
        # code body
        c.label("main")
        if s["kind"] in ("sega", "msx"):
            c.emit(0x06, self.rnd.randrange(70, 110))  # LD B,iterations
        c.label("loop")
        if s["kind"] in ("sega", "msx"):
            c.emit(0xC5)                              # PUSH BC
        self.random_body(18)
        if s["kind"] in ("sega", "msx"):
            c.emit(0xC1)                              # POP BC
            c.emit(0x05)                              # DEC B
            c.jp("loop", cc=0)                        # JP NZ,loop
            if self.ram_copy:
                src, dst, code = self.ram_copy
                c.emit(0x21, *imm16(src)); c.emit(0x11, *imm16(dst))
                c.emit(0x01, *imm16(len(code))); c.emit(0xED, 0xB0)
                c.emit(0xCD, *imm16(dst))
            c.emit(0xF3)                              # DI
            c.label("idle")
            c.emit(0x18, 0xFE)                        # JR idle
        else:
            if self.ram_copy and s["kind"] in ("md", "ngp", "neogeo"):
                src, dst, code = self.ram_copy
                c.emit(0x21, *imm16(src)); c.emit(0x11, *imm16(dst))
                c.emit(0x01, *imm16(len(code))); c.emit(0xED, 0xB0)
                c.emit(0xCD, *imm16(dst))
            c.jp("loop")
            if "irq" in self.features:
                pass
        # subroutines
        for i in range(3):
            name = f"sub{i}"
            self.sub_labels.append(name)
            c.label(name)
            for _ in range(self.rnd.randrange(2, 7)):
                self.random_ins()
            if self.rnd.randrange(2):
                c.emit(0xC0 | (self.rnd.randrange(8) << 3))
            c.emit(0xC9)
        # bank routines on SMS/GG
        if s["banked"]:
            for page, off, pc in ((1, 0x4000, 0x4000), (2, 0x8000, 0x4000)):
                br = Code(img, off, pc)
                br.emit(0x3C)                         # INC A
                br.emit(0x32, 0xF0, 0xC1)             # LD (C1F0),A
                br.emit(0x00)
                br.emit(0xC9)                         # RET
                br.resolve()
                self.extra_codes.append((br, page))
        # ISR
        self._build_isr()
        c.resolve()
        return self

    def _build_isr(self):
        s = self.spec
        img = self.image
        h = Code(img, s["isr_off"], s["isr_pc"])
        self.extra_codes.append((h, 0))
        if s["kind"] == "msx":
            # H.TIMI hook: PUSH HL; LD HL,counter; INC (HL); POP HL; RET
            h.emit(0xE5)
            h.emit(0x21, *imm16(s["irq_counter"]))
            h.emit(0x34)
            h.emit(0xE1)
            h.emit(0xC9)
            h.resolve()
            return
        h.emit(0xF5)                                  # PUSH AF
        h.emit(0xE5)                                  # PUSH HL
        h.emit(0x21, *imm16(s["irq_counter"]))
        h.emit(0x34)                                  # INC (HL)
        h.emit(0xE1)                                  # POP HL
        if s["kind"] == "sega":
            h.emit(0xDB, s["vdp_port"])               # IN A,(status)
            h.emit(0xF1)                              # POP AF
            h.emit(0xFB)                              # EI
            h.emit(0xED, 0x4D)                        # RETI
        else:
            if s["kind"] == "ngp" and "irq" in self.features:
                h.emit(0xD3, 0x00)                    # OUT (0),A: acknowledge sound IRQ
            h.emit(0xF1)                              # POP AF
            if "irq" in self.features:
                h.emit(0xFB)                          # EI
            h.emit(0xED, 0x4D if s["kind"] != "neogeo" else 0x45)
        h.resolve()
        if s["kind"] in ("md", "ngp", "neogeo") and "irq" in self.features:
            n = Code(img, 0x66, 0x66)                 # NMI vector
            n.emit(0xED, 0x45)
            n.resolve()
            self.extra_codes.append((n, 0))

# --------------------------------------------------------------------------
# Coverage helpers
# --------------------------------------------------------------------------

def sega_coverage(program: Program, drop=None):
    """Coverage v1 lines for a Sega/MSX program. drop(head_index) decides."""
    s = program.spec
    rows = []
    heads = []
    for code, page in [(program.main, 0)] + program.extra_codes:
        # bank routines already in extra_codes with page; ISR/others have page 0
        for pc, off, data in code.starts:
            rom_off = off
            if s["kind"] in ("sega", "msx"):
                bank = rom_off >> 14
                low = rom_off & 0x3fff
                off_field = (0x4000 if (s["kind"] == "sega" and bank) else 0) | low
                ctx = page if s["kind"] == "sega" and s.get("banked") else 0
                loc = ((page << 16) | pc) if s["kind"] == "sega" and s.get("banked") else pc
            else:
                bank, off_field, ctx, loc = 0, rom_off, 0, pc
            heads.append((bank, off_field, pc, ctx, loc))
    for i, (bank, off_field, pc, ctx, loc) in enumerate(heads):
        if drop is not None and drop(i):
            continue
        rows.append(f"{bank:02x} {off_field:04x} 21 1 @{pc:04x} ~{ctx:06x}")
        rows.append(f"# entry {loc:x}")
    for pc, data in program.ram_copy_starts:
        b = bytes(data)
        ctx = (1 << 63) | ((len(b) & 7) << 32)
        for k, v in enumerate(b):
            ctx |= v << (8 * k)
        rows.append(f"00 {pc & 0xffff:04x} 21 1 @{pc & 0xffff:04x} ~{ctx:016x}")
    return rows


def ram_coverage(program: Program):
    """Coverage v1 RAM-instruction lines for an MD/NGP program image."""
    rows = []
    for code, _page in [(program.main, 0)] + program.extra_codes:
        for pc, off, data in code.starts:
            b = bytes(program.image[off:off + len(data)])
            ctx = (1 << 63) | ((len(b) & 7) << 32)
            for k, v in enumerate(b):
                ctx |= v << (8 * k)
            rows.append(f"00 {pc & 0xffff:04x} 21 1 @{pc & 0xffff:04x} ~{ctx:016x}")
    for pc, data in program.ram_copy_starts:
        b = bytes(data)
        ctx = (1 << 63) | ((len(b) & 7) << 32)
        for k, v in enumerate(b):
            ctx |= v << (8 * k)
        rows.append(f"00 {pc & 0xffff:04x} 21 1 @{pc & 0xffff:04x} ~{ctx:016x}")
    return rows


def write_cov(path: Path, header: str, rows):
    path.write_text(header + "\n" + "\n".join(rows) + "\n")
    return path


def thin_rows(rows, seed, keep_ratio=0.66):
    rnd = random.Random(seed * 7 + 3)
    out = []
    for row in rows:
        if row.startswith("#"):
            continue
        if rnd.random() < keep_ratio:
            out.append(row)
    return out


# --------------------------------------------------------------------------
# Per-target builds and runs
# --------------------------------------------------------------------------

def host_args(target, rom: Path, frames: int):
    if target in ("sg1000", "sms", "gg", "msx"):
        return ["--frames", str(frames), "--no-render"]
    if target == "neogeo":
        return [str(rom), "--frames", str(frames), "--no-render"]
    if target == "megadrive":
        return ["--frames", str(frames), "--no-render"]
    if target == "ngp":
        return [str(rom), "--frames", str(frames), "--no-render"]
    raise ValueError(target)


def summary(target, out):
    if target in ("sg1000", "msx"):
        m = re.search(r"frames=(\d+) cycles=(\d+) pc=([0-9a-f]+) compiled=\d+ interpreted=\d+ out_mismatch=(\d+) run_hash=([0-9a-f]+)", out)
        return m.groups() if m else None
    if target in ("sms", "gg"):
        m = re.search(r"frames=(\d+) cycles=(\d+) pc=([0-9a-f]+) page=([0-9,]+) compiled=\d+ interpreted=\d+ run_hash=([0-9a-f]+)", out)
        return m.groups() if m else None
    if target == "megadrive":
        m = re.search(r"frames=(\d+) pc=([0-9a-f]+) fault=(\d+).*run_hash=([0-9a-f]+) image_hash=([0-9a-f]+) audio_hash=([0-9a-f]+)", out)
        return m.groups() if m else None
    if target == "neogeo":
        m = re.search(r"frames=(\d+) m68k_pc=([0-9a-f]+) z80_pc=([0-9a-f]+).*cycles=(\d+) faults=(\d+),(\d+) state_hash=([0-9a-f]+)", out)
        return m.groups() if m else None
    if target == "ngp":
        m = re.search(r"frames=(\d+) executed=\d+ pc=([0-9a-f]+) last=([0-9a-f]+) good=([0-9a-f]+) irq=(\d+) vint=(\d+).*run_hash=([0-9a-f]+)", out)
        return m.groups() if m else None
    raise ValueError(target)


def interp_marks(target, out):
    if target in ("sg1000", "msx", "sms", "gg"):
        m = re.search(r"compiled=(\d+) interpreted=(\d+)", out)
        return (int(m.group(1)), int(m.group(2))) if m else (0, 0)
    return (0, 0)


def run_host(target, host, rom, frames, interp=False, miss=None):
    args = [host, *host_args(target, rom, frames)]
    if interp:
        args.append("--interp")
    env = None
    if miss is not None:
        Path(miss).unlink(missing_ok=True)
        env = {"M0_COVERAGE": str(miss)}
    return run(*args, env=env)


def cov_lines(path: Path):
    if not path.is_file():
        return []
    return [l for l in path.read_text().splitlines() if l and not l.startswith("#")]


def filter_miss(target, src: Path, dst: Path, meta=None):
    """Keep only the target Z80's miss lines from an M0_COVERAGE file."""
    if not src.is_file():
        dst.write_text("")
        return 0
    lines = src.read_text().splitlines()
    kept, n = [], 0
    if target in ("sg1000", "sms", "gg", "msx"):
        return len([l for l in lines if l and not l.startswith("#")])
    if target in ("megadrive", "ngp"):
        for l in lines:
            if l and not l.startswith("#"):
                m = re.search(r"~([0-9a-fA-F]+)", l)
                if m and (int(m.group(1), 16) >> 63) & 1:
                    kept.append(l); n += 1
        dst.write_text("\n".join(kept) + ("\n" if kept else ""))
        return n
    if target == "neogeo":
        mbase = meta or 0x40000
        i = 0
        while i < len(lines):
            l = lines[i]
            if l and not l.startswith("#"):
                meta_line = lines[i + 1] if i + 1 < len(lines) else ""
                mm = re.match(r"# rom ([0-9a-fA-F]+)", meta_line)
                cm = re.search(r"~([0-9a-fA-F]+)", l)
                is_ram = bool(cm and ((int(cm.group(1), 16) >> 63) & 1))
                if is_ram or (mm and mbase <= int(mm.group(1), 16) < mbase + 0x10000):
                    kept.append(l); n += 1
            i += 1
        dst.write_text("\n".join(kept) + ("\n" if kept else ""))
        return n
    return 0


def build_md_rom(z80_image: bytes):
    """Synthetic Mega Drive cartridge: 68000 uploads Z80 RAM and snapshots
    a window of it into 68k work RAM, then loops."""
    code = bytes(z80_image)
    rom = bytearray(0x2000)
    def be16(v): return struct.pack(">H", v & 0xffff)
    def be32(v): return struct.pack(">I", v & 0xffffffff)
    def put(at, *ws):
        p = at
        for w in ws:
            rom[p:p + 2] = be16(w); p += 2
        return p
    def addr(at, v):
        return put(at, (v >> 16) & 0xffff, v & 0xffff)
    rom[0:4] = be32(0x00FFF000); rom[4:8] = be32(0x200)
    for vec in range(2, 64):
        rom[vec * 4:vec * 4 + 4] = be32(0x300)
    rom[0x100:0x110] = b"SEGA MEGA DRIVE "
    rom[0x120:0x130] = b"DEEPEEL FIXTURE "
    rom[0x1F0:0x1F3] = b"JUE"
    rom[0x300:0x304] = bytes.fromhex("4e73")
    pc = 0x200
    def emit(*ws):
        nonlocal pc
        pc = put(pc, *ws)
    def emit32(v):
        nonlocal pc
        rom[pc:pc + 4] = be32(v); pc += 4
    if len(code) > 0x1000:
        raise ValueError("Z80 image too large for MD fixture")
    rom[0x1000:0x1000 + len(code)] = code
    emit(0x46FC, 0x2700)
    emit(0x33FC, 0x0100); pc = addr(pc, 0x00A11100)
    emit(0x33FC, 0x0100); pc = addr(pc, 0x00A11200)
    emit(0x207C); emit32(0x00001000)
    emit(0x43F9); emit32(0x00A00000)
    emit(0x303C, len(code) - 1, 0x12D8)
    emit(0x51C8, 0xFFFC)
    emit(0x33FC, 0x0000); pc = addr(pc, 0x00A11200)
    emit(0x303C, 0x0040, 0x51C8, 0xFFFE)
    emit(0x33FC, 0x0100); pc = addr(pc, 0x00A11200)
    emit(0x33FC, 0x0000); pc = addr(pc, 0x00A11100)
    loop = pc
    emit(0x303C, 0x0BFF, 0x51C8, 0xFFFE)
    emit(0x33FC, 0x0100); pc = addr(pc, 0x00A11100)
    emit(0x41F9); emit32(0x00A01000)
    emit(0x43F9); emit32(0x00FF0000)
    emit(0x323C, 0x03FF, 0x12D8, 0x51C9, 0xFFFC)
    emit(0x33FC, 0x0000); pc = addr(pc, 0x00A11100)
    bra = pc
    emit(0x6000, 0)
    rom[bra + 2:bra + 4] = be16((loop - (bra + 2)) & 0xffff)
    return bytes(rom)


def build_ngp_rom(z80_image: bytes, after=None):
    """Synthetic NGP cart: TLCS-900H copies the Z80 image into shared RAM,
    enables the sound Z80, runs timer 3 for sound IRQs and loops."""
    from ngp_stress import Program as NgpProgram, ENTRY, le
    p = NgpProgram(0x1234)
    rom = p.rom
    rom[0x00:0x1C] = b"m0boy Z80 diff".ljust(0x1C, b"\0")
    rom[0x1C:0x20] = le(ENTRY, 4)
    rom[0x23] = 0x10
    rom[0x24:0x30] = b"M0BOYZ80DIFF  "
    def store(addr, value):
        p.emit(0xF2, le(addr, 3), 0x00, value & 0xff)
    def vector(slot, at):
        p.emit(0xF2, le(0x6FB8 + 4 * slot, 3), 0x02, le(at & 0xffff, 2))
        store(0x6FB8 + 4 * slot + 2, at >> 16)
    p.pc = 0x240000
    handler = p.pc
    p.emit(0xD2, le(0x4000, 3), 0x61, 0x07)
    zhandler = p.pc
    p.emit(0xD2, le(0x4004, 3), 0x61, 0x07)
    p.pc = ENTRY
    p.emit(0x47, le(0x6C00, 4))
    vector(5, handler)
    vector(6, zhandler)
    for a, v in ((0x8000, 0xC0), (0x8006, 0xC6), (0x8118, 0x80),
                 (0x8005, 0xFF), (0x8004, 0xA0)):
        store(a, v)
    store(0x73, 0x03)
    store(0x74, 0x30)
    store(0x27, 5)
    store(0x24, 0)
    store(0x28, 0x04)
    store(0x20, 0x89)
    for i, b in enumerate(z80_image[:0x0700]):
        store(0x7000 + i, b)
    store(0xB8, 0x55)
    store(0xB9, 0x55)
    p.emit(0x06, 0x02)
    if after:                      # more TLCS-900H code before the idle loop
        after(p, store)
    top = p.pc
    p.emit(0x05, 0x68, (top - (p.pc + 3)) & 0xff)
    return bytes(rom)


def build_neogeo_cart(path: Path, z80_image: bytes):
    p = bytearray([0xFF] * 0x20000)
    p[0:4] = (0x0010F000).to_bytes(4, "big")
    p[4:8] = (0x00000122).to_bytes(4, "big")
    for i in range(2, 64):
        p[i * 4:i * 4 + 4] = (0x122).to_bytes(4, "big")
    p[0x100:0x107] = b"NEO-GEO"
    p[0x107] = 0x00
    p[0x108:0x110] = b"Z80DIFF!"
    p[0x114] = 0
    p[0x11E:0x122] = (0x150).to_bytes(4, "big")
    p[0x150:0x160] = b"Z80DIFF NEO     "
    p[0x160:0x170] = b"\xFF" * 16
    p[0x122:0x124] = bytes.fromhex("60fe")
    swapped = bytes(p[i ^ 1] for i in range(len(p)))
    m = bytearray([0x00] * 0x8000)
    m[:len(z80_image)] = z80_image
    with zipfile.ZipFile(path, "w", zipfile.ZIP_STORED) as z:
        z.writestr("game-p1.bin", swapped)
        z.writestr("game-m1.bin", bytes(m))


def check_target(cli, target, seed, work, cov_return=True):
    work = Path(work) / target / f"s{seed}"
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    spec = SPECS[target]
    frames = spec["frames"]
    strict_features = {"ram_copy", "ram_src"}
    if target in ("sms", "gg"):
        strict_features.add("bank")
    strict = Program(target, seed, strict=True, features=strict_features)
    strict.build()
    prog = Program(target, seed, strict=False)
    prog.build()

    if target in ("sg1000", "sms", "gg", "msx"):
        system = spec["system"]
        rom_path = work / ("rom." + target if target != "msx" else "rom.mx1")
        header = (f"# deepeel {target} coverage v1: bank offset flags hits @address ~context\n")
        full_rows = sega_coverage(prog)
        full_cov = write_cov(work / "full.cov", header, full_rows)
        thin_cov = write_cov(work / "thin.cov", header, thin_rows(full_rows, seed))
        rom_path.write_bytes(bytes(prog.image))
        # precise full
        exe_p, report_p, _ = build_project(cli, system, spec["target"], rom_path, work / "full_precise",
                                    [full_cov], ["--meta-precise"])
        assert re.search(r"z80 RAM:\s+[1-9]\d* compiled", report_p), report_p
        # fast full
        exe_f, report_f, _ = build_project(cli, system, spec["target"], rom_path, work / "full_fast",
                                    [full_cov], [])
        assert re.search(r"z80 RAM:\s+[1-9]\d* compiled", report_f), report_f
        out_i = run_host(target, exe_p, rom_path, frames, interp=True)
        si = summary(target, out_i)
        for tag, exe in (("precise", exe_p), ("fast", exe_f)):
            out_n = run_host(target, exe, rom_path, frames)
            sn = summary(target, out_n)
            if sn != si and tag == "fast":
                # the fast build takes interrupts at loop heads only, which may
                # be an instruction late; synchronised everywhere it must match
                exe_1, _, _ = build_project(cli, system, spec["target"], rom_path, work / "full_sync1",
                                            [full_cov], ["--meta-sync-cycles", "1"])
                sn = summary(target, run_host(target, exe_1, rom_path, frames))
                print(f"{target} seed {seed}: fast differs by its interrupt latency, checking sync-cycles 1")
            if sn != si:
                raise AssertionError(f"{target} seed {seed} {tag}: native != interp\n{out_n}\n{out_i}")
            c, i = interp_marks(target, out_n)
            assert c > 0, out_n
        # thinned build + misses + regen on the same program
        if cov_return:
            exe_t, _, _ = build_project(cli, system, spec["target"], rom_path,
                                        work / "thin", [thin_cov], ["--meta-precise"])
            nothing = run_host(target, exe_t, rom_path, frames, interp=True)
            miss1 = work / "miss1.cov"
            out_t = run_host(target, exe_t, rom_path, frames, miss=miss1)
            st = summary(target, out_t)
            if st != summary(target, nothing):
                raise AssertionError(f"{target} seed {seed} thin: thin != interp\n{out_t}\n{nothing}")
            n1 = len(cov_lines(miss1))
            assert n1 > 0, f"{target}: thinned build reported no miss ({miss1})"
            merged = [full_cov, miss1]
            exe_r, report_r, _ = build_project(cli, system, spec["target"], rom_path,
                                        work / "regen", merged, ["--meta-precise"])
            assert re.search(r"z80 RAM:\s+[1-9]\d* compiled", report_r), report_r
            miss2 = work / "miss2.cov"
            out_r = run_host(target, exe_r, rom_path, frames, miss=miss2)
            n2 = len(cov_lines(miss2))
            if n2:
                raise AssertionError(f"{target}: {n2} misses remain after recompilation: "
                                     f"{cov_lines(miss2)[:4]}")
            if summary(target, out_r) != summary(target, nothing):
                raise AssertionError(f"{target}: regenerated native != interp\n{out_r}\n{nothing}")
            print(f"{target} seed {seed}: ok; thin misses {n1}, remaining {n2}")
        else:
            print(f"{target} seed {seed}: ok (precise+fast)")
        return

    # ---- Mega Drive Z80 sound CPU ---------------------------------------
    if target == "megadrive":
        # full random program (interrupts, I/O, RAM copy): profile it in the
        # interpreter and run the generated project against --interp
        rom_f = work / "full.md"
        rom_f.write_bytes(build_md_rom(bytes(prog.image[:0x0F00])))
        exe_plain, _, _ = build_project(cli, "megadrive", "pc", rom_f, work / "plain", [], [])
        auto = work / "auto_full.cov"
        p = subprocess.run([str(exe_plain), "--frames", str(frames), "--no-render",
                            "--coverage", str(auto)], env=ENV, text=True, capture_output=True)
        if p.returncode:
            raise RuntimeError(p.stdout + p.stderr)
        rows = [l for l in auto.read_text().splitlines() if l and not l.startswith("#")]
        z80_rows = [l for l in rows if re.search(r"~[89a-f][0-9a-fA-F]*", l)]
        m68k_rows = [l for l in rows if l not in z80_rows]
        if not z80_rows:
            raise AssertionError("megadrive: no Z80 lines in interpreter coverage")
        full_raw = write_cov(work / "full_raw.cov",
                             "# deepeel md coverage v1: bank offset flags hits @address ~context",
                             rows)
        exe_full, report_full, _ = build_project(cli, "megadrive", "pc", rom_f,
                                                 work / "full", [full_raw], [])
        assert "Z80 instructions" in report_full, report_full
        out_i = run_host(target, exe_full, rom_f, frames, interp=True)
        out_n = run_host(target, exe_full, rom_f, frames)
        if summary(target, out_n) != summary(target, out_i):
            raise AssertionError(f"megadrive seed {seed} full: native != interp\n{out_n}\n{out_i}")
        if cov_return:
            # strict program: only target-translatable instructions, then thin
            # -> exported misses -> regeneration -> no miss
            rom_s = work / "strict.md"
            rom_s.write_bytes(build_md_rom(bytes(strict.image[:0x0F00])))
            header_md = "# deepeel md coverage v1: bank offset flags hits @address ~context"
            strict_rows = ram_coverage(strict) + m68k_rows
            strict_cov = write_cov(work / "strict.cov", header_md, strict_rows)
            thin_cov = write_cov(work / "thin.cov", header_md, thin_rows(strict_rows, seed))
            exe_t, _, _ = build_project(cli, "megadrive", "pc", rom_s, work / "thin",
                                        [thin_cov], [])
            interp_t = run_host(target, exe_t, rom_s, frames, interp=True)
            miss1 = work / "miss1.cov"
            out_t = run_host(target, exe_t, rom_s, frames, miss=miss1)
            if summary(target, out_t) != summary(target, interp_t):
                raise AssertionError("megadrive: thin native != interp")
            f1 = work / "miss1.z80.cov"
            n1 = filter_miss(target, miss1, f1)
            assert n1 > 0, f"megadrive: thinned build reported no Z80 miss ({miss1})"
            merged = work / "merged.cov"
            merged.write_text(thin_cov.read_text() + f1.read_text())
            exe_r, _, _ = build_project(cli, "megadrive", "pc", rom_s, work / "regen",
                                        [merged], [])
            miss2 = work / "miss2.cov"
            out_r = run_host(target, exe_r, rom_s, frames, miss=miss2)
            f2 = work / "miss2.z80.cov"
            n2 = filter_miss(target, miss2, f2)
            if n2:
                raise AssertionError(f"megadrive: {n2} Z80 misses remain: {f2.read_text()[:300]}")
            out_ri = run_host(target, exe_r, rom_s, frames, interp=True)
            if summary(target, out_r) != summary(target, out_ri):
                raise AssertionError("megadrive: regenerated native != interp")
            print(f"megadrive seed {seed}: ok (full+thin); thin misses {n1}, remaining {n2}")
        else:
            print(f"megadrive seed {seed}: ok (full)")
        return

    # ---- Neo Geo Z80 sound CPU ------------------------------------------
    if target == "neogeo":
        mbase = 0x40000
        header = "# deepeel neogeo coverage v1: bank offset flags hits @address ~context"
        def neo_rows(program):
            rows = ["00 0122 23 21 @0122 ~0", "00 0123 1 1"]
            for code, _page in [(program.main, 0)] + program.extra_codes:
                for pc, off, data in code.starts:
                    idx = mbase + off
                    rows.append(f"{idx >> 14:02x} {idx & 0x3fff:04x} 21 1 @{pc:04x} ~0")
            for pc, data in program.ram_copy_starts:
                b = bytes(data)
                ctx = (1 << 63) | ((len(b) & 7) << 32)
                for k, v in enumerate(b):
                    ctx |= v << (8 * k)
                rows.append(f"00 {pc & 0xffff:04x} 21 1 @{pc & 0xffff:04x} ~{ctx:016x}")
            return rows
        # full program differential
        cart_f = work / "full.zip"
        build_neogeo_cart(cart_f, bytes(prog.image))
        full_f = write_cov(work / "full_f.cov", header, neo_rows(prog))
        exe_full, report_full, _ = build_project(cli, "neogeo", "desktop", cart_f,
                                                 work / "full", [full_f], [])
        assert "Z80=" in report_full, report_full
        assert re.search(r"Z80-RAM=[1-9]\d*", report_full), report_full
        out_i = run_host(target, exe_full, cart_f, frames, interp=True)
        out_n = run_host(target, exe_full, cart_f, frames)
        if summary(target, out_n) != summary(target, out_i):
            raise AssertionError(f"neogeo seed {seed} full: native != interp\n{out_n}\n{out_i}")
        if cov_return:
            cart = work / "strict.zip"
            build_neogeo_cart(cart, bytes(strict.image))
            rows = neo_rows(strict)
            strict_cov = write_cov(work / "strict.cov", header, rows)
            thin_list = []
            rnd = random.Random(seed * 7 + 3)
            for l in rows:
                if l.startswith("00 0122") or l.startswith("00 0123"):
                    thin_list.append(l)
                elif rnd.random() >= 0.34:
                    thin_list.append(l)
            thin = write_cov(work / "thin.cov", header, thin_list)
            exe_t, _, _ = build_project(cli, "neogeo", "desktop", cart, work / "thin", [thin], [])
            interp_t = run_host(target, exe_t, cart, frames, interp=True)
            miss1 = work / "miss1.cov"
            out_t = run_host(target, exe_t, cart, frames, miss=miss1)
            if summary(target, out_t) != summary(target, interp_t):
                raise AssertionError("neogeo: thin native != interp")
            f1 = work / "miss1.z80.cov"
            n1 = filter_miss(target, miss1, f1, meta=mbase)
            assert n1 > 0, "neogeo: thinned build reported no Z80 miss"
            merged = work / "merged.cov"
            merged.write_text(thin.read_text() + f1.read_text())
            exe_r, report_r, _ = build_project(cli, "neogeo", "desktop", cart, work / "regen", [merged], [])
            assert re.search(r"Z80-RAM=[1-9]\d*", report_r), report_r
            miss2 = work / "miss2.cov"
            out_r = run_host(target, exe_r, cart, frames, miss=miss2)
            f2 = work / "miss2.z80.cov"
            n2 = filter_miss(target, miss2, f2, meta=mbase)
            if n2:
                raise AssertionError(f"neogeo: {n2} Z80 misses remain: {f2.read_text()[:300]}")
            out_ri = run_host(target, exe_r, cart, frames, interp=True)
            if summary(target, out_r) != summary(target, out_ri):
                raise AssertionError("neogeo: regenerated native != interp")
            print(f"neogeo seed {seed}: ok (full+thin); thin misses {n1}, remaining {n2}")
        else:
            print(f"neogeo seed {seed}: ok (full)")
        return

    # ---- Neo Geo Pocket Z80 sound CPU -----------------------------------
    if target == "ngp":
        header_ngp = "# deepeel ngp coverage v1: bank offset flags hits @address ~context"
        # full program differential: profile Z80 in the interpreter
        rom_f = work / "full.ngp"
        rom_f.write_bytes(build_ngp_rom(bytes(prog.image[:0x0700])))
        exe_plain, _, _ = build_project(cli, "ngp", "desktop", rom_f, work / "plain", [], [])
        auto = work / "auto_full.cov"
        p = subprocess.run([str(exe_plain), str(rom_f), "--frames", str(frames), "--no-render",
                            "--coverage", str(auto)], env=ENV, text=True, capture_output=True)
        if p.returncode:
            raise RuntimeError(p.stdout + p.stderr)
        rows = [l for l in auto.read_text().splitlines() if l and not l.startswith("#")]
        if not any(re.search(r"~[89a-f][0-9a-fA-F]*", l) for l in rows):
            raise AssertionError("ngp: no Z80 lines in interpreter coverage")
        full_f = write_cov(work / "full_f.cov", header_ngp, rows)
        exe_full, report_full, _ = build_project(cli, "ngp", "desktop", rom_f,
                                                 work / "full", [full_f], [])
        out_i = run_host(target, exe_full, rom_f, frames, interp=True)
        out_n = run_host(target, exe_full, rom_f, frames)
        if summary(target, out_n) != summary(target, out_i):
            raise AssertionError(f"ngp seed {seed} full: native != interp\n{out_n}\n{out_i}")
        if cov_return:
            rom_s = work / "strict.ngp"
            rom_s.write_bytes(build_ngp_rom(bytes(strict.image[:0x0700])))
            strict_rows = ram_coverage(strict)
            strict_cov = write_cov(work / "strict.cov", header_ngp, strict_rows)
            thin_cov = write_cov(work / "thin.cov", header_ngp, thin_rows(strict_rows, seed))
            exe_t, _, _ = build_project(cli, "ngp", "desktop", rom_s, work / "thin",
                                        [thin_cov], [])
            interp_t = run_host(target, exe_t, rom_s, frames, interp=True)
            miss1 = work / "miss1.cov"
            out_t = run_host(target, exe_t, rom_s, frames, miss=miss1)
            if summary(target, out_t) != summary(target, interp_t):
                raise AssertionError("ngp: thin native != interp")
            f1 = work / "miss1.z80.cov"
            n1 = filter_miss(target, miss1, f1)
            assert n1 > 0, "ngp: thinned build reported no Z80 miss"
            merged = work / "merged.cov"
            merged.write_text(thin_cov.read_text() + f1.read_text())
            exe_r, _, _ = build_project(cli, "ngp", "desktop", rom_s, work / "regen", [merged], [])
            miss2 = work / "miss2.cov"
            out_r = run_host(target, exe_r, rom_s, frames, miss=miss2)
            f2 = work / "miss2.z80.cov"
            n2 = filter_miss(target, miss2, f2)
            if n2:
                raise AssertionError(f"ngp: {n2} Z80 misses remain: {f2.read_text()[:300]}")
            out_ri = run_host(target, exe_r, rom_s, frames, interp=True)
            if summary(target, out_r) != summary(target, out_ri):
                raise AssertionError("ngp: regenerated native != interp")
            print(f"ngp seed {seed}: ok (full+thin); thin misses {n1}, remaining {n2}")
        else:
            print(f"ngp seed {seed}: ok (full)")
        return

    raise ValueError(target)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cli")
    ap.add_argument("target", choices=sorted(SPECS))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--work")
    ap.add_argument("--no-cov-return", action="store_true")
    ap.add_argument("--keep", action="store_true")
    a = ap.parse_args()
    if a.work is None:
        root = os.environ.get("TMPDIR") or None
        work = Path(tempfile.mkdtemp(prefix="z80_diff_", dir=root))
    else:
        work = Path(a.work)
    try:
        check_target(a.cli, a.target, a.seed, work, cov_return=not a.no_cov_return)
    finally:
        if not a.keep and a.work is None:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()
