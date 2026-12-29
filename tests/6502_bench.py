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

Usage: 6502_bench.py [--counters] [--n2n4n] [nes|pce|all] [outdir]
"""
import json
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
M0RECOMP = Path(os.environ.get("M0RECOMP", ROOT / "build" / "bin" / "m0recomp"))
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


HOST_RELEASE_FLAGS = ("-O3 -DNDEBUG -ffp-contract=off -flto=auto -fno-fat-lto-objects" +
                      (" -march=x86-64-v3" if os.uname().machine in ("x86_64", "amd64") else ""))
PORT_FLAGS = {"nes": "--nes-port", "pce": "--pce-port"}


def build_host(system, rom_path, out, *opts, cflags=None):
    run(M0RECOMP, "--system", system, rom_path, "--target", "desktop",
        "--output-prefix", "bench", "-o", out, *opts)
    build_dir = out / "host" / "build"
    args = ["cmake", "-G", "Ninja", "-S", out / "host", "-B", build_dir,
            "-DCMAKE_BUILD_TYPE=Release"]
    if cflags:
        args.append("-DCMAKE_C_FLAGS_RELEASE=" + cflags)
        args.append("-DCMAKE_EXE_LINKER_FLAGS=-flto=auto")
    run(*args)
    run("ninja", "-C", build_dir, "-j1")
    return build_dir / "bench_host"


def sum_cov(path, system):
    total = 0
    for line in path.read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        fields = line.split()
        total += int(fields[3])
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


N2N4N_LEVELS = (32, 64, 128)
N2N4N_REPS = 5
N2N4N_BASE_REPS = 3
WORKLOADS = ("ram_compute", "calls_branches", "hw_interrupts")


def nes_n2n4n_fixture(workload):
    if workload == "ram_compute":
        body, loop_len, ranges = """
loop:
    lda $10
    clc
    adc $11
    eor #$a5
    sta $10
    inc $11
    dex
    bne loop
end_loop:
""", 8, [("loop", "end_loop")]
        helper = ""
    elif workload == "calls_branches":
        body, loop_len, ranges = """
loop:
    lda $20
    clc
    bcc taken
    nop
taken:
    sec
    bcc never
    lda $21
never:
    jsr helper
    dex
    bne loop
end_loop:
""", 11, [("loop", "end_loop"), ("helper", "end_helper")]
        helper = """
helper:
    inc $22
    rts
end_helper:
"""
    else:
        body, loop_len, ranges = """
loop:
    lda $2002
    lda $4016
    sta $2004
    lda #$80
    sta $2000
    lda #$3f
    sta $4000
    inc $30
    dex
    bne loop
end_loop:
""", 10, [("loop", "end_loop")]
        helper = ""
    src = """
reset:
    sei
    cld
    ldx #$ff
    txs
    lda #$80
    sta $2000
    lda #$00
    sta $2001
    lda #$40
    sta $4017
    jmp seedloop
seedloop:
    lda #$08
    jmp seedloop
main:
    jmp main
nmi:
    tax
""" + body + """
    rti
irq:
    rti
""" + helper
    code, labels = nes_fx.assemble(src)
    prg = bytearray(code.ljust(32768, b"\xEA"))
    for at, name in ((-6, "nmi"), (-4, "reset"), (-2, "irq")):
        v = labels[name]
        prg[at:at + 2] = bytes([v & 0xFF, v >> 8])
    rom = bytes([0x4E, 0x45, 0x53, 0x1A, 2, 1, 0x01, 0x00] + [0] * 8) + bytes(prg) + bytes(nes_fx.CHR)
    return rom, labels, [(labels[a], labels[b]) for a, b in ranges], loop_len


def pce_n2n4n_fixture(workload):
    if workload == "ram_compute":
        body, loop_len, ranges = """
loop:
    lda $10
    clc
    adc $11
    eor #$a5
    sta $10
    inc $11
    dex
    bne loop
end_loop:
""", 8, [("loop", "end_loop")]
        helper = ""
    elif workload == "calls_branches":
        body, loop_len, ranges = """
