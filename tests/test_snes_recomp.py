#!/usr/bin/env python3
"""SNES total recompilation: every 65C816 opcode under every width/mode
context is generated from coverage and matches the interpreter instruction
for instruction (registers, flags, cycles, memory and open-bus MDR)."""
import pathlib
import shutil
import subprocess
import sys
import tempfile

# 8 contexts cover K/DBR/D and all M/X/E combinations used by the hardware:
# (K, DBR, D, M, X, E)
CONTEXTS = [
    (0x00, 0x7E, 0x0000, 0, 0, 0),
    (0x80, 0x7E, 0x0040, 0, 0, 0),
    (0x00, 0x00, 0x0000, 1, 1, 0),
    (0x80, 0x00, 0x0040, 1, 1, 0),
    (0x00, 0x7E, 0x0040, 1, 0, 0),
    (0x80, 0x7E, 0x0000, 0, 1, 0),
    (0x00, 0x7E, 0x0000, 1, 1, 1),
    (0x80, 0x00, 0x0040, 1, 1, 1),
]

# C harness: one test slot per opcode at $00:9000 + op*8 and $80:9000+op*8.
# The slots are [opcode, 1, 0, ...]; a zero byte is BRK and stops the
# generator's static follow, while the operand value 1 exercises nonzero
# addresses/immediates and stays in WRAM for every context below.
HARNESS = r'''
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "snes.h"
#include "snes_gen.h"
#include "snes_config.h"
extern const uint8_t snes_rom[];

typedef struct { uint8_t k, dbr, e, m, x; uint16_t d; } Ctx;
static const Ctx ctxs[] = {
    {0x00,0x7E,0,0,0,0x0000}, {0x80,0x7E,0,0,0,0x0040},
    {0x00,0x00,0,1,1,0x0000}, {0x80,0x00,0,1,1,0x0040},
    {0x00,0x7E,0,1,0,0x0040}, {0x80,0x7E,0,0,1,0x0000},
    {0x00,0x7E,1,1,1,0x0000}, {0x80,0x00,1,1,1,0x0040},
};
static snes_t base, snap, out_i, out_n;

static void prep(int op, const Ctx *c) {
    machine = base;
    snes_cpu_t *cpu = &machine.cpu;
    cpu->k = c->k; cpu->dbr = c->dbr; cpu->d = c->d; cpu->e = c->e;
    cpu->p = (uint8_t)(0xCF | (c->m ? 0x20 : 0) | (c->x ? 0x10 : 0));
    if (c->e) cpu->p |= 0x30;
    cpu->pc = (uint16_t)(0x9000 + op * 8);
    cpu->a = 0x1234; cpu->x = c->x ? 0x00F0 : 0xF0F0; cpu->y = c->x ? 0x0011 : 0x1122;
    cpu->s = 0x1F00; cpu->cycles = 1000; cpu->until = 1001; cpu->slow = 0; cpu->mdr = 0x5A;
    cpu->halted = cpu->waiting = 0; cpu->nmi_pending = cpu->irq_line = 0;
    cpu->nmi_enable = cpu->vblank_flag = 0; cpu->vec_custom = 0;
    machine.mdma_mask = machine.mdma_prefetched = machine.mdma_fetch_pending = 0;
    machine.mdma_prefetch = 0;
    /* keep the interpreter's virtual HDMA bus out of the synthetic slice */
    machine.hdma_init_triggered = machine.hdma_triggered = 1;
    for (unsigned i = 0; i < sizeof machine.wram; i++) machine.wram[i] = (uint8_t)(i * 37u + 0x5A);
    for (unsigned o = 0; o < 4; o++) {
        machine.wram[(c->d + o) & 0x1fff] = 0;
        machine.wram[(0x1F00 + o) & 0x1fff] = 0;
        machine.wram[o] = 0;
    }
    for (unsigned i = 0; i < sizeof machine.vram; i++) machine.vram[i] = (uint8_t)(i * 13u + 7);
    for (unsigned i = 0; i < sizeof machine.cgram; i++) machine.cgram[i] = (uint8_t)i;
    for (unsigned i = 0; i < sizeof machine.oam; i++) machine.oam[i] = (uint8_t)i;
    for (unsigned i = 0; i < sizeof machine.sram; i++) machine.sram[i] = (uint8_t)(i * 7u);
    snap = machine;
}

static void report_diff(int op, int ci, const snes_t *a, const snes_t *b) {
    const unsigned char *pa = (const unsigned char *)a, *pb = (const unsigned char *)b;
    for (size_t i = 0; i < sizeof(snes_t); i++) {
        if (pa[i] != pb[i]) {
            printf("op=%02x ctx=%d first diff at snes_t+0x%zx: interp=%02x native=%02x\n",
                   op, ci, i, pa[i], pb[i]);
            printf("  native: pc=%04x k=%02x a=%04x x=%04x y=%04x s=%04x d=%04x dbr=%02x p=%02x e=%02x cyc=%u slow=%u mdr=%02x\n",
                   b->cpu.pc, b->cpu.k, b->cpu.a, b->cpu.x, b->cpu.y, b->cpu.s, b->cpu.d,
                   b->cpu.dbr, b->cpu.p, b->cpu.e, b->cpu.cycles, b->cpu.slow, b->cpu.mdr);
            printf("  interp: pc=%04x k=%02x a=%04x x=%04x y=%04x s=%04x d=%04x dbr=%02x p=%02x e=%02x cyc=%u slow=%u mdr=%02x\n",
                   a->cpu.pc, a->cpu.k, a->cpu.a, a->cpu.x, a->cpu.y, a->cpu.s, a->cpu.d,
                   a->cpu.dbr, a->cpu.p, a->cpu.e, a->cpu.cycles, a->cpu.slow, a->cpu.mdr);
            return;
        }
    }
}

int main(void) {
    snes_init(snes_rom, SNES_ROM_SIZE, SNES_MAP, SNES_SRAM_BYTES, SNES_DSP1, SNES_SA1, SNES_FX, SNES_SDD1);
    base = machine;
    int fails = 0, total = 0;
    for (int op = 0; op < 256; op++) {
        for (int ci = 0; ci < (int)(sizeof ctxs / sizeof ctxs[0]); ci++) {
            total++;
            prep(op, &ctxs[ci]);
            const uint32_t pc24 = (uint32_t)ctxs[ci].k << 16 | (0x9000 + op * 8);
            const uint64_t ctx = snes_ctx_key(&machine.cpu);
            const int entry = snes_gen_lookup(pc24, ctx);
            if (entry < 0) {
                printf("missing entry op=%02x ctx=%d pc=%06x ctx=%010llx\n",
                       op, ci, pc24, (unsigned long long)ctx);
                fails++;
                continue;
            }
            snes_interp_run(&machine.cpu, machine.cpu.cycles + 1u);
            out_i = machine;
            machine = snap;
            const uint32_t until = 1001;
            machine.cpu.until = until;
            machine.cpu.cycles = 1000;
            const int32_t budget = snes_gen_enter(entry, (int32_t)(until - machine.cpu.cycles));
            machine.cpu.cycles = until - (uint32_t)budget;
            out_n = machine;
            if (memcmp(&out_i, &out_n, sizeof out_i)) {
                report_diff(op, ci, &out_i, &out_n);
                if (++fails >= 32) {
                    printf("checked %d cases, stopped after %d failures\n", total, fails);
                    return 1;
                }
            }
        }
    }
    printf("checked %d opcode/context cases, %d failures\n", total, fails);
    return fails != 0;
}
'''

