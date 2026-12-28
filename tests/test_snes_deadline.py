#!/usr/bin/env python3
"""SNES slice deadlines around JSR/RTS, precise and fast against the interpreter.

The synthetic 32 KiB LoROM is the CPU-only benchmark loop (10 instructions
with a RAM read/write and a JSR/RTS pair).  One CPU harness is compiled for
each generated project (precise and fast) and runs the same deadline first
with the interpreter and then with the recompiled dispatcher, comparing the
whole machine state (CPU registers, slow-clock residue, WRAM, PPU/APU, IRQ
lines and the stop cycle/PC).  Every deadline from 1 to 600 cycles is swept,
then the exact 2 000 000 and 20 000 000 cycle deadlines of the 6502-1a
witness.  The harness also exposes `--sync FILE` for `desync syncpoints`.
"""
from __future__ import annotations
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ENV = dict(os.environ, SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="dummy")
ENV.pop("DISPLAY", None)
ENV.pop("WAYLAND_DISPLAY", None)


def wait_cc():
    if os.environ.get("M0_WAIT_CC") != "1" or not shutil.which("pgrep"):
        return
    import time
    while True:
        n = 0
        for name in ("cc1plus", "cc1"):
            p = subprocess.run(["pgrep", "-x", name], capture_output=True, text=True)
            n += len([x for x in p.stdout.split() if x])
        if n < 2:
            return
        time.sleep(2)


def run(*args, stdout=True):
    if str(args[0]) in ("cmake", "ninja", "cc"):
        wait_cc()
    p = subprocess.run([str(a) for a in args], env=ENV, text=True,
                       capture_output=stdout)
    if p.returncode:
        print(p.stdout, p.stderr, sep="\n")
        raise SystemExit(f"failed: {' '.join(map(str, args))}")
    return p.stdout + p.stderr


def build_snes_rom():
    code = bytearray()
    labels = {}
    fix = []

    def emit(*bs):
        code.extend(bs)

    def label(name):
        labels[name] = 0x8000 + len(code)

    def rel8(op, target):
        at = 0x8000 + len(code)
        emit(op, 0)
        fix.append((len(code) - 1, target, at))

    def abs16(op, target):
        emit(op, 0, 0)
        fix.append((len(code) - 2, target, 0x8000 + len(code) - 2))

    emit(0x18, 0xFB)               # CLC; XCE
    emit(0xE2, 0x30)               # SEP #$30
    emit(0xA9, 0x5A, 0x85, 0x10)   # LDA #$5A; STA $10
    emit(0xA2, 0x00)               # LDX #0
    label("loop")
    emit(0xA5, 0x10)               # LDA $10
    emit(0x69, 0x37)               # ADC #$37
    emit(0x45, 0x10)               # EOR $10
    emit(0x85, 0x11)               # STA $11
    abs16(0x20, "helper")          # JSR helper
    emit(0x4A)                     # LSR A
    emit(0x45, 0x11)               # EOR $11
    emit(0x85, 0x10)               # STA $10
    rel8(0x80, "loop")             # BRA loop
    label("helper")
    emit(0xE6, 0x12)               # INC $12
    emit(0x60)                     # RTS
    for pos, target, at in fix:
        if target == "helper":
            addr = labels[target]
            code[pos] = addr & 0xFF
            code[pos + 1] = addr >> 8
            continue
        off = labels[target] - (at + 2)
        if not -128 <= off <= 127:
            raise ValueError((target, off))
        code[pos] = off & 0xFF
    rom = bytearray([0xEA] * 0x8000)
    rom[:len(code)] = code
    rom[0x7FD5] = 0x20
    rom[0x7FFC:0x7FFE] = (0x8000).to_bytes(2, "little")
    return bytes(rom)


HARNESS = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "snes.h"
#include "snes_config.h"
extern const uint8_t snes_rom[];
extern void snes_run(snes_cpu_t *, uint32_t);
#ifdef SNES_NATIVE
extern int snes_native;
#endif

static snes_t saved;
static FILE *syncf;
static uint64_t sync_clock;
static uint32_t sync_pc;
static int sync_have;

