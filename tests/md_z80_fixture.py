"""Synthetic Mega Drive cartridge whose sound Z80 does real work: the 68000
uploads a driver to Z80 RAM, then trades bytes with it under bus requests.  The
driver runs copy and checksum loops, calls, an IM 1 interrupt handler, patches
one of its own operands, writes the PSG and the YM2612 and waits for /INT.  The 68000 also swaps one of its opcodes
(RLCA/RRCA): two versions of the same code."""
from z80asm import Asm

DRIVER = """
    di
    im 1
    ld sp,0x1ff0
    ld d,0
    ld c,1
    ei
    jp main
    org 0x38
    push af
    push hl
    ld hl,0x1f02
    inc (hl)
    pop hl
    pop af
    ei
    reti
main:
    ld hl,0x1000
    ld b,64
fill:
    ld a,b
    add a,c
    ld (hl),a
    inc hl
    djnz fill
    ld hl,0x1000
    ld b,64
    xor a
sum:
    add a,(hl)
    rlca
    xor b
    inc hl
    djnz sum
    ld c,a
    ld (0x1f00),a
    ld hl,0x1000
    ld de,0x1100
    ld bc,32
    ldir
    call mix
    ld a,(0x1f01)
    ld (patch+1),a
patch:
    ld a,0
    add a,c
    ld c,a
    and 15
    or 0x90
    ld (0x7f11),a
    ld a,0x22
    ld (0x4000),a
    ld a,c
    ld (0x4001),a
    ld a,(0x1f02)
    cp d
    jr z,main
    ld d,a
wait:
    ld a,(0x1f02)
    cp d
    jr z,wait
    jp main
mix:
    push bc
    ld hl,0x1100
    ld de,0x1200
    ld b,16
mixloop:
    ld a,(de)
    add a,(hl)
    rra
    ld (de),a
    inc hl
    inc de
    djnz mixloop
    pop bc
    ret
"""


def driver():
    asm = Asm(0x400)
    asm.assemble(DRIVER)
    return bytes(asm.rom)


def z80_image():
    code = driver()
    swapped = code.index(bytes((0x86, 0x07))) + 1          # ADD A,(HL); RLCA
    rom = bytearray(0x1000)

    def put(at, *words):
        for w in words:
            rom[at:at + 2] = (w & 0xffff).to_bytes(2, "big")
            at += 2
        return at

    put(0, 0x00ff, 0xfe00, 0x0000, 0x0200)
    for vector in range(2, 64):
        put(vector * 4, 0x0000, 0x0300)
    put(0x300, 0x4e73)                                     # RTE
    at = put(0x200, 0x46fc, 0x2700,                        # MOVE #$2700,SR
             0x33fc, 0x0100, 0x00a1, 0x1100,               # bus request
             0x33fc, 0x0100, 0x00a1, 0x1200,               # reset off
             0x207c, 0x0000, 0x0400,                       # MOVEA.L #driver,A0
             0x43f9, 0x00a0, 0x0000,                       # LEA $A00000,A1
             0x303c, len(code) - 1, 0x12d8, 0x51c8, 0xfffc,
             0x33fc, 0x0000, 0x00a1, 0x1200,               # reset
             0x303c, 0x0040, 0x51c8, 0xfffe,
             0x33fc, 0x0100, 0x00a1, 0x1200,
             0x33fc, 0x0000, 0x00a1, 0x1100)               # release
    loop = at
    at = put(at, 0x303c, 0x0bff, 0x51c8, 0xfffe,
             0x5201,                                       # ADDQ.B #1,D1
             0x33fc, 0x0100, 0x00a1, 0x1100,
             0x13c1, 0x00a0, 0x1f01,
             0x1601, 0x0203, 0x0008, 0x0003, 0x0007,       # D3 = RLCA or RRCA
             0x13c3, 0x00a0, swapped,
             0x1439, 0x00a0, 0x1f00,
             0x33fc, 0x0000, 0x00a1, 0x1100,
             0x13c2, 0x00ff, 0x0000)
    put(at, 0x6000, loop - (at + 2))
    rom[0x400:0x400 + len(code)] = code
    rom[0x100:0x110] = b"SEGA MEGA DRIVE "
    return bytes(rom)
