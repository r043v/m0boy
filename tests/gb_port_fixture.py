"""Synthetic DMG cartridge for the true-port tests and measurements.

The program initialises the PPU and APU, then every frame waits for VBlank
with a polling loop, runs an arithmetic/compute loop that updates WRAM and
draws (tile map / scroll / tile pattern).  No ROM or ROM-derived data: every
byte is assembled here."""
from __future__ import annotations

NINTENDO_LOGO = bytes([
    0xCE, 0xED, 0x66, 0x66, 0xCC, 0x0D, 0x00, 0x0B, 0x03, 0x73, 0x00, 0x83,
    0x00, 0x0C, 0x00, 0x0D, 0x00, 0x08, 0x11, 0x1F, 0x88, 0x89, 0x00, 0x0E,
    0xDC, 0xCC, 0x6E, 0xE6, 0xDD, 0xDD, 0xD9, 0x99, 0xBB, 0xBB, 0x67, 0x63,
    0x6E, 0x0E, 0xEC, 0xCC, 0xDD, 0xDC, 0x99, 0x9F, 0xBB, 0xB9, 0x33, 0x3E,
])


class Asm:
    """One call to e() is one instruction (or data), so starts are exact."""
    def __init__(self, base: int = 0x150):
        self.base = base
        self.code = bytearray()
        self.labels: dict[str, int] = {}
        self.fixups: list[tuple[int, str, str]] = []
        self.starts: list[int] = []

    @property
    def pc(self) -> int:
        return self.base + len(self.code)

    def label(self, name: str) -> None:
        self.labels[name] = self.pc

    def e(self, *data: int) -> None:
        self.starts.append(self.pc)
        self.code += bytes(d & 0xFF for d in data)

    def jr(self, op: int, label: str) -> None:
        self.starts.append(self.pc)
        self.code.append(op)
        self.fixups.append((len(self.code), label, 'rel'))
        self.code.append(0)

    def jp(self, label: str) -> None:
        self.starts.append(self.pc)
        self.code.append(0xC3)
        self.fixups.append((len(self.code), label, 'abs'))
        self.code += b'\0\0'

    def resolve(self) -> bytes:
        for off, name, kind in self.fixups:
            value = self.labels[name]
            if kind == 'abs':
                self.code[off] = value & 0xFF
                self.code[off + 1] = value >> 8
            else:
                disp = value - (self.base + off + 1)
                assert -128 <= disp <= 127, (name, disp)
                self.code[off] = disp & 0xFF
        return bytes(self.code)


