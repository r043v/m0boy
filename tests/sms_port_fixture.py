"""Synthetic Master System cartridge for the SMS true-port tests and metrics.

The program initialises VDP (mode 4, palette, tiles, name table) and the PSG,
waits for VBlank by polling the VDP status port ($BF), calls a subroutine that
draws (enables display, scroll, map entry) and runs a register compute loop.
No ROM or ROM-derived data: every byte is assembled here."""
from __future__ import annotations
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from z80asm import Asm  # noqa: E402

PALETTE = bytes([
    0x00, 0x00, 0x3F, 0x3F, 0x00, 0x30, 0x03, 0x00,
    0x3F, 0x03, 0x00, 0x3C, 0x0F, 0x33, 0x33, 0x0F,
    0x00, 0x00, 0x3F, 0x3F, 0x00, 0x30, 0x03, 0x00,
    0x3F, 0x03, 0x00, 0x3C, 0x0F, 0x33, 0x33, 0x0F,
])

# three tiles of 32 bytes (4 bitplanes interleaved per row)
TILES = bytearray(32 * 3)
for r in range(8):
    TILES[32 + r * 4] = 0xFF       # tile 1: colour 1
    TILES[64 + r * 4 + 1] = 0xFF   # tile 2: colour 2
NAMES = bytes([1, 0, 2, 0] * 16)   # 32 entries alternating tiles 1/2


def make_source(compute_iters: int, wait: str = "poll") -> str:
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
        r1 = "0x60"
        draw_r1 = "0x60"
        irq_code = """    push af
    in a,(0xbf)
    pop af
    ei
    reti"""
        main_code = """    ei
main:
    halt
    call draw
""" + compute + """    jr main
"""
    else:
        r1 = "0x00"
        draw_r1 = "0x40"
        irq_code = "    reti"
        main_code = """main:
wait1:
    in a,(0x7e)
    cp 0xc1
    jr nz,wait1
    call draw
""" + compute + """wait2:
    in a,(0x7e)
    cp 0xc1
    jr z,wait2
    jr main
"""
    return f"""
org 0
    di
    im 1
    ld sp,0xdff0
    jp init

org 0x38
{irq_code}
org 0x66
    retn

org 0x100
init:
    ; PSG tone 0 held high (period 0) at full volume: constant non-silent
    ld a,0x80
    out (0x7f),a
    ld a,0x00
    out (0x7f),a
    ld a,0x90
    out (0x7f),a
    ld hl,vdp_regs
    ld b,11
    ld c,0x80
regs:
    ld a,(hl)
    out (0xbf),a
    ld a,c
    out (0xbf),a
    inc hl
    inc c
    djnz regs
    ld a,0x00
    out (0xbf),a
    ld a,0xc0
    out (0xbf),a
    ld hl,palette
    ld b,32
pal_loop:
    ld a,(hl)
    out (0xbe),a
    inc hl
    djnz pal_loop
    ld a,0x00
    out (0xbf),a
    ld a,0x40
    out (0xbf),a
    ld hl,tiles
    ld b,96
tile_loop:
    ld a,(hl)
    out (0xbe),a
    inc hl
    djnz tile_loop
    ld a,0x00
    out (0xbf),a
    ld a,0x7b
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
{main_code}

draw:
    ; VDP register 1: display on, mode 4
    ld a,{draw_r1}
    out (0xbf),a
    ld a,0x81
    out (0xbf),a
    ld hl,0xc000
    inc (hl)
    ld a,(hl)
    ld b,a
    ld a,(0xc100)
    xor b
    out (0xbf),a
    ld a,0x88
    out (0xbf),a
    ld a,0x00
    out (0xbf),a
    ld a,0x7b
    out (0xbf),a
    ld a,b
    and 0x01
    inc a
    out (0xbe),a
    xor a
    out (0xbe),a
    ret

vdp_regs:
    db 0x26,{r1},0xff,0xff,0xff,0xff,0xfb,0x00,0x00,0x00,0xff
palette:
    db {','.join(str(b) for b in PALETTE)}
tiles:
    db {','.join(str(b) for b in TILES)}
names:
    db {','.join(str(b) for b in NAMES)}
"""


def assemble(source: str, size: int = 0x8000):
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
                addr = pc if pc < 0x8000 else 0x8000 + (pc & 0x3fff)
                asm.labels[line[:-1]] = addr
                continue
            parts = line.split(None, 1)
            op = parts[0]
            if op == 'org':
                pc = asm.value(parts[1], True)
                continue
            addr = pc if pc < 0x8000 else 0x8000 + (pc & 0x3fff)
            if op in ('db', 'dw'):
                vals = [asm.value(t, final) for t in parts[1].split(',')]
                data = bytes(x & 255 for x in vals) if op == 'db' else b''.join(
                    bytes([x & 255, (x >> 8) & 255]) for x in vals)
            else:
                if final:
                    starts.append(addr)
                data = bytes(asm.encode(line, addr, final))
            if final:
                asm.rom[pc:pc + len(data)] = data
            pc += len(data)
    return bytes(asm.rom), sorted(set(starts))


def fixture(compute_iters: int = 64, wait: str = "poll"):
    return assemble(make_source(compute_iters, wait))


if __name__ == '__main__':
    rom, starts = fixture()
    print(len(rom), len(starts), hex(min(starts)), hex(max(starts)))