static void sync_log(uint32_t pc24, uint32_t cycles, uint32_t slow) {
    if (!syncf) return;
    const uint64_t clock = 6ULL * cycles + slow;
    if (sync_have && clock == sync_clock && pc24 == sync_pc) return;
    sync_have = 1; sync_clock = clock; sync_pc = pc24;
    fprintf(syncf, "sp %llu %06x\n", (unsigned long long)clock, pc24);
}

static void init_machine(void) {
    snes_init(snes_rom, SNES_ROM_SIZE, SNES_MAP, SNES_SRAM_BYTES,
              SNES_DSP1, SNES_SA1, SNES_FX, SNES_SDD1);
    snes_cpu_t *c = &machine.cpu;
    c->k = 0; c->pc = 0x8000; c->e = 0; c->p = 0x30; c->s = 0x1F00;
    c->d = 0; c->dbr = 0; c->a = 0; c->x = 0; c->y = 0;
    c->cycles = 0; c->slow = 0;
    machine.scanline = 100; machine.dram_done = 1;
    machine.hdma_triggered = 1; machine.hdma_init_triggered = 1;
    machine.s9x_idle_skip = 0; machine.mdma_mask = 0;
    machine.mdma_prefetched = 0; machine.mdma_fetch_pending = 0;
}

static uint32_t state_hash(void) {
    uint32_t h = 2166136261u;
#define MIX(v) do { h = (h ^ (uint8_t)(v)) * 16777619u; } while (0)
    MIX(machine.cpu.a); MIX(machine.cpu.a >> 8);
    MIX(machine.cpu.x); MIX(machine.cpu.x >> 8);
    MIX(machine.cpu.y); MIX(machine.cpu.y >> 8);
    MIX(machine.cpu.s); MIX(machine.cpu.s >> 8);
    MIX(machine.cpu.d); MIX(machine.cpu.d >> 8);
    MIX(machine.cpu.p); MIX(machine.cpu.pc); MIX(machine.cpu.pc >> 8);
    MIX(machine.cpu.k); MIX(machine.cpu.dbr); MIX(machine.cpu.e);
    for (unsigned i = 0; i < 4; i++) MIX(machine.cpu.cycles >> (8 * i));
    for (unsigned i = 0; i < 4; i++) MIX(machine.cpu.slow >> (8 * i));
    MIX(machine.cpu.mdr); MIX(machine.cpu.nmi_pending); MIX(machine.cpu.irq_line);
    MIX(machine.cpu.waiting); MIX(machine.cpu.halted);
    for (unsigned i = 0; i < sizeof machine.wram; i++) MIX(machine.wram[i]);
#undef MIX
    return h;
}

static void show(const char *tag) {
    const snes_cpu_t *c = &machine.cpu;
    printf("  %s cycles=%u slow=%u pc=%04x a=%04x x=%04x y=%04x s=%04x d=%04x p=%02x "
           "k=%02x dbr=%02x e=%u mdr=%02x nmi=%d irq=%d wait=%d halt=%d hash=%08x\n",
           tag, c->cycles, c->slow, c->pc, c->a, c->x, c->y, c->s, c->d, c->p,
           c->k, c->dbr, c->e, c->mdr, c->nmi_pending, c->irq_line,
           c->waiting, c->halted, state_hash());
}

static int sweep(long lo, long hi) {
    long bad = 0;
    for (long u = lo; u <= hi; u++) {
        init_machine(); snes_native = 0; snes_run(&machine.cpu, (uint32_t)u);
        machine.cpu.until = 0;
        memcpy(&saved, &machine, sizeof machine);
        init_machine(); snes_native = 1; snes_run(&machine.cpu, (uint32_t)u);
        machine.cpu.until = 0;
        if (memcmp(&saved, &machine, sizeof machine) != 0) {
            if (bad < 8) {
                printf("MISMATCH at deadline %ld\n", u);
                memcpy(&machine, &saved, sizeof machine); show("interp");
                init_machine(); snes_native = 1; snes_run(&machine.cpu, (uint32_t)u); show("native");
            }
            bad++;
        }
    }
    printf("sweep %ld..%ld mismatches=%ld\n", lo, hi, bad);
    return bad != 0;
}

