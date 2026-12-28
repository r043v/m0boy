#!/usr/bin/env python3
"""Z2 common Z80 fidelity cases on synthetic SG-1000, SMS, GG and MSX1 ROMs.

Each fixture exercises EI delay, HALT/IRQ wake around PSG writes, DD/FD-CB
prefixes, interrupted block repeats and a modified return stack, plus the
decisive case of its machine (mapper window switch and line IRQ on Master
System; page change, Start input and stereo on Game Gear; two mapper banks
at one PC and BIOS/cartridge returns on MSX1).  Every event is appended to a
RAM log; the interpreter, the precise generated build and the fast generated
build must show the same event log, RAM and complete state (run_hash) at each
frame deadline, with the same audio.

Usage: z80_fidelity.py M0RECOMP [--work DIR] [target ...]
"""
from __future__ import annotations
import argparse
import io
import os
import random
import shutil
import struct
import sys
import tempfile
import wave
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from z80_diff import Code, build_project, run, summary, imm16

TARGETS = ("sg1000", "sms", "gg", "msx")
DEADLINES = (1, 2, 3, 4, 5)
SRC_ADDR = {"sg1000": 0x2000, "sms": 0x2000, "gg": 0x2000, "msx": 0x6000}
SRC_OFF = 0x2000


def pattern(i: int) -> int:
    return (i * 37 + 11) & 0xFF


class Fixture:
    def __init__(self, target):
        self.target = target
        self.header = f"# deepeel {target} coverage v1: bank offset flags hits @address ~context\n"
        if target == "sg1000":
            self.rom = bytearray([0xFF] * 0x4000)
            self.main = Code(self.rom, 0x100, 0x100)
            self.vec = Code(self.rom, 0, 0)
            self.isr = Code(self.rom, 0x38, 0x38)
            self.banks = []
            self.entry_pc = 0x100
            self.log = {}
        elif target in ("sms", "gg"):
            self.rom = bytearray([0xFF] * 0xC000)
            self.main = Code(self.rom, 0x100, 0x100)
            self.vec = Code(self.rom, 0, 0)
            self.isr = Code(self.rom, 0x38, 0x38)
            self.banks = [(Code(self.rom, 0x4000, 0x4000), 1),
                          (Code(self.rom, 0x8000, 0x4000), 2)]
            self.entry_pc = 0x100
        elif target == "msx":
            self.rom = bytearray([0xFF] * 0xC000)
            self.main = Code(self.rom, 0x10, 0x4010)
            self.vec = None
            self.isr = None
            self.banks = [(Code(self.rom, 0x4010, 0x8010), 2, 0x4010),
                          (Code(self.rom, 0x8010, 0x8010), 4, 0x8010)]
            self.entry_pc = 0x4010
            self.rom[0] = ord("A"); self.rom[1] = ord("B")
            struct.pack_into("<H", self.rom, 2, self.entry_pc)
        else:
            raise ValueError(target)
        for i in range(256):
            self.rom[SRC_OFF + i] = pattern(i)
        self.label = 0

    def fresh(self, p):
        self.label += 1
        return f"{p}{self.label}"