loop:
    lda $20
    clc
    bcc taken
    nop
taken:
    sec
    bcc never
    lda $21
never:
    jsr helper
    dex
    bne loop
end_loop:
""", 11, [("loop", "end_loop"), ("helper", "end_helper")]
        helper = """
helper:
    inc $22
    rts
end_helper:
"""
    else:
        body, loop_len, ranges = """
    lda #$02
    sta $0000
loop:
    lda $0000
    lda $1000
    lda $30
    sta $0002
    inc $30
    dex
    bne loop
end_loop:
""", 7, [("loop", "end_loop")]
        helper = ""

    def vdc_reg(reg, lo, hi):
        return f"    lda #${reg:02x}\n    sta $0000\n    lda #${lo:02x}\n    sta $0002\n    lda #${hi:02x}\n    sta $0003\n"

    setup = "".join([
        vdc_reg(0x0B, 0x1F, 0x04),  # HDR
        vdc_reg(0x0A, 0x02, 0x00),  # HSR
        vdc_reg(0x0D, 0xEF, 0x00),  # VDR: VDW=239
        vdc_reg(0x0C, 0x00, 0x00),  # VSR
        vdc_reg(0x0E, 0x00, 0x00),  # VCR
        vdc_reg(0x09, 0x10, 0x00),  # MWR
        vdc_reg(0x05, 0x08, 0x00),  # CR: VBlank IRQ source
    ])
    src = """
boot:
    sei
    csh
    cld
    ldx #$ff
    txs
    lda #$ff
    tam #$01
    lda #$f8
    tam #$02
""" + setup + """
    lda #$05
    sta $1402
    cli
    jmp seedloop
seedloop:
    lda #$08
    jmp seedloop
main:
    jmp main
irq1:
    tax
    lda $0000
""" + body + """
    rti
rti_stub:
    rti
