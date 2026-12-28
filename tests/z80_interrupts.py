#!/usr/bin/env python3
"""Synthetic SG-1000 NMI cases across interpreter, precise and fast builds:
NMI during HALT, during a repeating LDIR, and just after EI (the frame
boundary falls inside EI, so the NMI must be taken before the following
instruction).  The pause button raises the NMI through the host input script.
"""
from __future__ import annotations
import argparse
import os
import shutil
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from z80_diff import Code, build_project, run, summary, imm16  # noqa: E402

HEADER = "# deepeel sg1000 coverage v1: bank offset flags hits @address ~context\n# cart-ram\n"
ENTRY = 0x100


def coverage(codes):
    rows = []
    for code in codes:
        for pc, off, _data in code.starts:
            rows.append(f"{off >> 14:02x} {off & 0x3fff:04x} 21 1 @{pc:04x} ~000000")
            rows.append(f"# entry {pc:x}")
    return HEADER + "\n".join(rows) + "\n"


def make_irq_scenario(name):
    rom = bytearray([0xFF] * 0x4000)
    entry = 0x2800 if name == "block" else ENTRY
    if name == "block":
        for i in range(0x1000):
            rom[0x3000 + i] = (i * 37 + 11) & 0xFF
    vec = Code(rom, 0, 0)
    irq = Code(rom, 0x38, 0x38)
    main = Code(rom, entry, entry)
    helper = Code(rom, 0x900, 0x900)
    c = main
    c.emit(0xF3); c.emit(0xED, 0x56)                       # DI; IM 1
    c.emit(0x31, *imm16(0xC3F0))
    c.emit(0x21, 0x00, 0xC0); c.emit(0x22, 0xF0, 0xC0)     # log ptr C000
    # enable the SG-1000 VDP VBlank interrupt (R1 bit 5)
    c.emit(0x3E, 0x20); c.emit(0xD3, 0xBF)
    c.emit(0x3E, 0x81); c.emit(0xD3, 0xBF)
    if name in ("ldai", "ldar"):
        if name == "ldai":
            c.emit(0x3E, 0x42); c.emit(0xED, 0x47)         # LD A,42h; LD I,A
        c.emit(0x01, *imm16(1800))                         # delay across VBlank (43 776)
        c.label("delay")
        c.emit(0x0B); c.emit(0x78); c.emit(0xB1)
        c.jr("delay", cc=0)
        c.emit(0xFB)                                       # EI
        c.emit(0xED, 0x57 if name == "ldai" else 0x5F)     # LD A,I / LD A,R
        c.emit(0x32, 0x00, 0xC1)                           # LD (C100),A
        c.emit(0x3E, 0x50); c.emit(0xCD, *imm16(0x900))
        mask = 0x04                                        # P/V
    else: # block: LDIR interrupted by the VBlank IRQ between iterations
        c.emit(0xFB)                                       # EI
        c.emit(0x21, 0x00, 0x30)                           # source $3000 (ROM)
        c.emit(0x11, 0x00, 0x90)                           # destination $9000 (cart RAM)
        c.emit(0x01, 0x00, 0x10)                           # 4096 bytes
        ldir_pc = c.emit(0xED, 0xB0)
        c.emit(0xF3)                                       # DI
        c.emit(0x3A, 0xFF, 0x9F); c.emit(0x32, 0x00, 0xC3) # last byte -> C300
        c.emit(0x3E, 0x99); c.emit(0xCD, *imm16(0x900))
        mask = 0x28                                        # X/Y = PC.13 / PC.11
    c.label("idle"); c.emit(0x18, 0xFE)
    c.resolve()
    # log_a helper
    helper.emit(0xE5); helper.emit(0x2A, 0xF0, 0xC0)
    helper.emit(0x77); helper.emit(0x23); helper.emit(0x22, 0xF0, 0xC0)
    helper.emit(0xE1); helper.emit(0xC9); helper.resolve()
    # IRQ handler at $0038: log marker 81h, then original F & mask, clear VDP
    irq.emit(0xE5); irq.emit(0xD5); irq.emit(0xC5); irq.emit(0xF5) # push HL,DE,BC,AF
    irq.emit(0xE1); irq.emit(0xE5)                                 # POP HL (HL=AF); PUSH HL
    irq.emit(0x3E, 0x81); irq.emit(0xCD, *imm16(0x900))
    irq.emit(0x7D)                                                 # LD A,L (F)
    irq.emit(0xE6, mask)
    irq.emit(0xCD, *imm16(0x900))
    irq.emit(0xDB, 0xBF)                                           # IN A,(BF) clear status
    irq.emit(0xF1); irq.emit(0xC1); irq.emit(0xD1); irq.emit(0xE1) # POP AF,BC,DE,HL
    irq.emit(0xFB); irq.emit(0xED, 0x4D)                           # EI; RETI
    irq.resolve()
    vec.emit(0xC3, *imm16(entry)); vec.resolve()
    xy = (ldir_pc >> 8) & 0x28 if name == "block" else 0
    return rom, coverage([vec, irq, main, helper]), xy