int main(int argc, char **argv) {
    long lo = -1, hi = -1;
    uint32_t until = 2000000u;
    int interp = 0;
    const char *sync_path = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--sweep") && i + 2 < argc) {
            lo = atol(argv[++i]); hi = atol(argv[++i]);
        } else if (!strcmp(argv[i], "--until") && i + 1 < argc) {
            until = (uint32_t)strtoul(argv[++i], 0, 0);
        } else if (!strcmp(argv[i], "--sync") && i + 1 < argc) {
            sync_path = argv[++i];
        } else if (!strcmp(argv[i], "i")) interp = 1;
        else if (!strcmp(argv[i], "n")) interp = 0;
    }
    if (sync_path) {
        syncf = fopen(sync_path, "w");
        if (!syncf) { perror(sync_path); return 2; }
        snes_sync_trace = sync_log;
    }
    int rc = 0;
    if (lo >= 0) rc = sweep(lo, hi);
    else {
        init_machine();
        snes_native = !interp;
        snes_run(&machine.cpu, until);
        printf("cycles=%u pc=%04x a=%04x x=%04x y=%04x s=%04x d=%04x p=%02x "
               "k=%02x dbr=%02x e=%u slow=%u mdr=%02x nmi=%d irq=%d wait=%d halt=%d hash=%08x\n",
               machine.cpu.cycles, machine.cpu.pc, machine.cpu.a, machine.cpu.x,
               machine.cpu.y, machine.cpu.s, machine.cpu.d, machine.cpu.p,
               machine.cpu.k, machine.cpu.dbr, machine.cpu.e, machine.cpu.slow,
               machine.cpu.mdr, machine.cpu.nmi_pending, machine.cpu.irq_line,
               machine.cpu.waiting, machine.cpu.halted, state_hash());
    }
    if (syncf && fclose(syncf)) { perror(sync_path); rc = 2; }
    return rc;
}
"""


def main():
    m0recomp = pathlib.Path(sys.argv[1]).resolve()
    root = pathlib.Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else \
        pathlib.Path(tempfile.mkdtemp(prefix="snes_deadline_"))
    root.mkdir(parents=True, exist_ok=True)
    rom = root / "loop.sfc"
    rom.write_bytes(build_snes_rom())
    seed = root / "seed"
    run(m0recomp, "--system", "snes", rom, "--target", "desktop",
        "--output-prefix", "seed", "-o", seed, "--nes-interp")
    seed_build = root / "seed-build"
    run("cmake", "-G", "Ninja", "-S", seed / "host", "-B", seed_build,
        "-DCMAKE_BUILD_TYPE=Release")
    run("cmake", "--build", seed_build, "-j1")
    cov = root / "loop.cov"
    run(seed_build / "seed_host", "--frames", "2", "--interp", "--coverage", cov)
    files = ["snes.c", "snes_cpu.c", "snes_ppu.c", "snes_smp.c", "snes_dsp.c",
             "snes_dsp1.c", "snes_fx.c", "snes_sa1.c", "snes_sdd1.c",
             "snes_spc7110.c", "snes_obc1.c", "snes_rtc.c", "snes_upd.c",
             "snes_cx4.c", "snes_cart.c", "snes_gen.c"]
    flags = ["-O3", "-DNDEBUG", "-std=gnu11", "-ffp-contract=off", "-w",
             "-flto=auto", "-fno-fat-lto-objects"]
    if os.uname().machine in ("x86_64", "amd64"):
        flags += ["-march=x86-64-v3"]
    for mode, extra in (("precise", ["--meta-precise"]), ("fast", [])):
        proj = root / mode
        run(m0recomp, "--system", "snes", rom, "--target", "desktop",
            "--output-prefix", mode, "-o", proj, "--coverage", cov, *extra)
        main = proj / "deadline.c"
        main.write_text(HARNESS)
        src = proj / "src"
        exe = root / f"{mode}_deadline"
        run("cc", *flags, "-I", src, main, *[src / f for f in files], "-o", exe, "-lm")
        out = run(exe, "--sweep", "1", "600")
        print(f"{mode}: {out.strip()}")
        assert "mismatches=0" in out, out
        for until in (2_000_000, 20_000_000):
            out = run(exe, "--sweep", str(until), str(until))
            print(f"{mode} deadline {until}: {out.strip()}")
            assert "mismatches=0" in out, out
    print("snes deadline ok")


if __name__ == "__main__":
    main()
