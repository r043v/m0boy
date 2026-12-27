#!/usr/bin/env python3
"""Host instructions per guest instruction for the NES and PC Engine
translators, on synthetic compute programs (no wait loop, no game).

The guest program is a straight-line arithmetic/load/store/RMW/indexed-
memory loop carried by the shared 6502/HuC6280 translator's fixtures.  A
full generated host built with --nes-interp and --coverage supplies the
guest instruction count (sum of the coverage hits) and checks that the
precise recompilation prints the interpreter's run_hash.  A small CPU-only
harness built from the same runtime and generated code (no PPU/VDC rows and
no host frame loop) is measured with:

    perf stat -e instructions:u <cpu_bench> <cycles> [i|n]

The interpreter and the recompiled code run the same guest cycles; their
CPU/WRAM state hashes must agree.  The ratio is host instructions divided
by guest instructions for that run.  The harness is x86-64; the compile
flags match the generated host's Release build on this machine.

Usage: 6502_bench.py [nes|pce|all] [outdir]
"""
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
M0RECOMP = ROOT / "build" / "bin" / "m0recomp"
sys.path.insert(0, str(ROOT / "tests"))
import test_nes_e2e as nes_fx  # noqa: E402
import test_pce_e2e as pce_fx  # noqa: E402

ENV = dict(os.environ, SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="dummy")


def run(*args, env=None):
    p = subprocess.run([str(a) for a in args], capture_output=True, text=True, env=env or ENV)
    if p.returncode:
        print(p.stdout, p.stderr, sep="\n")
        raise SystemExit(f"failed: {' '.join(str(a) for a in args)}")
    return p.stdout + p.stderr


def run_hash(text):
    return [t for t in text.split() if t.startswith("run_hash=")][0]


NES_BENCH = """
reset:
    sei
    cld
    ldx #$FF
    txs
    lda #$00
    sta $2000
    sta $2001
    lda #$03
    sta $40
    lda #$02
    sta $41
    lda #$11
    sta $42
    lda #$55
    sta $43
    lda #$A5
    sta $44
    lda #$00
    sta $45
    lda #$02
    sta $50
    lda #$00
    sta $51
loop:
    lda $45
    clc
    adc $42
    eor $43
    sta $43
    asl a
    adc #$07
    sta $44
    lsr a
    eor $44
    sta $42
    inc $45
    lda $45
    and #$1F
    tax
    lda table,x
    adc $44
    sta $0300,x
    ldy $45
    lda ($50),y
    eor $43
    sta $46
    rol $44
    ror $43
    dec $47
    bne nop
    inc $48
nop:
    lda $46
    cmp $44
    bcc skip
    inc $49
skip:
    jsr helper
    jmp loop
helper:
    lda $42
    eor $45
    sta $47
    rts
table:
"""

PCE_BENCH = """
boot:
    sei
    csh
    cld
    ldx #$FF
    txs
    lda #$FF
    tam #$01
    lda #$F8
    tam #$02
    lda #$00
    tam #$80
    lda #$11
    sta $42
    lda #$55
    sta $43
    lda #$A5
    sta $44
    lda #$00
    sta $45
    lda #$00
    sta $50
    lda #$20
    sta $51
loop:
    lda $45
    clc
    adc $42
    eor $43
    sta $43
    asl a
    adc #$07
    sta $44
    lsr a
    eor $44
    sta $42
    inc $45
    lda $45
    and #$1F
    tax
    lda table,x
    adc $44
    sta $2040,x
    ldy $45
    lda ($50),y
    eor $43
    sta $46
    rol $44
    ror $43
    dec $47
    bne nop
    inc $48
nop:
    lda $46
    cmp $44
    bcc skip
    inc $49
skip:
    jsr helper
    jmp loop
helper:
    lda $42
    eor $45
    sta $47
    rts
table:
"""


def nes_rom():
    code, labels = nes_fx.assemble(NES_BENCH)
    table = bytes((i * 37 + 11) & 0xFF for i in range(256))
    prg = (code + table).ljust(32768, b"\xEA")
    vectors = bytes([labels["reset"] & 0xFF, labels["reset"] >> 8] * 3)
    prg = prg[:-6] + vectors
    return bytes([0x4E, 0x45, 0x53, 0x1A, 2, 1, 0x01, 0x00] + [0] * 8) + prg + bytes(nes_fx.CHR)