def make_scenario(name):
    rom = bytearray([0xFF] * 0x4000)
    if name == "repeat":
        for i in range(0x1000):
            rom[0x2000 + i] = (i * 37 + 11) & 0xFF
    vec = Code(rom, 0, 0)
    nmi = Code(rom, 0x66, 0x66)
    main = Code(rom, ENTRY, ENTRY)
    helper = Code(rom, 0x900, 0x900)
    log77 = Code(rom, 0x950, 0x950)
    c = main

    # setup: DI, IM 1, SP, log pointer at C0F0 -> C000
    c.emit(0xF3)
    c.emit(0xED, 0x56)
    c.emit(0x31, *imm16(0xC3F0))
    c.emit(0x21, 0x00, 0xC0)
    c.emit(0x22, 0xF0, 0xC0)

    def log_const(value):
        c.emit(0x3E, value)
        c.emit(0xCD, *imm16(0x900))

    if name == "halt":
        log_const(0x10)
        c.emit(0x76)                      # HALT, woken by the NMI
        log_const(0x11)
        log_const(0x12)
    elif name == "repeat":
        log_const(0x20)
        c.emit(0x21, 0x00, 0x20)          # source $2000 (ROM)
        c.emit(0x11, 0x00, 0x90)          # destination $9000 (cartridge RAM)
        c.emit(0x01, 0x00, 0x10)          # 4096 bytes (spans the frame-1 end)
        c.emit(0xED, 0xB0)                # LDIR
        c.emit(0x3A, 0xFF, 0x9F)          # LD A,($9FFF): last copied byte
        c.emit(0x32, 0x00, 0xC3)          # LD ($C300),A
        log_const(0x21)
    elif name == "ei":
        # 84 T-states of setup, then 59649 T of delay: EI starts at cycle
        # 59733, 3 T before the frame-1 end (59736), so the frame event falls
        # inside EI and the NMI must run before the instruction after it.
        c.emit(0x3E, 0x30)
        c.emit(0x77)                      # LD (HL),A
        c.emit(0x23)                      # INC HL
        c.emit(0x22, 0xF0, 0xC0)
        c.emit(0x01, *imm16(2294))
        c.label("delay")
        c.emit(0x0B)                      # DEC BC
        c.emit(0x78)                      # LD A,B
        c.emit(0xB1)                      # OR C
        c.jr("delay", cc=0)               # JR NZ,delay
        c.emit(0xFB)                      # EI: frame end arrives in this instruction
        c.emit(0xCD, *imm16(0x950))       # must run after the NMI handler
    c.label("idle")
    c.emit(0x18, 0xFE)
    c.resolve()

    # log_a: append A to the log at (C0F0), preserving HL and flags
    helper.emit(0xE5)                     # PUSH HL
    helper.emit(0x2A, 0xF0, 0xC0)         # LD HL,(C0F0)
    helper.emit(0x77)                     # LD (HL),A
    helper.emit(0x23)                     # INC HL
    helper.emit(0x22, 0xF0, 0xC0)         # LD (C0F0),HL
    helper.emit(0xE1)                     # POP HL
    helper.emit(0xC9)                     # RET
    helper.resolve()

    # log77: append 0x77 (used as the instruction right after EI)
    log77.emit(0x3E, 0x77)
    log77.emit(0xCD, *imm16(0x900))
    log77.emit(0xC9)
    log77.resolve()

    # NMI handler at $0066: log 0x66, return with RETN
    nmi.emit(0xF5)                        # PUSH AF
    nmi.emit(0xC5)                        # PUSH BC
    nmi.emit(0xD5)                        # PUSH DE
    nmi.emit(0xE5)                        # PUSH HL
    nmi.emit(0x3E, 0x66)
    nmi.emit(0xCD, *imm16(0x900))
    nmi.emit(0xE1)                        # POP HL
    nmi.emit(0xD1)                        # POP DE
    nmi.emit(0xC1)                        # POP BC
    nmi.emit(0xF1)                        # POP AF
    nmi.emit(0xED, 0x45)                  # RETN
    nmi.resolve()

    vec.emit(0xC3, *imm16(ENTRY))
    vec.resolve()
    return rom, coverage([vec, nmi, main, helper, log77])


