#!/usr/bin/env python3
"""Generated-code checks for the I-flag interrupt poll override.

CLI/SEI/PLP have a different poll on the next instruction depending on the
old and new I flag.  The native emitter must only leave the region when an
IRQ is actually pending, and must not leave a stale irq_poll behind when no
IRQ line is asserted.  Synthetic cartridges drive the interpreter, precise
and fast generated builds through the CPU probe with an injected IRQ line:

  cli_pending     CLI with I=1 and IRQ pending: one instruction runs before
                  the IRQ handler sees the log;
  cli_no_irq      CLI with no IRQ line: no handler, no stale poll;
  plp_pending     PLP clearing I with IRQ pending: same one-instruction delay;
  plp_no_irq      PLP changing I with no IRQ line;
  sei_no_irq      SEI with old I=0 and line off, then line asserted while
                  I=1: the IRQ must stay masked (no stale allow poll).

Usage: nes_irq_flags.py M0RECOMP [--work DIR]
"""
from __future__ import annotations

import argparse
import re
import shutil
import struct
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from nes_diff import Asm, IMPLIED, OPS  # noqa: E402
from nes_probe import (build_project, compile_probe, parse_state, probe_run,
                       same_state)  # noqa: E402

IRQ = 0x9000


def make_rom(build):
    data = bytearray([0xEA]) * (2 * 0x4000)
    a = Asm(data, 0, 0x8000)
    a.label("reset")
    build(a)
    a.label("idle")
    a.raw(OPS["jmp"]["abs"], 0, 0)
    idle_at = a.offset + a.pos - 2
    a.fixups.append(("abs16", idle_at, "idle"))
    a.label("nmi")
    a.raw(IMPLIED["rti"])
    a.resolve()
    # IRQ handler at $9000 logs what the main loop had executed first
    handler = bytes([
        IMPLIED["pha"],
        OPS["lda"]["abs"], 0x00, 0x06,
        OPS["sta"]["abs"], 0x10, 0x06,
        OPS["lda"]["abs"], 0x01, 0x06,
        OPS["sta"]["abs"], 0x11, 0x06,
        OPS["inc"]["abs"], 0x02, 0x06,
        IMPLIED["pla"], IMPLIED["rti"],
    ])
    data[0x1000:0x1000 + len(handler)] = handler
    for addr, name in ((0xFFFA, "nmi"), (0xFFFC, "reset")):
        at = addr - 0x8000
        struct.pack_into("<H", data, at, a.labels[name])
    struct.pack_into("<H", data, 0xFFFE - 0x8000, 0x9000)
    header = bytes([0x4E, 0x45, 0x53, 0x1A, 2, 1, 0, 0] + [0] * 8)
    return header + bytes(data) + bytes(8192), a.labels["idle"]


def emit_inc(a, at):
    a.raw(OPS["inc"]["abs"], at & 0xFF, at >> 8)


def emit_status_case(a, op):
    if op == "plp":
        a.raw(OPS["lda"]["imm"], 0x20)  # P with I clear
        a.raw(IMPLIED["pha"])
        a.raw(0x28)                     # PLP
    elif op == "cli":
        a.raw(0x58)
    elif op == "sei":
        a.raw(0x58)                     # CLI: old I=1 -> 0, line off
        a.raw(0x78)                     # SEI: old I=0 -> 1, line off
    else:
        raise ValueError(op)


def scenario(name):
    def build(a):
        if name in ("cli_pending", "cli_no_irq"):
            emit_status_case(a, "cli")
        elif name in ("plp_pending", "plp_no_irq"):
            emit_status_case(a, "plp")
        elif name == "sei_no_irq":
            emit_status_case(a, "sei")
            for _ in range(40):
                a.raw(IMPLIED["nop"])
        else:
            raise ValueError(name)
        if name != "sei_no_irq":
            emit_inc(a, 0x0600)
            emit_inc(a, 0x0601)

    rom, idle = make_rom(build)
    if name in ("cli_pending", "plp_pending"):
        args = ["--irq-line", "1", "--clear-irq-pc", f"0x{IRQ:x}"]
        expected = {0x600: 1, 0x601: 1, 0x602: 1, 0x610: 1, 0x611: 0}
    elif name in ("cli_no_irq", "plp_no_irq"):
        args = ["--irq-line", "0"]
        expected = {0x600: 1, 0x601: 1, 0x602: 0, 0x610: 0, 0x611: 0}
    elif name == "sei_no_irq":
        args = ["--irq-line", "0", "--irq-line-at", str(40)]
        expected = {0x602: 0}
    else:
        raise ValueError(name)
    args += ["--slice", "1", "--stop-pc", f"0x{idle:x}"]
    return rom, args, expected


def run_case(cli, work: Path, name):
    rom_bytes, args, expected = scenario(name)
    cw = work / name
    cw.mkdir(parents=True, exist_ok=True)
    rom = cw / "case.nes"
    rom.write_bytes(rom_bytes)
    src_i, _ = build_project(cli, rom, cw / "interp", (), ("--nes-interp",))
    exe_i = compile_probe(src_i, cw / "probe_interp", native=False)
    cov = cw / "full.cov"
    ram_i = cw / "ram_interp.bin"
    out_i = probe_run(exe_i, 400, "--coverage", cov, "--ram", ram_i, *args)
    si = parse_state(out_i)
    ri = ram_i.read_bytes()
    for addr, val in expected.items():
        if ri[addr] != val:
            raise AssertionError(f"{name}/interp: RAM ${addr:04x}={ri[addr]:02x}, want {val:02x}\n{out_i}")
    for tag, extra in (("precise", ("--meta-precise",)), ("fast", ())):
        src, report = build_project(cli, rom, cw / tag, (cov,), extra)
        if not re.search(r"instructions:\s+[1-9]\d* compiled", report):
            raise AssertionError(f"{name}/{tag}: nothing compiled\n{report}")
        exe = compile_probe(src, cw / f"probe_{tag}", native=True)
        ram_n = cw / f"ram_{tag}.bin"
        out_n = probe_run(exe, 400, "--ram", ram_n, *args)
        sn = parse_state(out_n)
        rn = ram_n.read_bytes()
        if not same_state(sn, si) or rn != ri:
            raise AssertionError(f"{name}/{tag}: differs from interpreter\n{out_n}\n{out_i}")
        for addr, val in expected.items():
            if rn[addr] != val:
                raise AssertionError(f"{name}/{tag}: RAM ${addr:04x}={rn[addr]:02x}, want {val:02x}")
        if sn["calls"] == 0:
            raise AssertionError(f"{name}/{tag}: no generated call\n{out_n}")
    print(f"nes irq flags {name}: ok pc=${si['pc']:04x} cycles={si['cycles']}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cli")
    ap.add_argument("--work")
    a = ap.parse_args()
    cli = Path(a.cli).resolve()
    work = Path(a.work) if a.work else Path.cwd() / "nes_irq_flags"
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    for name in ("cli_pending", "cli_no_irq", "plp_pending", "plp_no_irq", "sei_no_irq"):
        run_case(cli, work, name)
    print("nes irq flags: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