def fixture(compute_iters: int = 48, wait: str = 'poll') -> tuple[bytes, list[int]]:
    a = Asm()
    # ---- init ----
    a.e(0xF3)                    # di
    a.e(0x31, 0xF0, 0xDF)        # ld sp,$DFF0
    a.e(0xAF)                    # xor a
    a.e(0xE0, 0x40)              # ldh (LCDC),a: LCD off during init
    # tile 1 at 8010: 8 rows of checker pattern; tile 2 at 8020 stripes
    a.e(0x21, 0x10, 0x80)        # ld hl,$8010
    a.e(0x16, 0x08)              # ld d,8
    a.label('tile1')
    a.e(0x3E, 0xAA)              # ld a,$AA
    a.e(0x22)                    # ld (hl+),a
    a.e(0x3E, 0x55)              # ld a,$55
    a.e(0x22)                    # ld (hl+),a
    a.e(0x15)                    # dec d
    a.jr(0x20, 'tile1')
    a.e(0x21, 0x20, 0x80)
    a.e(0x16, 0x08)
    a.label('tile2')
    a.e(0x3E, 0x0F)
    a.e(0x22)
    a.e(0x3E, 0xF0)
    a.e(0x22)
    a.e(0x15)
    a.jr(0x20, 'tile2')
    # map 9800: first 16 entries alternating tiles 1 and 2 (unrolled so
    # the LCD-off init stays under the first off-frame virtual event)
    a.e(0x21, 0x00, 0x98)        # ld hl,$9800
    for i in range(16):
        a.e(0x3E, 1 if i % 2 == 0 else 2)
        a.e(0x22)
    # palette BGP=$E4, scroll 0, LCD on: BG on, map 9800, tiles 8000
    a.e(0x3E, 0xE4)
    a.e(0xE0, 0x47)
    a.e(0xAF)
    a.e(0xE0, 0x42)
    a.e(0xE0, 0x43)
    a.e(0x3E, 0x91)
    a.e(0xE0, 0x40)
    # sound: power on, channel 1 square at period $700, volume 15, both outs
    a.e(0x3E, 0x80)
    a.e(0xE0, 0x26)              # NR52
    a.e(0x3E, 0x80)
    a.e(0xE0, 0x11)              # NR11 duty 50%
    a.e(0x3E, 0xF0)
    a.e(0xE0, 0x12)              # NR12 volume 15
    a.e(0x3E, 0x00)
    a.e(0xE0, 0x13)              # NR13
    a.e(0x3E, 0x87)
    a.e(0xE0, 0x14)              # NR14 trigger
    a.e(0x3E, 0x11)
    a.e(0xE0, 0x25)              # NR51
    a.e(0x3E, 0x77)
    a.e(0xE0, 0x24)              # NR50
    # frame counter in WRAM C000, scratch in C100
    a.e(0xAF)
    a.e(0xEA, 0x00, 0xC0)
    a.e(0x3E, 0x5A)
    a.e(0xEA, 0x00, 0xC1)
    # ---- main ----
    if wait == 'halt':
        a.e(0xAF)
        a.e(0xE0, 0x0F)          # xor a; ldh (IF),a: clear the post-boot VBlank flag
        a.e(0x3E, 0x01)
        a.e(0xEA, 0xFF, 0xFF)    # ld ($FFFF),a: IE = VBlank
        a.e(0xFB)                # ei
        a.label('frame_loop')
        a.e(0x76)                # halt (wait for VBlank via the event)
    else:
        a.label('wait_vblank')
        a.e(0xF0, 0x44)              # ldh a,(LY)
        a.e(0xFE, 0x91)              # cp 145: a line with no event of its own
        a.jr(0x20, 'wait_vblank')    # jr nz
    a.e(0xFA, 0x00, 0xC0)        # ld a,(C000)
    a.e(0x3C)                    # inc a
    a.e(0xEA, 0x00, 0xC0)        # ld (C000),a
    a.e(0x47)                    # ld b,a
    a.e(0xFA, 0x00, 0xC1)        # ld a,(C100) (computed last frame)
    a.e(0xA8)                    # xor b
    a.e(0xE0, 0x43)              # ldh (SCX),a
    a.e(0xCD, 0x00, 0x00)        # call update_tile (patched below)
    call_patch = len(a.code) - 2
    a.e(0x6F)                    # ld l,a
    a.e(0x26, 0x98)              # ld h,$98
    a.e(0x77)                    # ld (hl),a
    a.e(0x3E, 0x2C)
    a.e(0xEA, 0x10, 0x80)        # ld ($8010),a
    # compute loop after the draw: register arithmetic only (no memory
    # side effect, but A is carried across iterations so it is not a wait
    # or delay loop); its result feeds the next frame's scroll
    a.e(0x3E, 0x3D)              # ld a,$3D
    a.e(0x06, 0x5A)              # ld b,$5A
    a.e(0x11, compute_iters & 0xFF, (compute_iters >> 8) & 0xFF)  # ld de,iters (16-bit)
    a.label('compute')
    a.e(0x80)                    # add a,b
    a.e(0xCB, 0x37)              # swap a
    a.e(0x4F)                    # ld c,a
    a.e(0x79)                    # ld a,c
    a.e(0xEE, 0xA5)              # xor $A5
    a.e(0x81)                    # add a,c
    a.e(0xCB, 0x2F)              # sra a
    a.e(0x47)                    # ld b,a
    a.e(0x1B)                    # dec de
    a.e(0x7A)                    # ld a,d
    a.e(0xB3)                    # or e
    a.jr(0x20, 'compute')
    a.e(0x78)                    # ld a,b: the computed byte
    a.e(0xEA, 0x00, 0xC1)        # ld ($C100),a (result depends on compute)
    if wait == 'halt':
        a.jp('frame_loop')
    else:
        a.label('wait_active')
        a.e(0xF0, 0x44)              # ldh a,(LY)
        a.e(0xFE, 0x91)              # cp 145: a line with no event of its own
        a.jr(0x28, 'wait_active')    # jr z (still vblank)
        a.jp('wait_vblank')
    a.label('update_tile')
    a.e(0x6F)                    # ld l,a
    a.e(0x26, 0x80)              # ld h,$80
    a.e(0x77)                    # ld (hl),a
    a.e(0xC9)                    # ret
    a.code[call_patch] = a.labels['update_tile'] & 0xFF
    a.code[call_patch + 1] = a.labels['update_tile'] >> 8
    code = a.resolve()
    assert a.base + len(code) <= 0x4000, len(code)
    rom = bytearray(0x8000)
    rom[a.base:a.base + len(code)] = code
    rom[0x100:0x104] = b'\x00\xC3\x50\x01'  # nop; jp $0150
    if wait == 'halt':
        rom[0x40] = 0xD9  # vblank handler: reti
    rom[0x104:0x134] = NINTENDO_LOGO
    rom[0x134:0x143] = b'GB PORT FIXTURE'
    rom[0x147] = 0x00  # ROM only
    rom[0x148] = 0x00  # 32 KiB
    rom[0x149] = 0x00
    rom[0x14D] = (-sum(rom[0x134:0x14D]) - 25) & 0xFF
    starts = sorted(set(a.starts + [0x100, 0x150]))
    return bytes(rom), starts


if __name__ == '__main__':
    r, s = fixture()
    print(len(r), len(s))