def build_fixture(target):
    f = Fixture(target)
    c = f.main
    rnd = random.Random(0x5A17)

    def log_const(value):
        c.emit(0x3E, value)
        c.call("log_ev")

    def flags_exact():
        # PUSH AF is a full-F use, so the lazy fast build emits the complete
        # XOR A flags; POP AF restores that exact F before the idle loop.
        c.emit(0xAF); c.emit(0xF5); c.emit(0xF1)

    def scrub_stack():
        # Overwrite the residual stack words below SP with zero, so the
        # unused stack area holds the same bytes in every build.
        c.emit(0x21, 0, 0)
        for _ in range(6):
            c.emit(0xE5)                         # PUSH HL (0)
        for i in range(6):
            c.emit(0xC1 if i % 2 == 0 else 0xD1)  # POP BC / POP DE

    def ld_hl_label(name):
        c.emit(0x21, 0, 0)
        c.fixups.append(("abs16", c.offset + c.pos - 2, name))

    # --- reset / setup ---------------------------------------------------
    c.emit(0xF3)                         # DI
    c.emit(0xED, 0x56)                   # IM 1
    if target == "sg1000" or target in ("sms", "gg"):
        c.emit(0x31, *imm16(0xC3F0 if target == "sg1000" else 0xDFF0))
    else:
        c.emit(0x31, *imm16(0xDFF0))
    # clear log pointer/counters
    c.emit(0x21, 0x00, 0xC0)
    c.emit(0x22, 0xF0, 0xC0)             # (C0F0)=C000 log pointer
    c.emit(0xAF)
    c.emit(0x32, 0xF2, 0xC0)             # repeat flag
    c.emit(0x32, 0xF8, 0xC0)             # irq count
    c.emit(0x3E, 0x11); c.emit(0x32, 0x80, 0xC1)   # C180: read before ISR change
    # VDP / interrupt setup
    if target in ("sg1000", "sms", "gg"):
        port = 0xBF
        if target in ("sms", "gg"):
            # reg0 line IE, reg1 display + frame IE, reg10 line counter = 50
            for reg, val in ((0, 0x26), (1, 0x60), (10, 50)):
                c.emit(0x3E, val); c.emit(0xD3, port)
                c.emit(0x3E, 0x80 | reg); c.emit(0xD3, port)
        else:
            c.emit(0x3E, 0x60); c.emit(0xD3, port)
            c.emit(0x3E, 0x81); c.emit(0xD3, port)
    else:
        # MSX: H.TIMI hook -> isr (patched once label exists) and VDP reg1
        c.emit(0x3E, 0xC3); c.emit(0x32, 0x9F, 0xFD)
        ld_hl_label("isr")
        c.emit(0x22, 0xA0, 0xFD)
        c.emit(0x3E, 0x60); c.emit(0xD3, 0x99)
        c.emit(0x3E, 0x81); c.emit(0xD3, 0x99)

    # --- EI delayed with an interrupt pending ---------------------------
    # DI loop of about 49.4k T-states: crosses the VBlank deadline (43 776)
    # and stays short of the frame end (59 736).
    # MSX adds one wait state per M1 cycle: a shorter delay still crosses the
    # VBlank deadline (43 776) and leaves the frame-1 deadline inside the wait loops.
    c.emit(0x01, *imm16(1500 if target == "msx" else 1900))
    c.label("delay")
    c.emit(0x0B)                         # DEC BC
    c.emit(0x78)                         # LD A,B
    c.emit(0xB1)                         # OR C
    c.jr("delay", cc=0)                  # JR NZ,delay
    log_const(0xA1)
    c.emit(0xFB)                         # EI
    c.emit(0x3A, 0x80, 0xC1)             # LD A,(C180)  (executes before IRQ)
    c.emit(0x32, 0x01, 0xC1)             # LD (C101),A
    log_const(0xA2)

    # --- target-specific mapper / bank tests -----------------------------
    if target == "sms":
        log_const(0x40)
        c.emit(0x3E, 1); c.emit(0x32, 0xFE, 0xFF)   # LD ($FFFE),A bank 1
        c.emit(0xCD, 0x00, 0x40)                     # CALL $4000
        c.emit(0x32, 0x10, 0xC1)
        log_const(0x41)
        c.emit(0x3E, 2); c.emit(0x32, 0xFE, 0xFF)   # bank 2
        c.emit(0xCD, 0x00, 0x40)
        c.emit(0x32, 0x11, 0xC1)
        log_const(0x42)
    elif target == "gg":
        # page changes: slot 1 bank 1/2 at $4000, slot 2 bank 2 at $8000
        log_const(0x40)
        c.emit(0x3E, 1); c.emit(0x32, 0xFE, 0xFF)
        c.emit(0xCD, 0x00, 0x40)
        c.emit(0x32, 0x10, 0xC1)
        log_const(0x41)
        c.emit(0x3E, 2); c.emit(0x32, 0xFE, 0xFF)
        c.emit(0xCD, 0x00, 0x40)
        c.emit(0x32, 0x11, 0xC1)
        c.emit(0x3E, 2); c.emit(0x32, 0xFF, 0xFF)   # slot 2 -> bank 2
        c.emit(0x3A, 0x00, 0x80)                     # first byte of page 2
        c.emit(0x32, 0x12, 0xC1)
        log_const(0x42)
        # stereo register before the wait
        c.emit(0x3E, 0xF0); c.emit(0xD3, 0x06)
        c.emit(0x3E, 0x60); c.call("log_ev")
    elif target == "msx":
        # two mapper banks (ASCII16) at the same PC $8010, with BIOS calls
        # on both sides and after switching back
        c.emit(0x3E, 1); c.emit(0x26, 0x80)          # A=slot1, H=page2
        c.emit(0xCD, *imm16(0x0024))                 # BIOS ENASLT page2 -> cart
        log_const(0x3F)
        log_const(0x40)
        c.emit(0xCD, *imm16(0x0138))                          # BIOS RSLREG
        c.emit(0x32, 0x14, 0xC1)
        log_const(0x41)
        c.emit(0x3E, 1); c.emit(0x32, 0x00, 0x70)    # bank register $7000
        c.emit(0xCD, 0x10, 0x80)                     # CALL $8010 (bank A)
        c.emit(0x32, 0x40, 0xC1)
        log_const(0x42)
        c.emit(0xCD, *imm16(0x0138))                          # BIOS RSLREG after switch
        c.emit(0x32, 0x15, 0xC1)
        c.emit(0x3E, 2); c.emit(0x32, 0x00, 0x70)
        c.emit(0xCD, 0x10, 0x80)                     # CALL $8010 (bank B)
        c.emit(0x32, 0x41, 0xC1)
        log_const(0x43)
        c.emit(0x3E, 1); c.emit(0x32, 0x00, 0x70)    # back to bank A
        c.emit(0xCD, 0x10, 0x80)
        c.emit(0x32, 0x42, 0xC1)
        log_const(0x44)
        c.emit(0xFB)                              # ENASLT cleared IFF: EI

    # --- DD/FD-CB prefix case --------------------------------------------
    c.emit(0xDD, 0x21, *imm16(0xC120))   # LD IX,C120
    c.emit(0xDD, 0x36, 0x03, 0x5A)       # LD (IX+3),5A
    c.emit(0xFD, 0x21, *imm16(0xC121))   # LD IY,C121
    c.emit(0xFD, 0xCB, 0x03, 0xC6)       # SET 0,(IY+3) -> 01
    c.emit(0xDD, 0xCB, 0x03, 0xA6)       # RES 4,(IX+3) -> 4A
    c.emit(0xFD, 0xCB, 0x03, 0x06)       # RLC (IY+3) -> 02
    log_const(0xB0)

    # --- MEMPTR: BIT 0,(HL) takes X/Y from WZ set by LD A,(2800) / $2801 ---
    c.emit(0x21, 0x00, 0xC1)             # LD HL,C100
    c.emit(0x36, 0x00)                   # LD (HL),0 (no X/Y bits in operand)
    c.emit(0x3A, 0x00, 0x28)             # LD A,(2800): WZ = 2801 (high 28)
    c.emit(0xCB, 0x46)                   # BIT 0,(HL)
    c.emit(0xF5); c.emit(0xC1)           # PUSH AF; POP BC
    c.emit(0x79)                         # LD A,C
    c.emit(0xE6, 0x28)                   # AND 28: X/Y from WZ
    c.call("log_ev")                     # logs 0x28

    # --- Zilog Q: SCF/CCF X/Y depend on whether the previous instruction
    # computed flags; results stored at C150..C152 (0 or 0x28).
    for at, tail in ((0xC150, [0x37]),            # LD A,0; CP 28; SCF -> 0
                     (0xC151, [0x00, 0x37]),       # NOP resets Q -> 0x28
                     (0xC152, [0x00, 0x3F])):      # CCF after NOP -> 0x28
        c.emit(0x3E, 0x00); c.emit(0xFE, 0x28)      # LD A,0; CP 28 (F X/Y=28, Q=1)
        for b in tail: c.emit(b)
        c.emit(0xF5); c.emit(0xC1)                  # PUSH AF; POP BC (C=F, Q reset)
        c.emit(0x79); c.emit(0xE6, 0x28)            # LD A,C; AND 28
        c.emit(0x32, at & 0xFF, at >> 8)            # LD (C1xx),A
    # POP AF is not a flag-computing instruction: F=28, A=0 then SCF -> 28.
    c.emit(0x21, 0x28, 0x00); c.emit(0xE5); c.emit(0xF1)  # LD HL,0028; PUSH HL; POP AF
    c.emit(0x37); c.emit(0xF5); c.emit(0xC1)
    c.emit(0x79); c.emit(0xE6, 0x28); c.emit(0x32, 0x53, 0xC1)

    # --- HALT and PSG around the wait ------------------------------------
    if target == "msx":
        # AY: channel A volume 15 before HALT, 0 after
        c.emit(0x3E, 8); c.emit(0xD3, 0xA0); c.emit(0x3E, 0x0F); c.emit(0xD3, 0xA1)
    else:
        # SN76489: tone 0 period low/high, volume full before HALT
        for v in (0x80, 0x0F, 0x90):
            c.emit(0x3E, v); c.emit(0xD3, 0x7F)
    log_const(0x20)
    flags_exact()
    c.emit(0x76)                         # HALT
    log_const(0x21)
    if target == "msx":
        c.emit(0x3E, 8); c.emit(0xD3, 0xA0); c.emit(0x3E, 0x00); c.emit(0xD3, 0xA1)
    else:
        c.emit(0x3E, 0x9F); c.emit(0xD3, 0x7F)   # tone 0 volume off after wake
    if target == "gg":
        c.emit(0x3E, 0x00); c.emit(0xD3, 0x06)   # stereo register after wake
        c.emit(0xDB, 0x06); c.emit(0x32, 0x30, 0xC1)
        log_const(0x61)

    # --- exact one-instruction wait until just before VBlank frame 2 ------
    # (DJNZ $ leaves flags alone; frame deadlines fall inside these loops)
    for n in range(16 if target == "msx" else 17):
        c.emit(0x06, 0x00)                       # LD B,0 (256 laps)
        c.label(f"wait{n}")
        c.djnz(f"wait{n}")

    # --- interrupted block repeat ----------------------------------------
    c.emit(0x3E, 1); c.emit(0x32, 0xF2, 0xC0)    # flag = repeat
    log_const(0xC0)
    c.emit(0x3E, 1); c.emit(0x32, 0xF4, 0xC0)    # pass counter C0F4 = 1
    c.label("rep_outer")
    c.emit(0x21, *imm16(SRC_ADDR[target]))       # LD HL,ROM source
    c.emit(0x11, *imm16(0xC200))                 # LD DE,C200
    c.emit(0x01, *imm16(0x0100))                 # LD BC,256
    c.emit(0xED, 0xB0)                           # LDIR (interrupted)
    c.emit(0x21, 0xF4, 0xC0); c.emit(0x35)       # DEC (C0F4)
    c.jr("rep_outer", cc=0)                      # JR NZ
    c.emit(0x3E, 0); c.emit(0x32, 0xF2, 0xC0)    # flag = 0
    log_const(0xC1)

    # --- modified return stack -------------------------------------------
    c.call("sub_mod")
    c.emit(0x3E, 0xEE); c.call("log_ev")         # must be skipped
    c.label("alt_return")
    log_const(0x30)

    # --- SMS line interrupt case: enable line IE at line 50 and wait -----
    if target == "sms":
        c.emit(0x3E, 0x36); c.emit(0xD3, 0xBF)
        c.emit(0x3E, 0x80); c.emit(0xD3, 0xBF)   # reg0 = line IE
        log_const(0xD0)
        flags_exact()
        c.emit(0x76)                             # HALT until line IRQ
        log_const(0xD1)

    # --- done: final idle ------------------------------------------------
    log_const(0xF0)
    scrub_stack()
    flags_exact()
    c.emit(0xF3)                                 # DI
    c.label("idle")
    c.emit(0x18, 0xFE)                           # JR idle

    # log helper subroutine
    c.label("log_ev")
    c.emit(0xF5)                                 # PUSH AF
    c.emit(0xE5)                                 # PUSH HL
    c.emit(0x2A, 0xF0, 0xC0)                     # LD HL,(C0F0)
    c.emit(0x77)                                 # LD (HL),A
    c.emit(0x23)                                 # INC HL
    c.emit(0x22, 0xF0, 0xC0)                     # LD (C0F0),HL
    c.emit(0xE1)                                 # POP HL
    c.emit(0xF1)                                 # POP AF
    c.emit(0xC9)                                 # RET

    # modified return stack subroutine
    c.label("sub_mod")
    ld_hl_label("alt_return")
    c.emit(0xE3)                                 # EX (SP),HL
    c.emit(0xC9)                                 # RET (to alt_return)

    # MSX interrupt hook lives in the main region (BIOS calls H.TIMI)
    if target == "msx":
        c.label("isr")
        c.emit(0xF5); c.emit(0xE5)               # PUSH AF; PUSH HL
        c.emit(0x3E, 0x22); c.emit(0x32, 0x80, 0xC1)  # C180 = 0x22
        c.emit(0x3A, 0xF2, 0xC0)                 # A = flag
        c.emit(0x87)                             # ADD A,A -> 0/2
        c.emit(0xF6, 0x81)                       # OR 0x81: 0x81/0x83
        c.emit(0x2A, 0xF0, 0xC0)                 # LD HL,(C0F0)
        c.emit(0x77); c.emit(0x23); c.emit(0x22, 0xF0, 0xC0)
        c.emit(0x21, 0xF8, 0xC0); c.emit(0x34)   # INC (C0F8)
        c.emit(0xE1); c.emit(0xF1)               # POP HL; POP AF
        c.emit(0xC9)                             # RET (BIOS handler restores)

    # Sega/Master System/GG interrupt handler at $0038
    if target != "msx":
        h = f.isr
        h.emit(0xF5); h.emit(0xC5); h.emit(0xD5); h.emit(0xE5)
        h.emit(0x3E, 0x22); h.emit(0x32, 0x80, 0xC1)
        h.emit(0xDB, 0xBF)                       # IN A,(VDP status)
        h.emit(0x4F)                             # LD C,A
        h.emit(0x3A, 0xF2, 0xC0)
        h.emit(0x87)                             # ADD A,A
        h.emit(0xF6, 0x80)                       # base event
        h.emit(0x47)                             # LD B,A
        h.emit(0x79)                             # LD A,C
        h.emit(0xE6, 0x80)                       # bit 7 = vblank
        h.emit(0x28, 0x01)                       # JR Z,+1 (skip INC B)
        h.emit(0x04)                             # INC B
        # log B inline: HL,(C0F0) <- B
        h.emit(0x2A, 0xF0, 0xC0)
        h.emit(0x70)                             # LD (HL),B
        h.emit(0x23)
        h.emit(0x22, 0xF0, 0xC0)
        h.emit(0x21, 0xF8, 0xC0); h.emit(0x34)   # INC (C0F8)
        if target == "gg":
            h.emit(0xDB, 0x00)                   # IN A,(START port)
            h.emit(0xE6, 0x80)
            h.emit(0x20, 0x0A)                   # JR NZ,+10 (not held)
            h.emit(0x3E, 0x50)
            h.emit(0x2A, 0xF0, 0xC0)
            h.emit(0x77); h.emit(0x23); h.emit(0x22, 0xF0, 0xC0)
        h.emit(0xE1); h.emit(0xD1); h.emit(0xC1); h.emit(0xF1)
        h.emit(0xFB)                             # EI
        h.emit(0xED, 0x4D)                       # RETI
        h.resolve()

    # bank / cartridge routines
    if target in ("sms", "gg"):
        b1, _ = f.banks[0]
        b1.emit(0x3E, 0x11); b1.emit(0xC9); b1.resolve()
        b2, _ = f.banks[1]
        b2.emit(0x3E, 0x22); b2.emit(0xC9); b2.resolve()
    elif target == "msx":
        ba, _, _ = f.banks[0]
        ba.emit(0x3E, 0xA1); ba.emit(0xC9); ba.resolve()
        bb, _, _ = f.banks[1]
        bb.emit(0x3E, 0xB2); bb.emit(0xC9); bb.resolve()

    c.resolve()
    if f.vec is not None:
        f.vec.emit(0xC3, *imm16(f.entry_pc))
        f.vec.resolve()
    return f, c


