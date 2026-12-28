#!/usr/bin/env python3
"""Z3bis checks: patched operands decode live bytes, and Mega Drive RAM code
runs through its 2000-3FFF mirror without interpreter misses.

Synthetic fixtures only.  Run under the build harness so compilers wait for
the shared machine and generated projects stay under TMPDIR.
"""
from __future__ import annotations

import argparse
import re
import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from z80_diff import build_md_rom, build_project, run, summary, write_cov  # noqa: E402


def ram_line(pc: int, data: bytes, flags: int = 0x21) -> str:
    ctx = (1 << 63) | ((len(data) & 7) << 32)
    for k, b in enumerate(data):
        ctx |= b << (8 * k)
    return f"00 {pc & 0xffff:04x} {flags:x} 1 @{pc & 0xffff:04x} ~{ctx:016x}"


def patched_sg1000(cli: str, work: Path) -> None:
    """The routine at C100 gets its immediate rewritten; four observed
    variants make it a dynamic-operand region.  Native must match --interp
    and produce 11,22,33,44 in RAM."""
    img = bytearray([0xFF]) * 0x4000
    img[0:3] = bytes([0xC3, 0x00, 0x01])  # JP 0100
    c = bytearray()
    def emit(*b: int) -> None:
        c.extend(b)
    emit(0xF3)                    # DI
    emit(0x31, 0x00, 0xDF)        # LD SP,DF00
    emit(0x21, 0x00, 0xC1)        # LD HL,C100
    emit(0x36, 0x3E)              # LD (HL),3E
    emit(0x23)                    # INC HL
    emit(0x36, 0x11)              # LD (HL),11
    emit(0x23)
    emit(0x36, 0xC9)              # LD (HL),C9
    emit(0xCD, 0x00, 0xC1)        # CALL C100 -> 11
    emit(0x32, 0xFF, 0xC1)        # LD (C1FF),A
    for val, out in ((0x22, 0xC200), (0x33, 0xC201), (0x44, 0xC202)):
        emit(0x3E, val)           # LD A,val
        emit(0x32, 0x01, 0xC1)    # LD (C101),A (patch operand)
        emit(0xCD, 0x00, 0xC1)    # CALL C100
        emit(0x32, out & 0xFF, out >> 8)  # LD (out),A
    emit(0x18, 0xFE)              # JR $
    img[0x100:0x100 + len(c)] = c
    rom = work / "patched.sg"
    rom.write_bytes(img)
    header = "# deepeel sg1000 coverage v1: bank offset flags hits @address ~context\n"
    rows = [ram_line(0xC100, bytes((0x3E, v, 0xC9))) for v in (0x11, 0x22, 0x33, 0x44)]
    cov = write_cov(work / "patched.cov", header, rows)
    exe, report, src = build_project(cli, "sg1000", "desktop", rom, work / "patched", [cov])
    assert re.search(r"z80 RAM:\s+1 compiled in 1 regions; patched 1, omitted variants 3, omitted pages 0", report), report
    zfile = src.parent / "src" / "sg_z80_ram.c"
    assert "sg_ram_op(0xc100)" in zfile.read_text(), zfile
    ram_n, ram_i = work / "native.ram", work / "interp.ram"
    out_n = run(exe, "--frames", "2", "--no-render", "--ram-out", str(ram_n))
    out_i = run(exe, "--frames", "2", "--no-render", "--interp", "--ram-out", str(ram_i))
    assert summary("sg1000", out_n) == summary("sg1000", out_i), (out_n, out_i)
    assert ram_n.read_bytes() == ram_i.read_bytes()
    ram = ram_n.read_bytes()
    assert (ram[0x1FF], ram[0x200], ram[0x201], ram[0x202]) == (0x11, 0x22, 0x33, 0x44), (
        ram[0x1FF:0x203].hex())


def md_mirror(cli: str, work: Path) -> None:
    """Z80 code uploaded at 0800 is reached through the 2800 mirror."""
    img = bytearray(0x0F00)
    img[0x100:0x103] = bytes((0xC3, 0x00, 0x28))  # JP 2800 (mirror of 0800)
    img[0x0800:0x0807] = bytes((0x3E, 0x5A, 0x32, 0x00, 0x1F, 0x18, 0xFE))  # LD A,5A; LD (1F00),A; JR $
    rom = work / "mirror.md"
    rom.write_bytes(build_md_rom(bytes(img)))
    plain, _, _ = build_project(cli, "megadrive", "pc", rom, work / "plain", [])
    auto = work / "auto.cov"
    p = run(plain, "--frames", "2", "--no-render", "--coverage", str(auto))
    rows = [l for l in auto.read_text().splitlines() if l and not l.startswith("#")]
    assert any(re.search(r"@2800\b", l) and re.search(r"~[89a-f]", l) for l in rows), rows[:8]
    exe, report, src = build_project(cli, "megadrive", "pc", rom, work / "full", [auto])
    assert "Z80 instructions" in report, report
    generated = (work / "full" / "src" / "md_full_z80.c").read_text()
    assert "case 0x2800:" in generated and "case 0x0800:" in generated, report
    out_n = run(exe, "--frames", "2", "--no-render")
    out_i = run(exe, "--frames", "2", "--no-render", "--interp")
    assert summary("megadrive", out_n) == summary("megadrive", out_i), (out_n, out_i)
    miss = work / "miss.cov"
    Path(miss).unlink(missing_ok=True)
    run(exe, "--frames", "2", "--no-render", env={"M0_COVERAGE": str(miss)})
    miss_rows = [l for l in miss.read_text().splitlines() if l and not l.startswith("#")] if miss.is_file() else []
    assert not any(re.search(r"~[89a-f][0-9a-fA-F]*", l) for l in miss_rows), miss_rows[:4]
    print("z80 ram code: patched operands and Mega Drive mirror ok")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("cli")
    ap.add_argument("--work", required=True)
    a = ap.parse_args()
    work = Path(a.work)
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    patched_sg1000(a.cli, work)
    md_mirror(a.cli, work)


if __name__ == "__main__":
    main()