SOURCES = [
    'snes.c', 'snes_cpu.c', 'snes_ppu.c', 'snes_smp.c', 'snes_dsp.c', 'snes_dsp1.c',
    'snes_fx.c', 'snes_sa1.c', 'snes_sdd1.c', 'snes_spc7110.c', 'snes_obc1.c',
    'snes_rtc.c', 'snes_upd.c', 'snes_cx4.c',
    'snes_cart.c', 'snes_gen.c',
]


def ctxpack(k, dbr, d, p, e):
    return (k | (dbr << 8) | (d << 16) |
            (((1 if p & 0x20 else 0) | (2 if p & 0x10 else 0) | (4 if e else 0)) << 32))


def main():
    if len(sys.argv) != 2:
        sys.exit('usage: test_snes_recomp.py M0RECOMP')
    m0recomp = pathlib.Path(sys.argv[1])
    with tempfile.TemporaryDirectory(prefix='snes-recomp-') as tmp:
        root = pathlib.Path(tmp)
        rom = bytearray([0xEA] * 0x8000)
        for op in range(256):
            off = 0x1000 + op * 8
            rom[off:off + 8] = bytes([op, 0x01, 0, 0, 0, 0, 0, 0])
        rom[0x7FD5] = 0x20
        rom[0x7FD6] = 0x00
        rom[0x7FFC:0x7FFE] = bytes([0x00, 0x90])
        for vec in (0x7FE4, 0x7FE6, 0x7FEA, 0x7FEE, 0x7FF4, 0x7FF6, 0x7FFA, 0x7FFE):
            rom[vec] = 0x00
            rom[vec + 1] = 0x90
        image = root / 'all.sfc'
        image.write_bytes(rom)

        # deepeel coverage v1: bank offset flags hits @address ~context; both
        # mirrors ($00 and $80) name the same LoROM bytes
        lines = ['# deepeel snes coverage v1 (test): bank offset flags hits @address ~context']
        for op in range(256):
            for k, dbr, d, m, x, e in CONTEXTS:
                p = 0xCF | (0x20 if m else 0) | (0x10 if x else 0)
                if e:
                    p |= 0x30
                pc = (k << 16) | (0x9000 + op * 8)
                lines.append(f'00 {0x1000 + op * 8:04x} 21 1 @{pc:06x} ~{ctxpack(k, dbr, d, p, e):010x}')
        coverage = root / 'coverage.txt'
        coverage.write_text('\n'.join(lines) + '\n')

        project = root / 'project'
        gen = subprocess.run(
            [str(m0recomp), '--system', 'snes', str(image), '--target', 'desktop',
             '--output-prefix', 'probe', '-o', str(project), '--meta-precise',
             '--coverage', str(coverage)],
            text=True, capture_output=True)
        if gen.returncode:
            sys.exit(f"generation failed:\n{gen.stdout}\n{gen.stderr}")

        harness = project / 'recomp_verify.c'
        harness.write_text(HARNESS)
        src = project / 'src'
        exe = project / 'recomp_verify'
        cc = subprocess.run(
            ['cc', '-O0', '-std=gnu11', '-I', str(src), '-o', str(exe), str(harness)] +
            [str(src / s) for s in SOURCES] + ['-lm'],
            text=True, capture_output=True)
        if cc.returncode:
            sys.exit(f"compile failed:\n{cc.stderr}")
        run = subprocess.run([str(exe)], text=True, capture_output=True, timeout=180)
        sys.stdout.write(run.stdout)
        sys.stderr.write(run.stderr)
        if run.returncode:
            sys.exit(run.returncode)
        if 'checked 2048 opcode/context cases, 0 failures' not in run.stdout:
            sys.exit('unexpected verification summary')


if __name__ == '__main__':
    main()