""" + helper
    code, labels = pce_fx.assemble(src, 0xE000)
    rom = bytearray(0x8000)
    rom[0:len(code)] = code
    def put(addr, name):
        v = labels[name]
        rom[addr:addr + 2] = bytes([v & 0xFF, v >> 8])
    put(0x1FF6, "rti_stub")
    put(0x1FF8, "irq1")
    put(0x1FFA, "rti_stub")
    put(0x1FFC, "rti_stub")
    put(0x1FFE, "boot")
    return bytes(rom), labels, [(labels[a], labels[b]) for a, b in ranges], loop_len


COV_HEADER = {
    "nes": "# deepeel nes coverage v1: bank offset flags hits @address ~context",
    "pce": "# deepeel pce coverage v1: bank offset flags hits @address ~MPR",
    "snes": "# deepeel snes coverage v1: bank offset flags hits @address ~context",
}


def loop_cov_hits(path, ranges):
    total = 0
    for line in Path(path).read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        fields = line.split()
        pc = None
        for tok in fields:
            if tok.startswith("@"):
                pc = int(tok[1:], 16)
                break
        if pc is None:
            continue
        for lo, hi in ranges:
            if lo <= pc < hi:
                total += int(fields[3])
                break
    return total


def loop_cov_stats(path, ranges):
    per = {}
    for line in Path(path).read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        fields = line.split()
        pc = None
        for tok in fields:
            if tok.startswith("@"):
                pc = int(tok[1:], 16)
                break
        if pc is None:
            continue
        for lo, hi in ranges:
            if lo <= pc < hi:
                per[pc] = per.get(pc, 0) + int(fields[3])
                break
    total = sum(per.values())
    top = max(per.values()) if per else 0
    return {"total": total, "max": top, "instructions": len(per),
            "loop_len_verified": (total / top) if top else None}


def addr_cov_hits(path, address):
    total = 0
    for line in Path(path).read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        fields = line.split()
        for tok in fields:
            if tok.startswith("@"):
                if int(tok[1:], 16) == address:
                    total += int(fields[3])
                break
    return total


def parse_harness(text):
    m = re.search(r"cycles=(\d+) pc=([0-9a-fA-F]+) hash=([0-9a-fA-F]+)", text)
    if not m:
        raise RuntimeError("cannot parse harness output:\n" + text)
    return {"cycles": int(m.group(1)), "pc": int(m.group(2), 16), "hash": m.group(3)}


def stats(values):
    return {"raw": list(values), "median": statistics.median(values),
            "min": min(values), "max": max(values), "spread": max(values) - min(values)}


def harness_source(system, main_pc, loop_range):
    if system == "nes":
        return f"""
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
int main(int argc, char **argv) {{
    uint32_t until = argc > 1 ? (uint32_t)strtoul(argv[1], 0, 0) : 0u;
    int interp = argc > 2 && argv[2][0] == 'i';
    unsigned kval = argc > 3 ? (unsigned)strtoul(argv[3], 0, 10) : 32u;
#ifdef NES_NATIVE
    nes_native = !interp;
#endif
    nes_init(nes_prg, NES_PRG_SIZE, nes_chr, NES_CHR_SIZE, 0);
    nes6502_t *c = &machine.cpu;
    c->pc = {main_pc}u;
    c->a = (uint8_t)kval; c->x = 0; c->y = 0; c->s = 0xFD; c->p = 0x24;
    c->cycles = 0; c->nmi_edge = 1;
    nes6502_run(c, until);
    if (argc > 4 && argv[4][0] == 'q') return 0;
    uint32_t h = 2166136261u;
#define MIX(v) do {{ h = (h ^ (uint8_t)(v)) * 16777619u; }} while (0)
    MIX(c->a); MIX(c->x); MIX(c->y); MIX(c->s); MIX(c->p);
    MIX(c->pc); MIX(c->pc >> 8);
    for (unsigned i = 0; i < sizeof machine.ram; i++) MIX(machine.ram[i]);
    MIX(machine.ppu.oam_addr); MIX(machine.ppu.ctrl);
    for (unsigned i = 0; i < 16; i++) MIX(machine.oam[i]);
    printf("cycles=%u pc=%04x hash=%08x\\n", (unsigned)c->cycles, (unsigned)c->pc, h);
    return 0;
}}
"""
    if system == "pce":
        return f"""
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
int main(int argc, char **argv) {{
    uint32_t until = argc > 1 ? (uint32_t)strtoul(argv[1], 0, 0) : 0u;
    int interp = argc > 2 && argv[2][0] == 'i';
    unsigned kval = argc > 3 ? (unsigned)strtoul(argv[3], 0, 10) : 32u;
    pce_init(pce_rom, PCE_ROM_SIZE);
#ifdef PCE_NATIVE
    pce_native = !interp;
#endif
    huc6280_t *c = &machine.cpu;
    c->mpr[0] = 0xFF; c->mpr[1] = 0xF8;
    huc6280_map(c);
    c->pc = {main_pc}u;
    c->a = (uint8_t)kval; c->x = 0; c->y = 0; c->s = 0xFF; c->p = 0;
    c->cycles = 0;
    c->irq_mask = PCE_IQ_IRQ1; c->irq_low = PCE_IQ_IRQ1;
    huc6280_run(c, until);
    if (argc > 4 && argv[4][0] == 'q') return 0;
    uint32_t h = 2166136261u;
#define MIX(v) do {{ h = (h ^ (uint8_t)(v)) * 16777619u; }} while (0)
    MIX(c->a); MIX(c->x); MIX(c->y); MIX(c->s); MIX(c->p);
    MIX(c->pc); MIX(c->pc >> 8);
    for (unsigned i = 0; i < sizeof machine.wram; i++) MIX(machine.wram[i]);
    MIX(machine.vdc.mawr); MIX(machine.vdc.mawr >> 8); MIX(machine.vdc.select);
    for (unsigned i = 0; i < 8; i++) {{ MIX(machine.vdc.vram[i]); MIX(machine.vdc.vram[i] >> 8); }}
    printf("cycles=%u pc=%04x hash=%08x\\n", (unsigned)c->cycles, (unsigned)c->pc, h);
    return 0;
}}
"""
    return f"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "snes.h"
#include "snes_config.h"
extern const uint8_t snes_rom[];
extern void snes_run(snes_cpu_t *, uint32_t);
#ifdef SNES_NATIVE
extern int snes_native;
#endif
int main(int argc, char **argv) {{
    uint32_t until = argc > 1 ? (uint32_t)strtoul(argv[1], 0, 0) : 0u;
    int interp = argc > 2 && argv[2][0] == 'i';
    unsigned kval = argc > 3 ? (unsigned)strtoul(argv[3], 0, 10) : 32u;
    snes_init(snes_rom, SNES_ROM_SIZE, SNES_MAP, SNES_SRAM_BYTES,
              SNES_DSP1, SNES_SA1, SNES_FX, SNES_SDD1);
#ifdef SNES_NATIVE
    snes_native = !interp;
#endif
    snes_cpu_t *c = &machine.cpu;
    c->k = 0; c->pc = {main_pc}u; c->e = 0; c->p = 0x30; c->s = 0x1F00;
    c->d = 0; c->dbr = 0; c->a = (uint16_t)kval; c->x = 0; c->y = 0;
    c->cycles = 0; c->slow = 0; c->halted = 0; c->waiting = 0;
    c->nmi_enable = 1; c->nmi_pending = 1; c->vblank_flag = 0; c->irq_line = 0;
    machine.scanline = 100; machine.dram_done = 1;
    machine.hdma_triggered = 1; machine.hdma_init_triggered = 1;
    machine.s9x_idle_skip = 0; machine.mdma_mask = 0;
    machine.mdma_prefetched = 0; machine.mdma_fetch_pending = 0;
    snes_run(c, until);
    uint32_t h = 2166136261u;
#define MIX(v) do {{ h = (h ^ (uint8_t)(v)) * 16777619u; }} while (0)
    MIX(c->a); MIX(c->a >> 8); MIX(c->x); MIX(c->x >> 8);
    MIX(c->y); MIX(c->y >> 8); MIX(c->s); MIX(c->s >> 8);
    MIX(c->p); MIX(c->pc); MIX(c->pc >> 8); MIX(c->k); MIX(c->dbr);
    MIX(c->d); MIX(c->d >> 8); MIX(c->e);
    for (unsigned i = 0; i < sizeof machine.wram; i++) MIX(machine.wram[i]);
    for (unsigned i = 0; i < sizeof machine.ppu_regs; i++) MIX(machine.ppu_regs[i]);
    printf("cycles=%u pc=%04x hash=%08x\\n", (unsigned)c->cycles, (unsigned)c->pc, h);
    return 0;
}}
"""