def pce_rom():
    _, labels = pce_fx.assemble(PCE_BENCH, 0xE000, labels_only=True)
    code, labels = pce_fx.assemble(PCE_BENCH, 0xE000, labels)
    table = bytes((i * 37 + 11) & 0xFF for i in range(256))
    rom = bytearray(0x8000)
    blob = code + table
    rom[0:len(blob)] = blob  # MPR7 = page 0: $E000 lands at file 0
    rti = 0xE000 + ((len(blob) + 15) & ~15)
    rom[rti - 0xE000] = 0x40
    for addr in (0x1FF6, 0x1FF8, 0x1FFA, 0x1FFC):
        rom[addr] = rti & 0xFF
        rom[addr + 1] = rti >> 8
    rom[0x1FFE] = labels["boot"] & 0xFF
    rom[0x1FFF] = labels["boot"] >> 8
    return bytes(rom)


def build_host(system, rom_path, out, *opts):
    run(M0RECOMP, "--system", system, rom_path, "--target", "desktop",
        "--output-prefix", "bench", "-o", out, *opts)
    build_dir = out / "host" / "build"
    run("cmake", "-G", "Ninja", "-S", out / "host", "-B", build_dir,
        "-DCMAKE_BUILD_TYPE=Release")
    run("ninja", "-C", build_dir, "-j1")
    return build_dir / "bench_host"


def sum_cov(path, system):
    total = 0
    for line in path.read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        fields = line.split()
        total += int(fields[3]) if system == "pce" else int(fields[1])
    return total


NES_MAIN = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "nes.h"
#include "6502.h"
#include "nes_config.h"
extern const uint8_t nes_prg[];
extern const uint8_t nes_chr[];
#ifdef NES_NATIVE
extern int nes_native;
#endif
int main(int argc, char **argv) {
    uint32_t until = argc > 1 ? (uint32_t)strtoul(argv[1], 0, 0) : 1000000u;
#ifdef NES_NATIVE
    if (argc > 2 && argv[2][0] == 'i') nes_native = 0;
#endif
    nes_init(nes_prg, NES_PRG_SIZE, nes_chr, NES_CHR_SIZE, 0);
    nes6502_run(&machine.cpu, until);
    uint32_t h = 2166136261u;
#define MIX(v) do { h = (h ^ (uint8_t)(v)) * 16777619u; } while (0)
    MIX(machine.cpu.a); MIX(machine.cpu.x); MIX(machine.cpu.y); MIX(machine.cpu.s); MIX(machine.cpu.p);
    MIX(machine.cpu.pc); MIX(machine.cpu.pc >> 8);
    for (unsigned i = 0; i < sizeof machine.ram; i++) MIX(machine.ram[i]);
    printf("cycles=%u pc=%04x hash=%08x\n", (unsigned)machine.cpu.cycles, machine.cpu.pc, h);
    return 0;
}
"""

PCE_MAIN = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "pce.h"
#include "huc6280.h"
#include "pce_config.h"
extern const uint8_t pce_rom[];
#ifdef PCE_NATIVE
extern int pce_native;
#endif
int main(int argc, char **argv) {
    uint32_t until = argc > 1 ? (uint32_t)strtoul(argv[1], 0, 0) : 1000000u;
    pce_init(pce_rom, PCE_ROM_SIZE);
#ifdef PCE_NATIVE
    if (argc > 2 && argv[2][0] == 'i') pce_native = 0;
#endif
    huc6280_run(&machine.cpu, until);
    uint32_t h = 2166136261u;
#define MIX(v) do { h = (h ^ (uint8_t)(v)) * 16777619u; } while (0)
    MIX(machine.cpu.a); MIX(machine.cpu.x); MIX(machine.cpu.y); MIX(machine.cpu.s); MIX(machine.cpu.p);
    MIX(machine.cpu.pc); MIX(machine.cpu.pc >> 8);
    for (unsigned i = 0; i < sizeof machine.wram; i++) MIX(machine.wram[i]);
    printf("cycles=%u pc=%04x hash=%08x\n", (unsigned)machine.cpu.cycles, machine.cpu.pc, h);
    return 0;
}
"""


