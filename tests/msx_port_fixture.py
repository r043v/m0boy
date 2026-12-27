"""Synthetic MSX1 cartridge for the true-port tests and measurements.

The program sets screen 2 directly through the VDP ports (no BIOS call
spending thousands of cycles in setup), writes a tile, its colour and a
name-table row, sets the AY-3-8910 to a constant non-silent level (tone and
noise disabled, channel A volume 15), then every frame calls a drawing
subroutine that changes the tile pattern and a name entry, runs a register
compute loop and waits for VBlank by polling the VDP status port ($99).
No ROM or ROM-derived data: every byte is assembled here."""
from __future__ import annotations
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from z80asm import Asm  # noqa: E402

TILE = bytes([0xAA, 0x55, 0xF0, 0x0F, 0xCC, 0x33, 0x81, 0x7E])
COLOUR = bytes([0xF1] * 8)
NAMES = bytes([1] * 32)


def _vdp_addr(addr: int) -> str:
    return (f"    ld a,{addr & 0xff:#x}\n    out (0x99),a\n"
            f"    ld a,{0x40 | (addr >> 8):#x}\n    out (0x99),a\n")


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
    ld (0xe100),a
"""
    hook = ""
    if wait == "halt":
        main = """    ei
main:
    halt
    call draw
""" + compute + """    jr main
isr:
    ret
"""
        hook = """    ld a,0xc3
    ld (0xfd9f),a
    ld hl,isr
    ld (0xfda0),hl
"""
    else:
        main = """    di
main:
wait_vbl:
    in a,(0x99)
    and 0x80
    jr z,wait_vbl
    call draw
""" + compute + """    jr main
"""
    regs = ""
    for r, v in enumerate((0x02, 0xE0, 0x06, 0xFF, 0x03, 0x36, 0x07, 0x04)):
        regs += f"    ld a,{v:#x}\n    out (0x99),a\n    ld a,{0x80 | r:#x}\n    out (0x99),a\n"
    return f"""
org 0x4000
    db 0x41,0x42
    dw init
    dw 0
    dw 0
    dw 0
    db 0,0,0,0,0,0

org 0x4010
init:
    ; AY-3-8910 first: tone/noise disabled, channel A constant 15
    ld a,7
    out (0xa0),a
    ld a,0x3f
    out (0xa1),a
    ld a,8
    out (0xa0),a
    ld a,0x0f
    out (0xa1),a
    ld a,9
    out (0xa0),a
    ld a,0
    out (0xa1),a
    ld a,10
    out (0xa0),a
    ld a,0
    out (0xa1),a
    ; screen 2 VDP registers
{regs}    ; tile 1 pattern at 0008
{_vdp_addr(0x0008)}    ld hl,tile
    ld b,8
pat_loop:
    ld a,(hl)
    out (0x98),a
    inc hl
    djnz pat_loop
    ; tile 1 colour at 2008
{_vdp_addr(0x2008)}    ld hl,colour
    ld b,8
col_loop:
    ld a,(hl)
    out (0x98),a
    inc hl
    djnz col_loop
    ; first name row at 1800: tile 1
{_vdp_addr(0x1800)}    ld hl,names
    ld b,32
name_loop:
    ld a,(hl)
    out (0x98),a
    inc hl
    djnz name_loop
    xor a
    ld (0xe000),a
    ld a,0x5a
    ld (0xe100),a
{hook}{main}
draw:
    ld hl,0xe000
    inc (hl)
    ; rewrite the tile's first pattern byte with the frame counter
{_vdp_addr(0x0008)}    ld a,(hl)
    xor 0xa5
    out (0x98),a
    ; rewrite the first name-table entry between tiles 0 and 1
{_vdp_addr(0x1800)}    ld a,(hl)
    and 0x01
    out (0x98),a
    ret

tile:
    db {','.join(str(b) for b in TILE)}
colour:
    db {','.join(str(b) for b in COLOUR)}
names:
    db {','.join(str(b) for b in NAMES)}
"""


def assemble(source: str, size: int = 0x10000):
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


def fixture(compute_iters: int = 64, wait: str = "poll"):
    rom, starts = assemble(make_source(compute_iters, wait))
    return rom[0x4000:0x8000], starts


if __name__ == '__main__':
    rom, starts = fixture()
    print(len(rom), len(starts), hex(min(starts)), hex(max(starts)))