def compile_harness(system, project, out, main_src):
    src = project / "src"
    main = project / "cpu_bench.c"
    main.write_text(main_src)
    if system == "nes":
        files = ["nes.c", "6502.c", "ppu.c", "apu.c", "nes_cart.c", "nes_gen.c"]
    elif system == "pce":
        files = ["pce.c", "huc6280.c", "vdc.c", "psg.c", "pce_cart.c"] + \
                [p.name for p in sorted(src.glob("pce_gen*.c"))]
    else:
        files = ["snes.c", "snes_cpu.c", "snes_ppu.c", "snes_smp.c", "snes_dsp.c",
                 "snes_dsp1.c", "snes_fx.c", "snes_sa1.c", "snes_sdd1.c",
                 "snes_spc7110.c", "snes_obc1.c", "snes_rtc.c", "snes_upd.c",
                 "snes_cx4.c", "snes_cart.c", "snes_gen.c"]
    flags = ["-O3", "-DNDEBUG", "-std=gnu11", "-ffp-contract=off", "-w",
             "-flto=auto", "-fno-fat-lto-objects"]
    if os.uname().machine in ("x86_64", "amd64"):
        flags += ["-march=x86-64-v3"]
    run("cc", *flags, "-I", src, main, *[src / f for f in files], "-o", out, "-lm")
    return out


