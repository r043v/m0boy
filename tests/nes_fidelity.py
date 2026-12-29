#!/usr/bin/env python3
"""NES fidelity at generated-region boundaries, on synthetic cartridges.

Five scenarios exercise documented machinery where a generated region meets
the runtime: reading $2002 (vblank flag and write latch), sprite-0 hit,
NMI handlers, OAM DMA ($4014), and a routine copied to RAM then modified.
Each cartridge is run by the interpreter-only project and by precise and
fast generated builds from the interpreter's coverage profile; CPU/RAM/OAM
state and the decoded event log must match, and the documented effect must
be observable in the logged bytes.  No ROM is stored in the tree.

Usage: nes_fidelity.py M0RECOMP [--work DIR]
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


def rom_from_code(asm: Asm, data: bytearray, chr_tile1: bool = False) -> bytes:
    asm.resolve()
    for addr, name in ((0xFFFA, "nmi"), (0xFFFC, "reset"), (0xFFFE, "irq")):
        at = addr - 0x8000
        lbl = name if name in asm.labels else "reset"
        struct.pack_into("<H", data, at, asm.labels[lbl])
    chr_data = bytearray(8192)
    if chr_tile1:
        for r in range(8):
            chr_data[16 + r] = 0xFF
            chr_data[24 + r] = 0xFF
    header = bytes([0x4E, 0x45, 0x53, 0x1A, 2, 1, 0, 0] + [0] * 8)
    return header + bytes(data) + bytes(chr_data)


def fresh_rom() -> tuple[Asm, bytearray]:
    data = bytearray([0xEA]) * (2 * 0x4000)
    return Asm(data, 0, 0x8000), data


def la(a, v):
    a.raw(OPS["lda"]["imm"], v & 0xFF)


def sa(a, addr):
    a.raw(OPS["sta"]["abs"], addr & 0xFF, addr >> 8)


def lx(a, v):
    a.raw(OPS["ldx"]["imm"], v & 0xFF)


def jmp(a, label):
    a.abs16(OPS["jmp"]["abs"], label)


def jsr(a, target):
    if isinstance(target, str):
        a.abs16(OPS["jsr"]["abs"], target)
    else:
        a.raw(OPS["jsr"]["abs"], target & 0xFF, target >> 8)


def reset_head(a):
    a.label("reset")
    a.raw(IMPLIED["sei"], IMPLIED["cld"])
    lx(a, 0xFF)
    a.raw(IMPLIED["txs"])
    la(a, 0)
    sa(a, 0x2000)
    sa(a, 0x2001)


def rom_2002():
    a, data = fresh_rom()
    reset_head(a)
    a.label("wait")
    a.abs16(OPS["lda"]["abs"], 0x2002)
    a.rel(0x10, "wait")                 # BPL wait
    sa(a, 0x0600)                       # status on the vblank read
    a.raw(OPS["lda"]["abs"], 0x02, 0x20)  # LDA $2002 immediately
    sa(a, 0x0601)                       # flag cleared, latch reset
    la(a, 0x21)
    a.raw(OPS["sta"]["abs"], 0x06, 0x20)  # first $2006 write, w=1
    a.raw(OPS["lda"]["abs"], 0x02, 0x20)  # reading $2002 resets w
    la(a, 0x3F)
    a.raw(OPS["sta"]["abs"], 0x06, 0x20)
    la(a, 0x00)
    a.raw(OPS["sta"]["abs"], 0x06, 0x20)  # v = $3F00 with the reset w
    la(a, 0x2A)
    a.raw(OPS["sta"]["abs"], 0x07, 0x20)  # palette write through $2007
    la(a, 0x3F)
    a.raw(OPS["sta"]["abs"], 0x06, 0x20)
    la(a, 0x00)
    a.raw(OPS["sta"]["abs"], 0x06, 0x20)
    a.raw(OPS["lda"]["abs"], 0x07, 0x20)  # immediate palette read
    sa(a, 0x0602)
    a.label("idle")
    jmp(a, "idle")
    a.label("irq")
    a.raw(IMPLIED["rti"])
    a.label("nmi")
    a.raw(IMPLIED["rti"])
    return rom_from_code(a, data), 2


def validate_2002(ram, oam, st):
    assert ram[0x600] & 0x80, f"$2002 vblank read did not see flag: {ram[0x600]:02x}"
    assert not (ram[0x601] & 0x80), f"second $2002 read kept vblank: {ram[0x601]:02x}"
    assert ram[0x602] == 0x2A, f"$2002 did not reset the $2006 latch: palette read {ram[0x602]:02x}"


def rom_sprite0():
    a, data = fresh_rom()
    reset_head(a)
    # nametable entry 0 = tile 1; tile 1 in CHR is solid colour 3
    la(a, 0x20)
    a.raw(OPS["sta"]["abs"], 0x06, 0x20)
    la(a, 0x00)
    a.raw(OPS["sta"]["abs"], 0x06, 0x20)
    la(a, 0x01)
    a.raw(OPS["sta"]["abs"], 0x07, 0x20)
    # sprite 0: y=2 (lines 3..10), tile 1, attr 0, x=4 (overlaps x=4..7)
    la(a, 0x00)
    a.raw(OPS["sta"]["abs"], 0x03, 0x20)
    la(a, 0x02); a.raw(OPS["sta"]["abs"], 0x04, 0x20)
    la(a, 0x01); a.raw(OPS["sta"]["abs"], 0x04, 0x20)
    la(a, 0x00); a.raw(OPS["sta"]["abs"], 0x04, 0x20)
    la(a, 0x04); a.raw(OPS["sta"]["abs"], 0x04, 0x20)
    la(a, 0x00); sa(a, 0x2005); sa(a, 0x2005)
    la(a, 0x1E); sa(a, 0x2001)        # both layers, both left columns
    la(a, 0x00)
    sa(a, 0x0600); sa(a, 0x0601); sa(a, 0x0602)
    a.label("poll_hit")
    a.raw(OPS["lda"]["abs"], 0x02, 0x20)
    a.raw(OPS["and"]["imm"], 0x40)
    a.rel(0xF0, "poll_hit")           # BEQ poll_hit
    a.raw(OPS["lda"]["abs"], 0x02, 0x20)
    sa(a, 0x0601)
    la(a, 0x01)
    sa(a, 0x0600)
    a.label("poll_clear")
    a.raw(OPS["lda"]["abs"], 0x02, 0x20)
    a.raw(OPS["and"]["imm"], 0x40)
    a.rel(0xD0, "poll_clear")         # BNE poll_clear
    la(a, 0x01)
    sa(a, 0x0602)
    a.label("idle")
    jmp(a, "idle")
    a.label("irq")
    a.raw(IMPLIED["rti"])
    a.label("nmi")
    a.raw(IMPLIED["rti"])
    return rom_from_code(a, data, chr_tile1=True), 2


def validate_sprite0(ram, oam, st):
    assert ram[0x600] == 1, f"sprite 0 hit never seen: {ram[0x600]:02x}"
    assert ram[0x601] & 0x40, f"$2002 on hit lacks bit 6: {ram[0x601]:02x}"
    assert ram[0x602] == 1, f"sprite 0 hit not cleared at pre-render: {ram[0x602]:02x}"


def rom_nmi():
    a, data = fresh_rom()
    reset_head(a)
    la(a, 0x00)
    sa(a, 0x0610)
    sa(a, 0x0611)
    la(a, 0x80)
    sa(a, 0x2000)                        # NMI on
    a.label("idle")
    jmp(a, "idle")
    a.label("nmi")
    a.raw(IMPLIED["pha"])
    a.raw(OPS["inc"]["abs"], 0x10, 0x06)
    a.raw(OPS["lda"]["abs"], 0x02, 0x20)  # clear vblank, log last status
    sa(a, 0x0611)
    a.raw(IMPLIED["pla"], IMPLIED["rti"])
    a.label("irq")
    a.raw(IMPLIED["rti"])
    return rom_from_code(a, data), 4


def validate_nmi(ram, oam, st):
    assert ram[0x610] == 4, f"NMI count over 4 frames: {ram[0x610]}"
    assert ram[0x611] & 0x80, f"NMI status read outside vblank: {ram[0x611]:02x}"


def rom_dma():
    a, data = fresh_rom()
    reset_head(a)
    lx(a, 0x00)
    a.label("fill")
    a.raw(IMPLIED["txa"])
    a.raw(OPS["eor"]["imm"], 0xA5)
    a.raw(OPS["sta"]["absx"], 0x00, 0x02)  # STA $0200,X
    a.raw(IMPLIED["inx"])
    a.rel(0xD0, "fill")                   # BNE fill
    la(a, 0x00)
    a.raw(OPS["sta"]["abs"], 0x03, 0x20)
    la(a, 0x02)
    a.raw(OPS["sta"]["abs"], 0x14, 0x40)  # STA $4014: OAM DMA page 2
    la(a, 0x01)
    sa(a, 0x0600)
    a.label("idle")
    jmp(a, "idle")
    a.label("irq")
    a.raw(IMPLIED["rti"])
    a.label("nmi")
    a.raw(IMPLIED["rti"])
    return rom_from_code(a, data), 1


def validate_dma(ram, oam, st):
    assert ram[0x600] == 1, "execution did not continue after OAM DMA"
    want = bytes((i ^ 0xA5) & 0xFF for i in range(256))
    assert oam == want, "OAM DMA did not copy page 2"


def rom_ram_code():
    a, data = fresh_rom()
    reset_head(a)
    lx(a, 0x00)
    a.label("copy")
    a.raw(OPS["lda"]["absx"], 0x00, 0x00)  # patched below: absolute indexed source
    # the source address is patched to "source" via a fixup
    src_at = a.offset + a.pos - 2
    a.raw(OPS["sta"]["absx"], 0x00, 0x03)  # STA $0300,X
    a.raw(IMPLIED["inx"])
    a.raw(OPS["cpx"]["imm"], 4)
    a.rel(0xD0, "copy")
    la(a, 5)
    sa(a, 0x0620)
    jsr(a, 0x0300)
    a.raw(OPS["lda"]["abs"], 0x20, 0x06)
    sa(a, 0x0621)
    la(a, 0xCE)                            # change INC abs to DEC abs
    a.raw(OPS["sta"]["abs"], 0x00, 0x03)
    jsr(a, 0x0300)
    a.raw(OPS["lda"]["abs"], 0x20, 0x06)
    sa(a, 0x0622)
    la(a, 1)
    sa(a, 0x0623)
    a.label("idle")
    jmp(a, "idle")
    a.label("source")
    a.raw(0xEE, 0x20, 0x06, 0x60)          # INC $0620; RTS
    a.resolve()
    # patch the source label into the LDA abs,X operand
    struct.pack_into("<H", data, src_at, a.labels["source"])
    a.label("irq")
    # irq/nmi vectors point at reset if missing; provide explicit RTI
    # (the source label sits before them; write two RTI bytes after it)
    at = a.offset + a.pos
    data[at] = IMPLIED["rti"]
    a.pos += 1
    a.label("nmi")
    data[at + 1] = IMPLIED["rti"]
    a.pos += 1
    return rom_from_code(a, data), 1


def validate_ram_code(ram, oam, st):
    assert ram[0x623] == 1, "RAM-code sequence did not finish"
    assert ram[0x621] == 6, f"first RAM call result {ram[0x621]}"
    assert ram[0x622] == 5, f"modified RAM call result {ram[0x622]}"
    assert ram[0x300] == 0xCE, f"RAM copy not modified: {ram[0x300]:02x}"


def rom_hardware_io():
    a, data = fresh_rom()
    reset_head(a)
    # $2002 dummy read through an indexed page cross resets the $2006 latch
    la(a, 0x21)
    a.raw(OPS["sta"]["abs"], 0x06, 0x20)   # w = 1
    lx(a, 4)
    a.raw(OPS["lda"]["absx"], 0xFE, 0x3F)  # dummy $3F02 -> $2002, actual $4002
    la(a, 0x3F); a.raw(OPS["sta"]["abs"], 0x06, 0x20)
    la(a, 0x00); a.raw(OPS["sta"]["abs"], 0x06, 0x20)
    la(a, 0x2A); a.raw(OPS["sta"]["abs"], 0x07, 0x20)
    la(a, 0x3F); a.raw(OPS["sta"]["abs"], 0x06, 0x20)
    la(a, 0x00); a.raw(OPS["sta"]["abs"], 0x06, 0x20)
    a.raw(OPS["lda"]["abs"], 0x07, 0x20)
    sa(a, 0x0600)
    # $2007 dummy read through an indexed page cross advances PPUADDR
    la(a, 0x20); a.raw(OPS["sta"]["abs"], 0x06, 0x20)
    la(a, 0x00); a.raw(OPS["sta"]["abs"], 0x06, 0x20)
    lx(a, 9)
    a.raw(OPS["lda"]["absx"], 0xFE, 0x3F)  # dummy $3F07 -> $2007, actual $4007
    la(a, 0x5A); a.raw(OPS["sta"]["abs"], 0x07, 0x20)  # writes nt[$2001]
    la(a, 0x20); a.raw(OPS["sta"]["abs"], 0x06, 0x20)
    la(a, 0x01); a.raw(OPS["sta"]["abs"], 0x06, 0x20)
    a.raw(OPS["lda"]["abs"], 0x07, 0x20)   # fills the read buffer
    a.raw(OPS["lda"]["abs"], 0x07, 0x20)   # returns nt[$2001]
    sa(a, 0x0601)
    # INC $2004 writes old then new: OAM[0]=$10, OAM[1]=$11, OAMADDR=2
    la(a, 0x00); a.raw(OPS["sta"]["abs"], 0x03, 0x20)
    la(a, 0x10); a.raw(OPS["sta"]["abs"], 0x04, 0x20)
    la(a, 0x00); a.raw(OPS["sta"]["abs"], 0x03, 0x20)
    a.raw(OPS["inc"]["abs"], 0x04, 0x20)
    la(a, 0x01); a.raw(OPS["sta"]["abs"], 0x03, 0x20)
    a.raw(OPS["lda"]["abs"], 0x04, 0x20)
    sa(a, 0x0602)
    la(a, 0x00); a.raw(OPS["sta"]["abs"], 0x03, 0x20)
    a.raw(OPS["lda"]["abs"], 0x04, 0x20)
    sa(a, 0x0603)
    a.label("idle")
    jmp(a, "idle")
    a.label("irq")
    a.raw(IMPLIED["rti"])
    a.label("nmi")
    a.raw(IMPLIED["rti"])
    return rom_from_code(a, data), 1


def validate_hardware_io(ram, oam, st):
    assert ram[0x600] == 0x2A, f"$2002 dummy read did not reset latch: {ram[0x600]:02x}"
    assert ram[0x601] == 0x5A, f"$2007 dummy read did not advance v: {ram[0x601]:02x}"
    assert ram[0x602] == 0x11, f"RMW register new write missing: {ram[0x602]:02x}"
    assert ram[0x603] == 0x10, f"RMW register old write missing: {ram[0x603]:02x}"
    assert oam[0] == 0x10 and oam[1] == 0x11, "RMW OAM bytes"


CASES = {
    "reg2002": (rom_2002, validate_2002),
    "sprite0": (rom_sprite0, validate_sprite0),
    "nmi": (rom_nmi, validate_nmi),
    "dma": (rom_dma, validate_dma),
    "ram_code": (rom_ram_code, validate_ram_code),
    "hardware_io": (rom_hardware_io, validate_hardware_io),
}


def run_case(cli, work: Path, name, rom_maker, validate):
    rom_bytes, frames = rom_maker()
    case_work = work / name
    case_work.mkdir(parents=True, exist_ok=True)
    rom = case_work / "case.nes"
    rom.write_bytes(rom_bytes)
    src_i, _ = build_project(cli, rom, case_work / "interp", (), ("--nes-interp",))
    exe_i = compile_probe(src_i, case_work / "probe_interp", native=False)
    cov = case_work / "full.cov"
    ram_i = case_work / "ram_interp.bin"
    oam_i = case_work / "oam_interp.bin"
    out_i = probe_run(exe_i, 0, "--frames", str(frames), "--coverage", cov,
                      "--ram", ram_i, "--oam", oam_i)
    si = parse_state(out_i)
    ram_bytes_i = ram_i.read_bytes()
    oam_bytes_i = oam_i.read_bytes()
    validate(ram_bytes_i, oam_bytes_i, si)
    results = {"interp": si}
    for tag, extra in (("precise", ("--meta-precise",)), ("fast", ())):
        src, report = build_project(cli, rom, case_work / tag, (cov,), extra)
        m = re.search(r"instructions:\s+(\d+) compiled", report)
        if not m or int(m.group(1)) == 0:
            raise AssertionError(f"{name}/{tag}: no code compiled\n{report}")
        exe = compile_probe(src, case_work / f"probe_{tag}", native=True)
        ram_n = case_work / f"ram_{tag}.bin"
        oam_n = case_work / f"oam_{tag}.bin"
        out_n = probe_run(exe, 0, "--frames", str(frames),
                          "--ram", ram_n, "--oam", oam_n)
        sn = parse_state(out_n)
        if not same_state(sn, si):
            raise AssertionError(f"{name}/{tag}: state differs from interpreter\n{out_n}\n{out_i}")
        if ram_n.read_bytes() != ram_bytes_i:
            raise AssertionError(f"{name}/{tag}: RAM differs from interpreter")
        if oam_n.read_bytes() != oam_bytes_i:
            raise AssertionError(f"{name}/{tag}: OAM differs from interpreter")
        if sn["calls"] == 0:
            raise AssertionError(f"{name}/{tag}: generated code never entered\n{out_n}")
        if tag == "precise" and sn["cycles"] != si["cycles"]:
            raise AssertionError(f"{name}/precise cycles {sn['cycles']} != {si['cycles']}")
        validate(ram_n.read_bytes(), oam_n.read_bytes(), sn)
        results[tag] = sn
    print(f"nes fidelity {name}: ok pc=${si['pc']:04x} cycles={si['cycles']} "
          f"calls precise={results['precise']['calls']} fast={results['fast']['calls']}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cli")
    ap.add_argument("--work")
    a = ap.parse_args()
    cli = Path(a.cli).resolve()
    work = Path(a.work) if a.work else Path.cwd() / "nes_fidelity"
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    for name, (maker, validate) in CASES.items():
        run_case(cli, work, name, maker, validate)
    print("nes fidelity boundaries: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
