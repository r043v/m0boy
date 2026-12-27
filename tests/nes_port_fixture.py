"""Synthetic NROM-256 cartridge for the NES true-port tests and measurements.

Reset initialises PPU/APU in under one scanline (so both the faithful
line-stepped CPU and the frame-level port see the same first picture).  The
main loop computes in registers, waits for VBlank by polling $2002, calls a
subroutine that draws (scroll, nametable, palette, OAM DMA), and repeats.
No ROM or ROM-derived data: every byte is assembled here."""
from __future__ import annotations

CHR_ROM = bytearray(8192)
# tile 1: striped rows, colour 3 (lo=AA hi=55)
for r in range(8):
    CHR_ROM[16 + r] = 0xAA
    CHR_ROM[24 + r] = 0x55
# tile 2: blocks, colour 2 (lo=CC hi=00 on even rows, lo=00 hi=33 on odd)
for r in range(8):
    CHR_ROM[32 + r] = 0xCC if r % 2 == 0 else 0x00
    CHR_ROM[40 + r] = 0x00 if r % 2 == 0 else 0x33


def assemble(source: str, origin: int = 0x8000):
    lines = [l.split(";")[0].strip() for l in source.strip().splitlines()]
    labels: dict[str, int] = {}
    starts: list[int] = []
    for final in (False, True):
        pc, out = origin, bytearray()

        def value(text: str) -> int:
            text = text.strip()
            if text.startswith("<"):
                return value(text[1:]) & 0xFF
            if text.startswith(">"):
                return value(text[1:]) >> 8
            if text.startswith("$"):
                return int(text[1:], 16)
            if text[0].isdigit():
                return int(text)
            return labels.get(text, 0) if not final else labels[text]

        for line in lines:
            if not line:
                continue
            if line.endswith(":"):
                if not final:
                    labels[line[:-1]] = pc
                continue
            op, _, arg = line.partition(" ")
            arg = arg.replace(" ", "")
            if final:
                starts.append(pc)
            # tiny 6502 subset used by this fixture
            IMPLIED = {"sei": 0x78, "cld": 0xD8, "txs": 0x9A, "rts": 0x60, "dey": 0x88,
                       "inx": 0xE8, "iny": 0xC8, "clc": 0x18, "sec": 0x38, "rol": 0x2A,
                       "ror": 0x6A, "asl": 0x0A, "lsr": 0x4A, "tax": 0xAA, "txa": 0x8A,
                       "tay": 0xA8, "tya": 0x98, "cli": 0x58, "rti": 0x40, "nop": 0xEA}
            OPS = {
                "lda": {"imm": 0xA9, "zp": 0xA5, "abs": 0xAD},
                "ldx": {"imm": 0xA2, "zp": 0xA6, "abs": 0xAE},
                "ldy": {"imm": 0xA0, "zp": 0xA4, "abs": 0xAC},
                "sta": {"zp": 0x85, "abs": 0x8D},
                "stx": {"zp": 0x86, "abs": 0x8E},
                "sty": {"zp": 0x84, "abs": 0x8C},
                "adc": {"imm": 0x69, "zp": 0x65, "abs": 0x6D},
                "eor": {"imm": 0x49, "zp": 0x45, "abs": 0x4D},
                "and": {"imm": 0x29, "zp": 0x25, "abs": 0x2D},
                "ora": {"imm": 0x09, "zp": 0x05, "abs": 0x0D},
                "inc": {"zp": 0xE6, "abs": 0xEE},
                "dec": {"zp": 0xC6, "abs": 0xCE},
                "cmp": {"imm": 0xC9, "zp": 0xC5, "abs": 0xCD},
                "jmp": {"abs": 0x4C},
                "jsr": {"abs": 0x20},
            }
            branches = {"bpl": 0x10, "bmi": 0x30, "bne": 0xD0, "beq": 0xF0,
                        "bcc": 0x90, "bcs": 0xB0, "bvc": 0x50, "bvs": 0x70}
            if op in IMPLIED:
                code = bytes([IMPLIED[op]])
            elif op in branches:
                off = value(arg) - (pc + 2) if final else 0
                code = bytes([branches[op], off & 0xFF])
            elif arg.startswith("#"):
                code = bytes([OPS[op]["imm"], value(arg[1:]) & 0xFF])
            else:
                v = value(arg)
                zp = arg.startswith("$") and len(arg) <= 3 and op not in ("jmp", "jsr")
                mode = "zp" if zp else "abs"
                if zp and mode not in OPS[op]:
                    mode = "abs"
                code = bytes([OPS[op][mode], v & 0xFF]) if mode == "zp" else bytes([OPS[op][mode], v & 0xFF, v >> 8])
            out += code
            pc += len(code)
    return bytes(out), labels, starts


SOURCE_HEAD = r"""
reset:
    sei
    cld
    ldx #$ff
    txs
    lda #CTRL#
    sta $2000
    lda #$3f
    sta $2006
    lda #$00
    sta $2006
    lda #$21
    sta $2007
    lda #$16
    sta $2007
    lda #$20
    sta $2006
    lda #$00
    sta $2006
    lda #$01
    sta $2007
    lda #$0a
    sta $2001
    lda #$0f
    sta $4015
    lda #$80
    sta $4000
    lda #$3f
    sta $4001
    lda #$00
    sta $4002
    lda #$08
    sta $4003
"""

DRAW = r"""
draw:
    inc $00
    lda $00
    sta $2005
    lda #$00
    sta $2005
    lda #$20
    sta $2006
    lda #$00
    sta $2006
    lda $00
    and #$01
    clc
    adc #$01
    sta $2007
    lda #$3f
    sta $2006
    lda #$01
    sta $2006
    lda $01
    and #$0f
    ora #$10
    sta $2007
    lda #$00
    sta $2003
    lda #$02
    sta $4014
    rts
irq:
    rti
"""


def fixture(compute_iters: int = 64, wait: str = "poll"):
    compute = f"""
    lda #$5a
    ldy #{compute_iters}
    clc
compute:
    adc #$37
    eor #$a5
    rol a
    adc #$0d
    lsr a
    eor #$5a
    asl a
    eor #$3c
    dey
    bne compute
    sta $01
"""
    if wait == "self":
        # NMI runs draw first (during VBlank) then the compute loop (outside
        # the wait); main only spins with a self-JMP (cheap in both models).
        ctrl = "$80"
        body = "main:\nwait:\n    jmp wait\nnmi:\n    jsr draw\n" + compute + "    rti\n" + DRAW
        nmi_label = "nmi"
    else:
        ctrl = "$00"
        body = ("main:\n" + compute +
                "wait:\n    lda $2002\n    bpl wait\n    jsr draw\n    jmp main\n" +
                DRAW)
        nmi_label = "draw"
    src = SOURCE_HEAD.replace("#CTRL#", ctrl) + body
    code, labels, starts = assemble(src)
    prg = code.ljust(32768, b"\xEA")
    vectors = bytes([labels[nmi_label] & 0xFF, labels[nmi_label] >> 8,
                     labels["reset"] & 0xFF, labels["reset"] >> 8,
                     labels["irq"] & 0xFF, labels["irq"] >> 8])
    prg = prg[:-6] + vectors
    header = bytes([0x4E, 0x45, 0x53, 0x1A, 2, 1, 0x02, 0x00] + [0] * 8)
    return header + prg + bytes(CHR_ROM), starts


if __name__ == '__main__':
    rom, starts = fixture()
    print(len(rom), len(starts), hex(min(starts)), hex(max(starts)))