def make_project(system, rom_path, out, coverage, extra=()):
    if out.exists():
        shutil.rmtree(out)
    args = [M0RECOMP, "--system", system, rom_path, "--target", "desktop",
            "--output-prefix", "bench", "-o", out]
    if coverage:
        args += ["--coverage", coverage]
    args += list(extra)
    run(*args)
    return out


def calibrate_until(exe, main_pc, kval):
    def probe(budget):
        out = run(exe, f"0x{budget:08x}", "i", f"{kval:03d}")
        return parse_harness(out)
    hi = 256
    while True:
        r = probe(hi)
        if r["pc"] == (main_pc & 0xFFFF):
            break
        hi *= 2
        if hi > 1 << 20:
            raise RuntimeError(f"calibration did not reach main pc {main_pc:04x}")
    lo = 1
    while lo < hi:
        mid = (lo + hi) // 2
        r = probe(mid)
        if r["pc"] == (main_pc & 0xFFFF):
            hi = mid
        else:
            lo = mid + 1
    r = probe(lo)
    until = r["cycles"]
    for _ in range(3):
        r = probe(until)
        if r["pc"] == (main_pc & 0xFFFF) and r["cycles"] == until:
            break
        until = r["cycles"]
    return until


def measure_n2n4n(system, base):
    base = Path(base) / f"{system}_n2n4n"
    base.mkdir(parents=True, exist_ok=True)
    result = {"method": "CPU-only synthetic harness: one hardware interrupt (NMI/IRQ1/IRQ) per run, "
                        "K loop turns in the handler (K from CPU A -> TAX), N/2N/4N; "
                        "host instructions minus the same-binary zero-budget baseline",
              "levels": list(N2N4N_LEVELS), "reps": N2N4N_REPS,
              "base_reps": N2N4N_BASE_REPS, "workloads": {}}
    for workload in WORKLOADS:
        work = base / workload
        work.mkdir(parents=True, exist_ok=True)
        if system == "nes":
            rom, labels, ranges, loop_len = nes_n2n4n_fixture(workload)
            handler_label = "nmi"
            port_flag = "--nes-port"
        elif system == "pce":
            rom, labels, ranges, loop_len = pce_n2n4n_fixture(workload)
            handler_label = "irq1"
            port_flag = "--pce-port"
        else:
            raise ValueError(system)
        rom_path = work / f"{system}_{workload}.rom"
        rom_path.write_bytes(rom)
        seed = build_host(system, rom_path, work / "seed", "--nes-interp")
        cov = work / "seed.cov"
        run(seed, "--frames", "3", "--no-render", "--interp", "--coverage", cov)
        handler_hits = addr_cov_hits(cov, labels[handler_label])
        cov_stats = loop_cov_stats(cov, ranges)
        verification = {"handler_hits": handler_hits, "loop_hits": cov_stats["total"],
                        "max_hits_per_instruction": cov_stats["max"],
                        "loop_instructions": cov_stats["instructions"],
                        "loop_len": loop_len,
                        "loop_len_verified": cov_stats["loop_len_verified"]}
        main_pc = labels["main"]
        main_src = harness_source(system, main_pc, ranges)
        faithful_proj = make_project(system, rom_path, work / "faithful", cov)
        faithful_exe = compile_harness(system, faithful_proj, work / "faithful_bench",
                                       main_src)
        port_proj = make_project(system, rom_path, work / "port", cov, extra=(port_flag,))
        port_exe = compile_harness(system, port_proj, work / "port_bench", main_src)
        exes = {"interp": faithful_exe, "faithful": faithful_exe, "port": port_exe}
        untils, states = {}, {}
        for kval in N2N4N_LEVELS:
            until = calibrate_until(faithful_exe, main_pc, kval)
            untils[str(kval)] = until
            states[str(kval)] = {}
            for mode, exe in exes.items():
                mode_arg = "i" if mode == "interp" else "n"
                out = run(exe, f"0x{until:08x}", mode_arg, f"{kval:03d}")
                states[str(kval)][mode] = parse_harness(out)
        cmds = {}
        for kval in N2N4N_LEVELS:
            until = untils[str(kval)]
            for mode, exe in exes.items():
                mode_arg = "i" if mode == "interp" else "n"
                cmds[(kval, mode)] = ([str(exe), f"0x{until:08x}", mode_arg, f"{kval:03d}", "q"],
                                      [str(exe), "0x00000000", mode_arg, f"{kval:03d}", "q"])
        raw = {(k, mode): [] for k in N2N4N_LEVELS for mode in exes}
        base_raw = {(k, mode): [] for k in N2N4N_LEVELS for mode in exes}
        order = [(k, mode) for k in N2N4N_LEVELS for mode in ("interp", "faithful", "port")]
        for rep in range(max(N2N4N_REPS, N2N4N_BASE_REPS)):
            seq = order if rep % 2 == 0 else list(reversed(order))
            for key in seq:
                active_cmd, base_cmd = cmds[key]
                if rep < N2N4N_REPS:
                    raw[key].append(perf_instructions(Path(active_cmd[0]), *active_cmd[1:])[0])
                if rep < N2N4N_BASE_REPS:
                    base_raw[key].append(perf_instructions(Path(base_cmd[0]), *base_cmd[1:])[0])
        modes = {}
        hashes = {}
        for mode in ("interp", "faithful", "port"):
            med = {}
            per_k = {}
            for kval in N2N4N_LEVELS:
                a = stats(raw[(kval, mode)])
                b = stats(base_raw[(kval, mode)])
                net = a["median"] - b["median"]
                med[kval] = net
                per_k[str(kval)] = {"active": a, "baseline": b, "net_median": net}
            k1, k2, k4 = N2N4N_LEVELS
            d12 = (k2 - k1) * loop_len
            d24 = (k4 - k2) * loop_len
            r12 = (med[k2] - med[k1]) / d12
            r24 = (med[k4] - med[k2]) / d24
            modes[mode] = {
                "host": per_k, "ratio_n2n": r12, "ratio_2n4n": r24,
                "linearity_4n_over_2n": r24 / r12 if r12 else None,
                "guest_delta_n2n": d12, "guest_delta_2n4n": d24,
                "outputs": {str(k): states[str(k)][mode] for k in N2N4N_LEVELS},
            }
        for kval in N2N4N_LEVELS:
            hashes[str(kval)] = {m: states[str(kval)][m]["hash"] for m in ("interp", "faithful", "port")}
        excluded_modes = []
        for mode in ("interp", "faithful", "port"):
            differs = any(hashes[str(k)][mode] != hashes[str(k)]["interp"]
                          for k in N2N4N_LEVELS)
            modes[mode]["excluded"] = differs
            if differs:
                modes[mode]["excluded_reason"] = ("guest state hash differs from the interpreter; "
                                                  "scenario discarded and flagged for 6502-1b")
                modes[mode]["observed_ratio_n2n"] = modes[mode]["ratio_n2n"]
                modes[mode]["observed_ratio_2n4n"] = modes[mode]["ratio_2n4n"]
                modes[mode]["observed_linearity_4n_over_2n"] = modes[mode]["linearity_4n_over_2n"]
                modes[mode]["ratio_n2n"] = None
                modes[mode]["ratio_2n4n"] = None
                modes[mode]["linearity_4n_over_2n"] = None
                excluded_modes.append(mode)
        result["workloads"][workload] = {
            "loop_len": loop_len, "ranges": ranges, "main_pc": main_pc,
            "verification": verification, "untils": untils,
            "modes": modes, "hashes": hashes,
            "state_match": {str(k): len(set(hashes[str(k)].values())) == 1 for k in N2N4N_LEVELS},
            "excluded_modes": excluded_modes,
            "excluded_for_6502_1b": bool(excluded_modes),
        }
    return result