def build_cpu_bench(system, project, out):
    """Compile the runtime and generated code once, both branches selectable
    at run time (`i` clears the native flag, `n` keeps it).  No frame loop,
    no video rows: the host cost is the CPU path alone."""
    src = project / "src"
    main = project / "cpu_bench.c"
    main.write_text(NES_MAIN if system == "nes" else PCE_MAIN)
    if system == "nes":
        files = ["nes.c", "6502.c", "ppu.c", "apu.c", "nes_cart.c", "nes_gen.c"]
    else:
        files = ["pce.c", "huc6280.c", "vdc.c", "psg.c", "pce_cart.c"] + \
                [p.name for p in sorted(src.glob("pce_gen*.c"))]
    flags = ["-O3", "-DNDEBUG", "-std=gnu11", "-ffp-contract=off", "-w",
             "-flto=auto", "-fno-fat-lto-objects"]
    if os.uname().machine in ("x86_64", "amd64"):
        flags += ["-march=x86-64-v3"]
    cmd = ["cc"] + flags + ["-I", str(src), str(main)] + [str(src / f) for f in files] + \
          ["-o", str(out), "-lm"]
    run(*cmd)
    return out


def perf_instructions(binary, *args):
    out = subprocess.run(["perf", "stat", "-e", "instructions:u", str(binary), *args],
                         capture_output=True, text=True, env=ENV)
    if out.returncode:
        print(out.stdout, out.stderr, sep="\n")
        raise SystemExit("perf failed")
    text = out.stdout + out.stderr
    m = re.search(r"([0-9][0-9\s,.\u202f\u00a0]*?)\s+instructions:u", text)
    if not m:
        print(text)
        raise SystemExit("no instructions:u in perf output")
    return int(re.sub(r"[^0-9]", "", m.group(1))), out.stdout


def measure(system, rom_bytes, work, frames=40):
    work.mkdir(parents=True, exist_ok=True)
    rom_path = work / f"{system}_bench.rom"
    rom_path.write_bytes(rom_bytes)
    interp = build_host(system, rom_path, work / f"{system}_interp", "--nes-interp")
    cov = work / f"{system}.cov"
    out = run(interp, "--frames", str(frames), "--coverage", cov)
    guest = sum_cov(cov, system)
    cycles = int(re.search(r"cycles=(\d+)", out).group(1))
    reference = run_hash(out)

    native_proj = work / f"{system}_native"
    build_host(system, rom_path, native_proj, "--coverage", cov, "--meta-precise")
    bench = build_cpu_bench(system, native_proj, work / f"{system}_cpu_bench")

    values, hashes = {}, {}
    for name, arg in (("interp", "i"), ("native", "n")):
        value, stdout = perf_instructions(bench, str(cycles), arg)
        values[name] = value
        hashes[name] = re.search(r"hash=([0-9a-f]+)", stdout).group(1)
        print(f"  {system} {name}: cycles={cycles} guest={guest} host={value} "
              f"ratio={value / guest:.2f} hash={hashes[name]}")
    if hashes["interp"] != hashes["native"]:
        raise SystemExit(f"CPU bench state hash mismatch for {system}: {hashes}")
    print(f"  {system} precise full-host reference {reference}")
    return values, guest


def main():
    which = sys.argv[1] if len(sys.argv) > 1 else "all"
    base = Path(sys.argv[2]) if len(sys.argv) > 2 else \
        Path(tempfile.mkdtemp(prefix="bench6502_", dir=ROOT.parent / "tmp"))
    base.mkdir(parents=True, exist_ok=True)
    roms = {"nes": nes_rom, "pce": pce_rom}
    for system in ("nes", "pce"):
        if which not in (system, "all"):
            continue
        print(f"== {system} ==")
        values, guest = measure(system, roms[system](), base / system)
        for name, value in values.items():
            print(f"  {system} {name}: {value / guest:.2f} host instructions/guest "
                  f"({value} / {guest})")


if __name__ == "__main__":
    main()