def expected_log(name):
    return { "halt": [0x10, 0x66, 0x11, 0x12],
             "repeat": [0x20, 0x66, 0x21],
             "ei": [0x30, 0x66, 0x77] }[name]


def check(cli, work, name):
    work = Path(work) / name
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    if name in ("ldai", "ldar", "block"):
        rom, cov_text, xy = make_irq_scenario(name)
    else:
        rom, cov_text = make_scenario(name)
    rom_path = work / "rom.sg1000"
    rom_path.write_bytes(rom)
    cov = work / "full.cov"
    cov.write_text(cov_text)
    frames = 4 if name == "repeat" else 1 if name in ("ldai", "ldar") else 2
    precise, _, _ = build_project(cli, "sg1000", "desktop", rom_path, work / "precise",
                                  [cov], ["--meta-precise"])
    fast, _, _ = build_project(cli, "sg1000", "desktop", rom_path, work / "fast", [cov])
    results = {}
    for mode, host in (("interp", precise), ("precise", precise), ("fast", fast)):
        out = work / f"{mode}.ram"
        args = [host, "--frames", str(frames), "--no-render", "--ram-out", str(out)]
        if name not in ("ldai", "ldar", "block"):
            args += ["--pause-frame", "1"]
        if mode == "interp":
            args.append("--interp")
        text = run(*args)
        results[mode] = (summary("sg1000", text), out.read_bytes(), text)
    base = results["interp"]
    for mode in ("precise", "fast"):
        got = results[mode]
        if got[0] != base[0] or got[1] != base[1]:
            raise AssertionError(f"{name}: {mode} != interp\n{got[2]}\n{base[2]}")
    ram = base[1]
    ptr = ram[0xF0] | ram[0xF1] << 8
    log = list(ram[:ptr - 0xC000])
    if name in ("ldai", "ldar", "block"):
        want = [0x81, 0x04 if False else (0x00 if name == "ldai" else 0x00), 0x50]
        if name == "block": want = [0x81, xy, 0x99]
        assert log == want, (name, log, want)
        if name == "ldai":
            assert ram[0x100] == 0x42, ("LD A,I value", ram[0x100])
        if name == "block":
            exp = (0xFFF * 37 + 11) & 0xFF
            assert ram[0x300] == exp, ("LDIR last byte", ram[0x300], exp)
    else:
        want = expected_log(name)
        assert log == want, (name, log, want)
    if name == "repeat":
        # the LDIR copied 4096 bytes into cartridge RAM; $C300 holds $9FFF
        # (source offset $FFF), proving the last byte landed after the NMI.
        exp = (0xFFF * 37 + 11) & 0xFF
        assert ram[0x300] == exp, ("LDIR destination mismatch", ram[0x300], exp)
    print(f"{name}: ok; log {bytes(log).hex()}; states equal")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cli")
    ap.add_argument("scenarios", nargs="*", default=["halt", "repeat", "ei", "ldai", "ldar", "block"])
    ap.add_argument("--work")
    a = ap.parse_args()
    if a.work is None:
        import tempfile
        root = os.environ.get("TMPDIR") or None
        work = tempfile.mkdtemp(prefix="z80_interrupts_", dir=root)
        cleanup = True
    else:
        work = a.work
        cleanup = False
    try:
        for name in a.scenarios:
            check(a.cli, work, name)
    finally:
        if cleanup:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()