def callgrind_calls(binary, args, out):
    """Calls per function of one run (function names survive: no LTO, no inlining)."""
    run("valgrind", "--tool=callgrind", "--compress-strings=no", f"--callgrind-out-file={out}", binary, *args)
    calls, target = {}, None
    for line in out.read_text().splitlines():
        if line.startswith("cfn="):
            target = line[4:]
        elif line.startswith("calls=") and target:
            calls[target] = calls.get(target, 0) + int(line[6:].split()[0])
    return calls


def counters(system, work, guest):
    """6502-3: dispatcher lookups, translated entries and interpreter fallbacks per thousand guest
    instructions, the size of the generated code, the host time of a frame of the full native host."""
    project = work / f"{system}_native"
    src = project / "src"
    main = project / "cpu_bench.c"
    generated = sorted(src.glob(f"{system}_gen*.c"))
    runtime = ["nes.c", "6502.c", "ppu.c", "apu.c", "nes_cart.c"] if system == "nes" else \
        ["pce.c", "huc6280.c", "vdc.c", "psg.c", "pce_cart.c"]
    flags = ["-O3", "-DNDEBUG", "-std=gnu11", "-ffp-contract=off", "-w", "-I", str(src)]
    size = 0
    for source in generated:
        obj = work / (source.stem + ".o")
        run("cc", *flags, "-c", source, "-o", obj)
        size += int(run("size", "-A", obj).split(".text")[1].split()[0])
    counted = work / f"{system}_counted"
    run("cc", *flags, "-fno-inline", main, *[src / f for f in runtime], *generated, "-o", counted, "-lm")
    full = project / "host" / "build" / "bench_host"
    reference = run(full, "--frames", "40")
    total = int(re.search(r"cycles=(\d+)", reference).group(1))
    calls = callgrind_calls(counted, [str(total), "n"], work / f"{system}.callgrind")

    def per_mille(*names):
        return 1000.0 * sum(n for f, n in calls.items() if f.split("'")[0] in names) / guest

    frames = 600
    best = min(_timed(full, "--frames", str(frames)) for _ in range(3))
    lookups, entries = per_mille(f"{system}_gen_lookup"), per_mille(f"{system}_gen_enter")
    # a lookup that found nothing is a fallback to the interpreter (whose own functions are inlined away)
    return {"lookups": lookups, "entries": entries, "fallbacks": lookups - entries,
            "text_bytes": size, "frame_ms": 1000.0 * best / frames}


