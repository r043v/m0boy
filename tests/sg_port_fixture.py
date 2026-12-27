"""Synthetic SG-1000 cartridge for the true-port tests and measurements.

The program initialises the TMS9918A (graphics I, pattern/colour/name tables)
and the SN76489 (tone 0 period 0, full volume: constant non-silent output),
then every frame waits for VBlank through HALT, calls a drawing subroutine
that changes a tile pattern and a name-table entry, and runs a register
compute loop.  No ROM or ROM-derived data: every byte is assembled here."""
from __future__ import annotations
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from z80asm import Asm  # noqa: E402

PATTERN = bytes([0xAA, 0x55] * 4)   # tile 1: checker rows
NAMES = bytes([1, 2] * 32)           # first two name-table rows


def make_source(compute_iters: int, wait: str = "halt") -> str:
    compute = f"""    ld a,0x3d
    ld c,0x5a
    ld b,{compute_iters}
compute:
    add a,c
    xor 0xa5
    rlca
    ld c,a
    dec b
    jr nz,compute
    ld (0xc100),a
"""
    if wait == "halt":
        main = """    ei
main:
    halt
    call draw
""" + compute + """    jr main
"""
        irq = """    push af
    in a,(0xbf)
    pop af
    ei
    reti"""
    else:
        main = """main:
    call draw
""" + compute + """wait_vbl:
    in a,(0xbf)
    and 0x80
    jr z,wait_vbl
    jr main
"""
        irq = "    reti"
    return f"""
org 0
    di
    im 1
    ld sp,0xdff0
    jp init

org 0x38
{irq}
org 0x66
    retn

org 0x100
init:
    ; SN76489: tone 0 period 0, full volume (constant non-silent)
    ld a,0x80
    out (0x7f),a
    ld a,0x00
    out (0x7f),a
    ld a,0x90
    out (0x7f),a
    ; TMS9918A registers: graphics I, display on, VBlank IRQ on
    ld hl,vdp_regs
    ld b,8
    ld c,0x80
regs:
    ld a,(hl)
    out (0xbf),a
    ld a,c
    out (0xbf),a
    inc hl
    inc c
    djnz regs
    ; pattern tile 1 at 0008
    ld a,0x08
    out (0xbf),a
    ld a,0x40
    out (0xbf),a
    ld hl,pattern
    ld b,8
pat_loop:
    ld a,(hl)
    out (0xbe),a
    inc hl
    djnz pat_loop
    ; colour table entries for tiles 0-7 at 2000: white on blue
    ld a,0x00
    out (0xbf),a
    ld a,0x60
    out (0xbf),a
    ld b,8
    ld a,0xf4
col_loop:
    out (0xbe),a
    djnz col_loop
    ; name table at 1800: two rows of tiles 1/2
    ld a,0x00
    out (0xbf),a
    ld a,0x58
    out (0xbf),a
    ld hl,names
    ld b,64
name_loop:
    ld a,(hl)
    out (0xbe),a
    inc hl
    djnz name_loop
    xor a
    ld (0xc000),a
    ld a,0x5a
    ld (0xc100),a
{main}

draw:
    ld hl,0xc000
    inc (hl)
    ; change the tile 1 pattern first byte from the frame counter
    ld a,0x08
    out (0xbf),a
    ld a,0x40
    out (0xbf),a
    ld a,(hl)
    xor 0xa5
    out (0xbe),a
    ; change the first name-table entry to tile 1 or 2
    ld a,0x00
    out (0xbf),a
    ld a,0x58
    out (0xbf),a
    ld a,(hl)
    and 0x01
    inc a
    out (0xbe),a
    ret

vdp_regs:
    db 0x00,0x60,0x06,0x80,0x00,0x36,0x07,0x01
pattern:
    db {','.join(str(b) for b in PATTERN)}
names:
    db {','.join(str(b) for b in NAMES)}
"""


def assemble(source: str, size: int = 0x4000):
    asm = Asm(size)
    starts: list[int] = []
    asm.labels = {}
    for final in (False, True):
        pc = 0
        for raw in source.splitlines():
            line = raw.split(';')[0].strip().lower()
            if not line:
                continue
            if line.endswith(':'):
                asm.labels[line[:-1]] = pc
                continue
            parts = line.split(None, 1)
            if parts[0] == 'org':
                pc = asm.value(parts[1], True)
                continue
            if parts[0] in ('db', 'dw'):
                vals = [asm.value(t, final) for t in parts[1].split(',')]
                data = bytes(x & 255 for x in vals) if parts[0] == 'db' else b''.join(
                    bytes([x & 255, (x >> 8) & 255]) for x in vals)
            else:
                if final:
                    starts.append(pc)
                data = bytes(asm.encode(line, pc, final))
            if final:
                asm.rom[pc:pc + len(data)] = data
            pc += len(data)
    return bytes(asm.rom), sorted(set(starts))


def fixture(compute_iters: int = 64, wait: str = "halt"):
    return assemble(make_source(compute_iters, wait))


if __name__ == '__main__':
    rom, starts = fixture()
    print(len(rom), len(starts), hex(min(starts)), hex(max(starts)))