def fixture_coverage(f):
    rows = []
    target = f.target
    regions = [(f.main, 0)]
    if f.vec is not None:
        regions.append((f.vec, 0))
    if f.isr is not None:
        regions.append((f.isr, 0))
    for entry in f.banks:
        regions.append((entry[0], entry[1]))
    for code, page in regions:
        for pc, off, data in code.starts:
            if target == "sg1000":
                bank = off >> 14
                field = off & 0x3FFF
                ctx = 0
                loc = pc
            elif target in ("sms", "gg"):
                bank = off >> 14
                low = off & 0x3FFF
                field = (0x4000 if bank else 0) | low
                ctx = page if page else 0
                loc = ((page << 16) | pc) if page else pc
            else:  # MSX ASCII16 mapper, 8 KiB units
                bank = off >> 14
                field = off & 0x3FFF
                unit = off >> 13
                ctx = unit
                loc = (unit << 16) | pc
            rows.append(f"{bank:02x} {field:04x} 21 1 @{pc:04x} ~{ctx:06x}")
            rows.append(f"# entry {loc:x}")
    return rows


def run_mode(target, host, rom, frames, mode, work, tag, extra=()):
    ram = work / f"{tag}_{mode}.ram"
    wav = work / f"{tag}_{mode}.wav"
    args = [host, "--frames", str(frames), "--wav", str(wav)]
    if target in ("sg1000", "msx"):
        args += ["--ram-out", str(ram)]
    else:
        args += ["--ram-rom-out", str(ram)]
    args += list(extra)
    if mode == "interp":
        args.append("--interp")
    out = run(*args)
    ram_bytes = ram.read_bytes() if ram.is_file() else b""
    wav_bytes = wav.read_bytes() if wav.is_file() else b""
    return summary(target, out), ram_bytes, wav_bytes, out