def _timed(*args):
    start = time.perf_counter()
    run(*args)
    return time.perf_counter() - start


def main():
    argv = sys.argv[1:]
    n2n4n = "--n2n4n" in argv
    count = "--counters" in argv
    argv = [a for a in argv if a not in ("--n2n4n", "--counters")]
    json_path = None
    if "--json" in argv:
        i = argv.index("--json")
        json_path = Path(argv[i + 1])
        del argv[i:i + 2]
    which = argv[0] if len(argv) > 0 else "all"
    base = Path(argv[1]) if len(argv) > 1 else \
        Path(tempfile.mkdtemp(prefix="bench6502_", dir=ROOT.parent / "tmp"))
    base.mkdir(parents=True, exist_ok=True)
    roms = {"nes": nes_rom, "pce": pce_rom}
    extended = {}
    for system in ("nes", "pce"):
        if which not in (system, "all"):
            continue
        print(f"== {system} ==", flush=True)
        values, guest = measure(system, roms[system](), base / system)
        for name, value in values.items():
            print(f"  {system} {name}: {value / guest:.2f} host instructions/guest "
                  f"({value} / {guest})", flush=True)
        if count:
            c = counters(system, base / system, guest)
            print(f"  {system} per 1000 guest instructions: {c['lookups']:.2f} lookups, {c['entries']:.2f} entries, "
                  f"{c['fallbacks']:.2f} fallbacks; generated text {c['text_bytes']} bytes; "
                  f"{c['frame_ms']:.3f} ms/frame", flush=True)
        if n2n4n:
            extended[system] = measure_n2n4n(system, base)
    if json_path is not None:
        json_path.write_text(json.dumps(extended, indent=2, ensure_ascii=False))


if __name__ == "__main__":
    main()