def check_target(cli, target, work):
    work = Path(work) / target
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    f, c = build_fixture(target)
    rom = work / ("rom.mx1" if target == "msx" else f"rom.{target}")
    rom.write_bytes(bytes(f.rom))
    cov = work / "full.cov"
    cov.write_text(f.header + "\n".join(fixture_coverage(f)) + "\n")
    extra = ["--msx-mapper", "ascii16"] if target == "msx" else []
    precise, rep_p, _ = build_project(cli, "msx" if target == "msx" else target,
                                      "desktop", rom, work / "precise", [cov],
                                      ["--meta-precise"] + extra)
    fast, rep_f, _ = build_project(cli, "msx" if target == "msx" else target,
                                   "desktop", rom, work / "fast", [cov], extra)
    assert "compiled" in rep_p and "compiled" in rep_f, (rep_p, rep_f)
    host_extra = ["--input", "2:64:4"] if target == "gg" else []
    for frames in DEADLINES:
        results = {}
        for mode, host in (("interp", precise), ("precise", precise), ("fast", fast)):
            state, ram, wav, out = run_mode(target, host, rom, frames, mode, work,
                                           f"f{frames}", host_extra)
            if state is None:
                raise AssertionError(f"{target} f{frames} {mode}: bad output\n{out}")
            results[mode] = (state, ram, wav, out)
        base = results["interp"]
        if target == "sg1000":
            assert all(r[0][3] == "0" for r in results.values()), (target, "out_mismatch")
        for mode in ("precise", "fast"):
            if results[mode][0] != base[0] or results[mode][1] != base[1] or results[mode][2] != base[2]:
                print(f"{target} f{frames} {mode} mismatch")
                for label, got in (("interp", base), (mode, results[mode])):
                    print(label, got[0])
                    r = got[1]
                    if r:
                        ptr = r[0xF0] | (r[0xF1] << 8)
                        print(" log", list(r[0: max(0, min(len(r), ptr - 0xC000))]))
                raise AssertionError(f"{target} f{frames}: {mode} != interp")

    # inspect the final deadline event log and RAM assertions
    ram = results["fast"][1]
    ptr = ram[0xF0] | (ram[0xF1] << 8)
    log = list(ram[0:ptr - 0xC000])
    def has(x):
        return x in log
    def irq_positions():
        return [i for i, v in enumerate(log) if 0x80 <= v <= 0x83]
    # EI delay: marker A1, one IRQ, then A2; the read after EI got 0x11
    i1, i2 = log.index(0xA1), log.index(0xA2)
    assert any(i1 < i < i2 for i in irq_positions()), (target, log)
    assert ram[0x101] == 0x11, (target, "EI delay read", ram[0x101])
    # HALT: marker 0x20, IRQ wake, marker 0x21
    h1, h2 = log.index(0x20), log.index(0x21)
    assert any(h1 < i < h2 for i in irq_positions()), (target, log)
    # DD/FD-CB values
    assert ram[0x123] == 0x4A and ram[0x124] == 0x02, (target, ram[0x123], ram[0x124])
    assert has(0xB0)
    assert has(0x28), (target, "MEMPTR BIT (HL) X/Y", log)
    assert ram[0x150] == 0x00 and ram[0x151] == 0x28 and ram[0x152] == 0x28 and ram[0x153] == 0x28, (
        target, "SCF/CCF Q flags", ram[0x150:0x154])
    # interrupted repeat: an IRQ with the repeat flag (bit 1 set), data copied
    assert 0x83 in log, (target, "no repeat VBlank IRQ in log", log)
    assert ram[0x200] == pattern(0) and ram[0x2FF] == pattern(255), target
    assert log.index(0xC0) < log.index(0x83) < log.index(0xC1)
    # modified return stack
    assert not has(0xEE) and has(0x30), (target, "modified return stack", log)
    if target == "sms":
        assert ram[0x110] == 0x11 and ram[0x111] == 0x22, (ram[0x110], ram[0x111])
        assert 0x80 in log and 0x81 in log, (target, "line/vblank IRQ", log)
        assert log.index(0xD0) < log.index(0x80) < log.index(0xD1), (target, log)
    elif target == "gg":
        assert ram[0x110] == 0x11 and ram[0x111] == 0x22 and ram[0x112] == 0x3E, (
            ram[0x110], ram[0x111], ram[0x112])
        assert has(0x50), (target, "no Start event", log)
        assert ram[0x130] == 0x00, (target, "stereo readback", ram[0x130])
        assert has(0x60) and has(0x61), log
        assert log.index(0x60) < log.index(0x20) < log.index(0x21) < log.index(0x61), (target, log)
        assert all(v in (0x81, 0x83) for v in log if 0x80 <= v <= 0x83), log
    elif target == "msx":
        assert ram[0x140] == 0xA1 and ram[0x141] == 0xB2 and ram[0x142] == 0xA1, (
            ram[0x140], ram[0x141], ram[0x142])
        assert ram[0x114] == ram[0x115], (target, "BIOS slot register", ram[0x114], ram[0x115])
        assert all(v in (0x81, 0x83) for v in log if 0x80 <= v <= 0x83), log
    # PSG/AY sound before HALT, silence after the post-wake volume write(s)
    with wave.open(io.BytesIO(results["fast"][2]), "rb") as w:
        samples = w.readframes(w.getnframes())
    assert len(samples) > 800, (target, len(samples))
    assert any(v != 128 for v in samples[:800]), (target, "no tone before HALT")
    assert all(v == 128 for v in samples[-400:]), (target, "not muted after HALT wake")
    print(f"{target}: ok; events {len(log)}: {bytes(log[:24]).hex()}"
          f"{'...' if len(log) > 24 else ''}; states equal at frames {DEADLINES}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cli")
    ap.add_argument("targets", nargs="*", default=list(TARGETS))
    ap.add_argument("--work")
    a = ap.parse_args()
    if a.work is None:
        root = os.environ.get("TMPDIR") or None
        work = Path(tempfile.mkdtemp(prefix="z80_fidelity_", dir=root))
    else:
        work = Path(a.work)
    try:
        for target in (a.targets or TARGETS):
            check_target(a.cli, target, work)
    finally:
        if not a.work:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()
