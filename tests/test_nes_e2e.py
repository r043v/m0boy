#!/usr/bin/env python3
"""NES end to end, on synthetic NROM cartridges.

1. The picture: one striped tile over a blue backdrop, sprite 0 over it,
   generated as an interpreter-only host project; two runs give the same
   run_hash, the capture shows the tile over the backdrop, and the panel
   renderer (160x128) equals the reference lines' box filter on every row
   with the same sprite-0 hits, every frame shown or one in two left out,
   and so does the Pokitto's plan (--rows 176, 240 -> 176).
2. The recompiler: a program that exercises the documented instructions
   (ADC/SBC, shifts, BIT, page-crossing indexed reads, (zp),Y and (zp,X),
   JSR/RTS, JMP through RAM, PHP/PLP, the NMI and RTI, OAM DMA, a routine
   copied to RAM and run by the interpreter).  A --meta-precise project
   must print the interpreter's run_hash, from the static walk alone and
   with the harness's own coverage profile; the fast mode must run.
3. The Pokitto: the project carries the Pokitto's drivers and no META file;
   with arm-none-eabi-gcc (PATH or PlatformIO's) the firmware links below
   the loader at 0x39000 with a valid vector checksum."""

import os
import re
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
M0RECOMP = Path(os.environ.get("M0RECOMP", ROOT / "build" / "bin" / "m0recomp"))

# reset at $8000: no NMI, backdrop $22, tile 1 at $2000, sprite 0 over it,
# rendering on, idle
PRG = bytes([
    0x78, 0xD8,                                     # SEI CLD
    0xA9, 0x00, 0x8D, 0x00, 0x20,                   # LDA #0 STA $2000
    0xA9, 0x3F, 0x8D, 0x06, 0x20,                   # LDA #$3F STA $2006
    0xA9, 0x00, 0x8D, 0x06, 0x20,                   # LDA #0  STA $2006
    0xA9, 0x22, 0x8D, 0x07, 0x20,                   # LDA #$22 STA $2007
    0xA9, 0x20, 0x8D, 0x06, 0x20,                   # LDA #$20 STA $2006
    0xA9, 0x00, 0x8D, 0x06, 0x20,                   # LDA #0  STA $2006
    0xA9, 0x01, 0x8D, 0x07, 0x20,                   # LDA #1  STA $2007
    0xA9, 0x00, 0x8D, 0x03, 0x20,                   # LDA #0  STA $2003: sprite 0 ...
    0xA9, 0x02, 0x8D, 0x04, 0x20,                   # y 2 (lines 3-10)
    0xA9, 0x01, 0x8D, 0x04, 0x20,                   # tile 1, over the background's tile 1
    0xA9, 0x00, 0x8D, 0x04, 0x20,                   # in front, palette 4
    0xA9, 0x04, 0x8D, 0x04, 0x20,                   # x 4: sprite 0 hits
    0xA9, 0x1E, 0x8D, 0x01, 0x20,                   # LDA #$1E STA $2001 (both layers, both left columns)
    0x4C, 0x46, 0x80,                               # JMP $8046 (the pad poll loop)
]).ljust(32768, b"\xEA")                            # NOP fill
# the idle loop polls the pads and marks RAM $10 while A is held: a run's
# hash follows its input, the recording round trips lean on that
PRG = PRG[:0x46] + bytes([
    0xA9, 0x01, 0x8D, 0x16, 0x40,                   # LDA #1 STA $4016: the pads latch
    0xA9, 0x00, 0x8D, 0x16, 0x40,                   # strobe off
    0xAD, 0x16, 0x40,                               # LDA $4016 (A first)
    0x29, 0x01,                                     # AND #$01
    0xF0, 0x03,                                     # not held: past the mark
    0x8D, 0x10, 0x00,                               # STA $0010
    0x4C, 0x46, 0x80,                               # again
]) + PRG[0x5D:]
# vectors at the end of the last 16 KiB bank
PRG = PRG[:-6] + bytes([0x00, 0x80, 0x00, 0x80, 0x00, 0x80])  # NMI, RESET, IRQ

CHR = bytearray(8192)
for r in range(8):                                    # tile 1: every row striped
    CHR[16 + r] = 0b01010101                          # lo plane
    CHR[24 + r] = 0b01010101                          # hi plane: colour 3
ROM = bytes([0x4E, 0x45, 0x53, 0x1A, 2, 1, 0x01, 0x00] + [0] * 8) + PRG + bytes(CHR)

# ---- a two-pass 6502 assembler, just what the exercise program needs ----
OPS = {
    "adc": {"imm": 0x69, "zp": 0x65, "zpx": 0x75, "abs": 0x6D, "absx": 0x7D, "absy": 0x79, "izx": 0x61, "izy": 0x71},
    "sbc": {"imm": 0xE9, "zp": 0xE5, "zpx": 0xF5, "abs": 0xED, "absx": 0xFD, "absy": 0xF9, "izx": 0xE1, "izy": 0xF1},
    "and": {"imm": 0x29, "zp": 0x25, "absx": 0x3D, "izy": 0x31},
    "ora": {"imm": 0x09, "zp": 0x05, "absy": 0x19, "izx": 0x01},
    "eor": {"imm": 0x49, "zp": 0x45, "zpx": 0x55, "abs": 0x4D},
    "cmp": {"imm": 0xC9, "zp": 0xC5, "absx": 0xDD, "izy": 0xD1},
    "cpx": {"imm": 0xE0, "zp": 0xE4}, "cpy": {"imm": 0xC0, "abs": 0xCC},
    "bit": {"zp": 0x24, "abs": 0x2C},
    "lda": {"imm": 0xA9, "zp": 0xA5, "zpx": 0xB5, "abs": 0xAD, "absx": 0xBD, "absy": 0xB9, "izx": 0xA1, "izy": 0xB1},
    "ldx": {"imm": 0xA2, "zp": 0xA6, "zpy": 0xB6, "abs": 0xAE, "absy": 0xBE},
    "ldy": {"imm": 0xA0, "zp": 0xA4, "zpx": 0xB4, "abs": 0xAC, "absx": 0xBC},
    "sta": {"zp": 0x85, "zpx": 0x95, "abs": 0x8D, "absx": 0x9D, "absy": 0x99, "izx": 0x81, "izy": 0x91},
    "stx": {"zp": 0x86, "zpy": 0x96, "abs": 0x8E}, "sty": {"zp": 0x84, "zpx": 0x94, "abs": 0x8C},
    "asl": {"acc": 0x0A, "zp": 0x06, "absx": 0x1E}, "lsr": {"acc": 0x4A, "zp": 0x46, "zpx": 0x56},
    "rol": {"acc": 0x2A, "zp": 0x26, "abs": 0x2E}, "ror": {"acc": 0x6A, "zp": 0x66, "absx": 0x7E},
    "inc": {"zp": 0xE6, "zpx": 0xF6, "abs": 0xEE}, "dec": {"zp": 0xC6, "absx": 0xDE},
    "jmp": {"abs": 0x4C, "ind": 0x6C}, "jsr": {"abs": 0x20},
}
IMPLIED = {"inx": 0xE8, "iny": 0xC8, "dex": 0xCA, "dey": 0x88, "tax": 0xAA, "tay": 0xA8, "txa": 0x8A,
           "tya": 0x98, "tsx": 0xBA, "txs": 0x9A, "pha": 0x48, "php": 0x08, "pla": 0x68, "plp": 0x28,
           "clc": 0x18, "sec": 0x38, "cli": 0x58, "sei": 0x78, "clv": 0xB8, "cld": 0xD8, "sed": 0xF8,
           "rts": 0x60, "rti": 0x40, "nop": 0xEA}
BRANCH = {"bpl": 0x10, "bmi": 0x30, "bvc": 0x50, "bvs": 0x70, "bcc": 0x90, "bcs": 0xB0, "bne": 0xD0, "beq": 0xF0}


def assemble(source, origin=0x8000):
    lines = [l.split(";")[0].strip() for l in source.strip().splitlines()]
    labels = {}
    for final in (False, True):
        pc, out = origin, bytearray()

        def value(text):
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
                labels[line[:-1]] = pc
                continue
            op, _, arg = line.partition(" ")
            arg = arg.replace(" ", "")
            if op == ".byte":
                code = bytes(value(v) for v in arg.split(","))
            elif op in IMPLIED:
                code = bytes([IMPLIED[op]])
            elif op in BRANCH:
                off = (value(arg) - (pc + 2)) if final else 0
                assert -128 <= off <= 127, line
                code = bytes([BRANCH[op], off & 0xFF])
            elif arg in ("", "a"):
                code = bytes([OPS[op]["acc"]])
            elif arg.startswith("#"):
                code = bytes([OPS[op]["imm"], value(arg[1:])])
            elif arg.startswith("(") and arg.endswith(",x)"):
                code = bytes([OPS[op]["izx"], value(arg[1:-3])])
            elif arg.startswith("(") and arg.endswith("),y"):
                code = bytes([OPS[op]["izy"], value(arg[1:-3])])
            elif arg.startswith("("):
                v = value(arg[1:-1])
                code = bytes([OPS[op]["ind"], v & 0xFF, v >> 8])
            else:
                base, _, index = arg.partition(",")
                v = value(base)
                zp = (base.startswith("$") and len(base) <= 3) and op not in ("jmp", "jsr")
                mode = ("zp" if zp else "abs") + index
                if mode not in OPS[op] and zp:
                    mode = "abs" + index
                if mode.startswith("zp"):
                    code = bytes([OPS[op][mode], v])
                else:
                    code = bytes([OPS[op][mode], v & 0xFF, v >> 8])
            out += code
            pc += len(code)
    return bytes(out), labels


EXERCISE = """
reset:
    sei
    cld
    ldx #$FF
    txs
    lda #$F0          ; ($20),Y and ($22,X) pointers
    sta $20
    lda #$02
    sta $21
    lda #$80
    sta $23
    lda #$E6          ; INC $1C / RTS, copied to RAM: interpreted
    sta $0500
    lda #$1C
    sta $0501
    lda #$60
    sta $0502
    lda #$80          ; NMI on
    sta $2000
    lda #$1E
    sta $2001
loop:
    inc $10
    lda $10
    clc
    adc $11
    sta $11
    sec
    sbc #$37
    eor $12
    sta $12
    rol a
    ror $13
    asl $14
    lsr $15
    rol $0315
    bit $12
    bvc novf
    inc $16
novf:
    bmi neg
    dec $0316,x
neg:
    ldx $10
    lda table,x       ; crosses a page once X passes $0F
    sta $0300,x
    ldy $11
    lda ($20),y       ; crosses when Y passes $0F
    adc $0300,y
    sta ($20),y
    lda ($22,x)
    and table,x
    ora $0310,y
    cmp ($20),y
    ror $0320,x
    asl $0330,x
    jsr sub
    php
    pla
    sta $17
    pha
    plp
    lda #<back        ; JMP through RAM
    sta $40
    lda #>back
    sta $41
    cpx $11
    cpy #$80
    bcc low
    inc $18
low:
    jmp ($0040)
back:
    dex
    iny
    tya
    tax
    tsx
    txs
    jsr $0500         ; interpreted, returns into compiled code
    lda $10
    and #$07
    bne loop
    lda $2002         ; a register read with a side effect
    sta $1D
    sed               ; decimal is ignored by the 2A03
    lda #$09
    adc #$01
    cld
    sta $1E
    ; unofficial: loads and stores, the read-modify-write pairs, the immediates, the NOPs
    ldy #$10
    ldx #$00
    .byte $A7,$10, $87,$60, $B7,$00, $AF,$11,$00, $BF,$F8,$02, $B3,$20, $A3,$22, $AB,$5A
    .byte $07,$61, $27,$62, $47,$63, $67,$64, $C7,$65, $E7,$66
    php
    sta $67
    .byte $1F,$70,$03, $3B,$71,$03, $4F,$72,$03, $77,$68, $D3,$20, $E3,$22, $63,$22
    php
    sta $69
    .byte $0B,$F3
    php
    .byte $4B,$7F
    php
    .byte $6B,$A5
    php
    sta $6A
    .byte $CB,$05, $EB,$33, $8F,$6B,$00
    stx $6C
    php
    sta $6D
    .byte $1A, $80,$00, $04,$10, $14,$10, $0C,$02,$20, $1C,$F8,$02, $FC,$00,$03
    pla
    sta $70
    pla
    sta $71
    pla
    sta $72
    pla
    sta $73
    pla
    sta $74
    pla
    sta $75
    jmp loop
sub:
    lda $12
    and #$0F
    ora #$40
    tay
    dec $19
    bne subdone
    inc $1A
subdone:
    rts
nmi:
    pha
    txa
    pha
    inc $1B
    lda #$03          ; OAM DMA from $0300: the CPU stalls
    sta $4014
    lda $1B
    sta $2005
    sta $2005
    pla
    tax
    pla
    rti
irq:
    rti
table:
"""


def exercise_rom():
    code, labels = assemble(EXERCISE)
    table = bytes((i * 37 + 11) & 0xFF for i in range(256))
    prg = (code + table).ljust(32768, b"\xEA")
    vectors = bytes([labels["nmi"] & 0xFF, labels["nmi"] >> 8, labels["reset"] & 0xFF, labels["reset"] >> 8,
                     labels["irq"] & 0xFF, labels["irq"] >> 8])
    prg = prg[:-6] + vectors
    return bytes([0x4E, 0x45, 0x53, 0x1A, 2, 1, 0x01, 0x00] + [0] * 8) + prg + bytes(CHR)


def run(*args, ok=True):
    out = subprocess.run([str(a) for a in args], capture_output=True, text=True)
    if (out.returncode == 0) != ok:
        print(out.stdout, out.stderr, sep="\n")
        raise SystemExit(f"unexpected return {out.returncode}: {' '.join(str(a) for a in args)}")
    return out.stdout + out.stderr


def run_hash(text):
    return [t for t in text.split() if t.startswith("run_hash=")][0]


def panel_ok(text, rows):
    """the harness's panel check: every row equal to the reference's"""
    fields = dict(t.split("=", 1) for t in text.split() if "=" in t)
    assert fields.get("out_mismatch") == "0" and fields.get("hit_mismatch") == "0", text
    assert int(fields["panel_rows"]) == rows, text


def project(rom, out, *options):
    run(M0RECOMP, "--system", "nes", rom, "--target", "desktop", "--output-prefix", "synth", "-o", out, *options)
    build = out / "host" / "build"
    run("cmake", "-G", "Ninja", "-S", out / "host", "-B", build, "-DCMAKE_BUILD_TYPE=Release")
    run("ninja", "-C", build)
    return build / "synth_host"


def picture(work):
    rom = work / "synthetic.nes"
    rom.write_bytes(ROM)
    host = project(rom, work / "proj", "--nes-interp")
    out = run(host, "--frames", "60")
    panel_ok(out, 60 * 128)
    panel_ok(run(host, "--frames", "60", "--skip", "2"), 30 * 128)
    panel_ok(run(host, "--frames", "60", "--rows", "176"), 60 * 176)
    panel_ok(run(host, "--frames", "60", "--rows", "176", "--skip", "2"), 30 * 176)
    h1 = run_hash(out)
    h2 = run_hash(run(host, "--frames", "60"))
    assert h1 == h2 and h1 != "run_hash=00000000", f"unstable hash: {h1} {h2}"
    state = work / "nes.state"
    run(host, "--frames", "30", "--save-state", state)
    resumed = run(host, "--frames", "30", "--load-state", state)
    panel_ok(resumed, 30 * 128)
    assert run_hash(resumed) == h1, "NES state did not resume the same machine"

    run(host, "--frames", "60", "--ppm", work / "shot.ppm")
    body = (work / "shot.ppm").read_bytes().split(b"\n255\n", 1)[1]
    px = body[(6 * 256 + 128) * 3:(6 * 256 + 128) * 3 + 3]
    # the backdrop $22 through the blank tile 0: the emulator's blue
    assert abs(px[0] - 104) < 40 and abs(px[2] - 252) < 40, f"backdrop wrong: {tuple(px)}"
    px = body[(0 * 256 + 1) * 3:(0 * 256 + 1) * 3 + 3]
    # the tile sits at nametable entry 0 (screen columns 0-7); its pixel 1
    # is the stripe: colour index 3 of palette 0 = $00, grey — any
    # non-backdrop value proves the tile walk
    assert abs(int(px[0]) - 104) > 40 or abs(int(px[2]) - 252) > 40, f"tile pixel wrong: {tuple(px)}"
    return h1


def same_time(native, interp):
    """the two ran the same CPU time: an overrun is carried to the next
    line, so the counts differ by the last line's overrun only (at most a
    budget-check interval, or an OAM DMA)"""
    cycles = lambda t: int(re.search(r" cycles=(\d+)", t).group(1))
    assert abs(cycles(native) - cycles(interp)) < 600, f"native {cycles(native)} != interpreter {cycles(interp)} cycles"


def deepeel_coverage(own, prg_size, out):
    """the host's own coverage is already deepeel's v1"""
    out.write_text(own.read_text())


def recompiler(work):
    rom = work / "exercise.nes"
    rom.write_bytes(exercise_rom())
    frames = ("--frames", "120")
    host = project(rom, work / "precise", "--meta-precise")
    interpreted = run(host, *frames, "--interp")
    reference = run_hash(interpreted)
    out = run(host, *frames)
    same_time(out, interpreted)
    panel_ok(out, 120 * 128)
    native = run_hash(out)
    out = run(host, *frames, "--rows", "176")
    panel_ok(out, 120 * 176)
    assert run_hash(out) == native, "the Pokitto's vertical plan changed the run"
    assert native == reference, f"precise without coverage {native} != interpreter {reference}"
    state = work / "native.state"
    run(host, "--frames", "60", "--save-state", state)
    resumed = run(host, "--frames", "60", "--load-state", state)
    assert run_hash(resumed) == native, "native NES state did not resume precisely"
    coverage = work / "exercise.cov"
    run(host, *frames, "--coverage", coverage)
    cov_text = coverage.read_text()
    assert cov_text.startswith("# deepeel nes coverage v1"), cov_text[:80]
    assert any(int(l.split()[2], 16) & 2 for l in cov_text.splitlines() if l and not l.startswith("#")), "no dynamic entry in the coverage file"
    host = project(rom, work / "profiled", "--meta-precise", "--coverage", coverage)
    native = run_hash(run(host, *frames))
    assert native == reference, f"precise with coverage {native} != interpreter {reference}"
    theirs = work / "exercise-deepeel.cov"
    deepeel_coverage(coverage, len(rom.read_bytes()) - 16, theirs)
    host = project(rom, work / "exercise-deepeel", "--meta-precise", "--coverage", theirs)
    other = run_hash(run(host, *frames))
    assert other == reference, f"precise with deepeel coverage {other} != interpreter {reference}"
    sizes = [(work / d / "src" / "nes_gen.c").stat().st_size for d in ("profiled", "exercise-deepeel")]
    assert sizes[1] > sizes[0] // 2, f"deepeel coverage compiled almost nothing: {sizes}"
    # desktop and PC projects are precise without the flag: a played film
    # replays on them as on the interpreter
    host = project(rom, work / "default", "--coverage", coverage)
    out = run(host, *frames)
    assert run_hash(out) == reference, f"default desktop build {run_hash(out)} != interpreter {reference}"
    same_time(out, interpreted)

    # the retired explorer (deepeel explores): two seeded play runs still
    # produce the same addresses
    explore_locations = None
    for _ in range(2):
        cov = work / "explore.cov"
        run(host, "--frames", "900", "--random", "3", "--coverage", cov)
        found = [l for l in cov.read_text().splitlines() if not l.startswith("#")]
        assert len(found) > 10, f"the explorer discovered almost nothing ({len(found)})"
        assert explore_locations in (None, len(found)), "unstable explore coverage"
        explore_locations = len(found)
    return reference


def toolchain():
    """the Pokitto firmware needs arm-none-eabi-gcc: PATH or PlatformIO's"""
    if shutil.which("arm-none-eabi-gcc"):
        return ""
    pio = Path.home() / ".platformio" / "packages" / "toolchain-gccarmnoneeabi" / "bin"
    return str(pio) if (pio / "arm-none-eabi-gcc").exists() else None


def pokitto(work):
    rom = work / "exercise.nes"
    out = work / "pokitto"
    run(M0RECOMP, "--system", "nes", rom, "--target", "pokitto", "--output-prefix", "synth", "-o", out)
    for name in ("CMakeLists.txt", "pokitto.ld", "checksum.py", "arm-toolchain.cmake", "src/nes_main.cpp",
                 "src/pokitto_lcd.c", "src/pokitto_lcd_asm.S", "src/pokitto_audio.c", "src/pokitto_sd.c",
                 "src/m0_state.cpp", "src/nes_gen.c"):
        assert (out / name).is_file(), name
    for name in ("platformio.ini", "src/meta_lcd.cpp", "src/meta_sd_bus.cpp"):
        assert not (out / name).exists(), name
    bin_dir = toolchain()
    if bin_dir is None:
        return "firmware skipped: no arm-none-eabi-gcc"
    env = dict(os.environ, PATH=bin_dir + os.pathsep + os.environ["PATH"]) if bin_dir else None
    for cmd in (["cmake", "-G", "Ninja", "-S", out, "-B", out / "build", "-DCMAKE_TOOLCHAIN_FILE=arm-toolchain.cmake"],
                ["ninja", "-C", out / "build"]):
        proc = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, env=env)
        assert proc.returncode == 0, proc.stdout[-4000:] + proc.stderr[-4000:]
    fw = (out / "build" / "firmware.bin").read_bytes()
    assert len(fw) <= 0x39000, f"firmware is {len(fw)} bytes, above the loader at 0x39000"
    words = struct.unpack_from("<8I", fw, 0)
    assert sum(words) & 0xFFFFFFFF == 0, "vector checksum"
    assert 0x10000100 < words[0] <= 0x10008000 and words[1] & 1, "vectors"
    assert b"m0boy-nes-pokitto " in fw, "version string missing"
    return f"firmware {len(fw)} bytes"


def unrom_rom():
    """A UxROM cartridge, 4 banks of 16 KiB and CHR-RAM: the fixed bank
    (bank 3, at $C000-$FFFF) uploads its tile to the CHR-RAM through $2007,
    calls a worker in the $8000 window under bank 1, then under bank 2 —
    the same address, two instructions — and idles for its NMI.  Each
    worker counts its own RAM cell and folds a read of its own bank's data
    at $8100; bank 2's also calls a helper in the fixed window and returns
    into banked code."""
    fixed, labels = assemble("""
reset:
    sei
    cld
    ldx #$FF
    txs
    lda #$00
    sta $2000
    lda #$3F
    sta $2006
    lda #$00
    sta $2006
    lda #$21          ; the backdrop
    sta $2007
    lda #$16          ; colour 1: the tile's stripes
    sta $2007
    lda #$00
    sta $2006
    lda #$10
    sta $2006         ; the CHR-RAM's tile 1 (pattern $0010), 16 bytes through $2007
    ldx #$00
chr:
    lda tile,x
    sta $2007
    inx
    cpx #$10
    bne chr
    lda #$20
    sta $2006
    lda #$00
    sta $2006         ; the nametable's first entry: tile 1
    lda #$01
    sta $2007
    lda #$1E
    sta $2001         ; both layers on
    lda #$00
    sta $10
    sta $11
    sta $12
    sta $13
    sta $14
    sta $15
    lda #$80
    sta $2000         ; NMI on
main:
    lda #$01
    sta $FFF0         ; bank 1 into the $8000 window
    jsr $8000
    lda #$02
    sta $FFF0         ; bank 2: the same address, another worker
    jsr $8000
    jmp main
nmi:
    pha
    inc $12
    pla
    rti
irq:
    rti
tile:
    .byte $FF, $00, $FF, $00, $FF, $00, $FF, $00
    .byte $01, $00, $01, $00, $01, $00, $01, $00
""", origin=0xC000)
    w1, l1 = assemble("""
worker:
    inc $10
    lda $8100         ; bank 1's own data through the window
    sta $13
    rts
    .byte $AA, $BB, $CC, $DD
""")
    w2, l2 = assemble("""
worker:
    inc $11
    lda $8100         ; bank 2's data: the same fold, another bank
    sta $14
    jsr $C100         ; the fixed window's helper, and back
    rts
""")
    helper, lh = assemble("""
helper:
    inc $15
    rts
""", origin=0xC100)

    def bank(code, fill=b"\xEA"):
        assert len(code) <= 16384
        return code.ljust(16384, fill)

    b1, b2, b3 = bank(w1), bank(w2), bytearray(bank(fixed))
    b3[0x100:0x100 + len(helper)] = helper  # the helper at $C100, as bank 2 calls it
    # each bank's own data at $8100, where its worker folds a read
    b1 = bytearray(b1); b2 = bytearray(b2)
    b1[0x100:0x104] = bytes([0x40, 0x41, 0x42, 0x43])
    b2[0x100:0x104] = bytes([0x80, 0x81, 0x82, 0x83])
    vectors = bytes([labels["nmi"] & 0xFF, labels["nmi"] >> 8,
                     labels["reset"] & 0xFF, labels["reset"] >> 8,
                     labels["irq"] & 0xFF, labels["irq"] >> 8])
    b3 = bytes(b3[:-6]) + vectors
    # bank 0 is a filler the game never maps; workers land in banks 1 and 2
    return bytes([0x4E, 0x45, 0x53, 0x1A, 4, 0, 0x20, 0x00] + [0] * 8) + b"\xEA" * 16384 + b1 + b2 + b3


def unrom(work):
    """the banked cartridge: the picture, the banked coverage, and the
    recompiled code under its bank contexts (static and profiled) equal
    the interpreter"""
    rom = work / "unrom.nes"
    rom.write_bytes(unrom_rom())
    frames = ("--frames", "120")
    host = project(rom, work / "unrom-interp", "--nes-interp")
    out = run(host, *frames)
    panel_ok(out, 120 * 128)
    reference = run_hash(out)
    assert reference == run_hash(run(host, *frames)), "unstable run"
    run(host, *frames, "--ppm", work / "unrom.ppm")
    body = (work / "unrom.ppm").read_bytes().split(b"\n255\n", 1)[1]
    px = body[(0 * 256 + 6) * 3:(0 * 256 + 6) * 3 + 3]
    # the CHR-RAM tile's first row: colour 1 of palette 0 ($16, red)
    assert px[0] > 150 and px[1] < 100, f"the CHR-RAM tile did not show: {tuple(px)}"
    px = body[(1 * 256 + 6) * 3:(1 * 256 + 6) * 3 + 3]
    # its second row is colour 0: the backdrop ($21, blue)
    assert px[2] > 200 and px[0] < 100, f"the backdrop did not show: {tuple(px)}"

    coverage = work / "unrom.cov"
    run(host, *frames, "--coverage", coverage)
    text = coverage.read_text()
    for bank in ("01", "02"):
        assert re.search(r"^" + bank + r" [0-9a-f]{4} [0-9a-f]+ \d+ @", text, re.M), f"no banked coverage line '{bank}...' in the file"
    assert any(int(l.split()[2], 16) & 2 for l in text.splitlines() if l and not l.startswith("#")), "no dynamic entry in the coverage file"

    host = project(rom, work / "unrom-precise", "--meta-precise")
    native = run_hash(run(host, *frames))
    assert native == reference, f"precise without coverage {native} != interpreter {reference}"
    host = project(rom, work / "unrom-profiled", "--meta-precise", "--coverage", coverage)
    native = run_hash(run(host, *frames))
    assert native == reference, f"precise with coverage {native} != interpreter {reference}"
    theirs = work / "unrom-deepeel.cov"
    deepeel_coverage(coverage, 4 * 16384, theirs)
    host = project(rom, work / "unrom-deepeel", "--meta-precise", "--coverage", theirs)
    other = run_hash(run(host, *frames))
    assert other == reference, f"precise with deepeel coverage {other} != interpreter {reference}"
    sizes = [(work / d / "src" / "nes_gen.c").stat().st_size for d in ("unrom-profiled", "unrom-deepeel")]
    assert sizes[1] > sizes[0] // 2, f"deepeel coverage compiled almost nothing: {sizes}"

    state = work / "unrom.state"
    run(host, "--frames", "60", "--save-state", state)
    resumed = run(host, "--frames", "60", "--load-state", state)
    assert run_hash(resumed) == native, "native UNROM state did not resume precisely"
    return reference


def unrom_32k(work):
    """a 32 KiB UxROM still switches: two banks, the second also fixed at
    $C000; the recompiled code equals the interpreter, static and profiled"""
    fixed, labels = assemble("""
reset:
    sei
    ldx #$FF
    txs
    lda #$1E
    sta $2001
main:
    lda #$00
    sta $FFF0
    jsr $8000
    lda #$01
    sta $FFF0         ; the fixed bank shows through the window
    lda $8100
    sta $13
    jmp main
nmi:
irq:
    rti
""", origin=0xC000)
    worker, _ = assemble("""
worker:
    inc $10
    rts
""")
    low = bytearray(worker.ljust(16384, b"\xEA"))
    high = bytearray(fixed.ljust(16384, b"\xEA"))
    high[0x100] = 0x5A
    high[-6:] = bytes([labels["nmi"] & 0xFF, labels["nmi"] >> 8, labels["reset"] & 0xFF, labels["reset"] >> 8,
                       labels["irq"] & 0xFF, labels["irq"] >> 8])
    rom = work / "unrom32.nes"
    rom.write_bytes(bytes([0x4E, 0x45, 0x53, 0x1A, 2, 0, 0x20, 0x00] + [0] * 8) + low + high)
    frames = ("--frames", "30")
    coverage = work / "unrom32.cov"
    host = project(rom, work / "unrom32-interp", "--nes-interp")
    reference = run_hash(run(host, *frames, "--coverage", coverage))
    assert re.search(r"^00 0000 .*@8000", coverage.read_text(), re.M), "the window of a 32 KiB UxROM did not switch"
    for name, options in (("unrom32-precise", ()), ("unrom32-profiled", ("--coverage", coverage))):
        host = project(rom, work / name, "--meta-precise", *options)
        assert run_hash(run(host, *frames)) == reference, f"{name} differs from the interpreter"


def cnrom(work):
    """the picture ROM as a CNROM cartridge, its tile in CHR bank 1: the
    bank write brings it back, without it the tile is blank"""
    frames = ("--frames", "120")
    pictures = {}
    for bank in (0, 1):
        prg = bytearray(PRG)
        prg[0x1000:0x1008] = bytes([0xA9, bank, 0x8D, 0x00, 0x80, 0x4C, 0x00, 0x80])  # LDA/STA $8000, JMP
        prg[-4:-2] = bytes([0x00, 0x90])                                             # reset: $9000
        rom = work / f"cnrom{bank}.nes"
        rom.write_bytes(bytes([0x4E, 0x45, 0x53, 0x1A, 2, 2, 0x31, 0x00] + [0] * 8) +
                        bytes(prg) + bytes(8192) + bytes(CHR))
        host = project(rom, work / f"cnrom{bank}-interp", "--nes-interp")
        reference = run_hash(run(host, *frames, "--ppm", work / f"cnrom{bank}.ppm"))
        pictures[bank] = (work / f"cnrom{bank}.ppm").read_bytes()
    nrom = work / "cnrom-nrom.ppm"
    run(project(work / "synthetic.nes", work / "cnrom-nrom", "--nes-interp"), *frames, "--ppm", nrom)
    assert pictures[1] == nrom.read_bytes(), "CHR bank 1 does not give the NROM picture"
    assert pictures[0] != pictures[1], "the CHR bank write changed nothing"
    host = project(work / "cnrom1.nes", work / "cnrom-precise", "--meta-precise")
    assert run_hash(run(host, *frames)) == reference, "CNROM: precise != interpreter"
    state = work / "cnrom.state"
    run(host, "--frames", "60", "--save-state", state)
    resumed = run(host, "--frames", "60", "--load-state", state, "--ppm", work / "cnrom-resumed.ppm")
    assert run_hash(resumed) == reference, "CNROM state did not resume precisely"
    assert (work / "cnrom-resumed.ppm").read_bytes() == pictures[1], "CNROM state lost the CHR bank"
    return reference


AXROM = """
reset:
        sei
        cld
        ldx #$ff
        txs
        lda #0
        sta $2000
        sta $2001
        sta $11
        sta $12
main:
        jsr k
        lda #$11        ; bank 1, page 1: the next instruction is bank 1's
        sta $8000
        jsr k
        lda #0
        sta $8000
        inc $12
        lda $12
        cmp #20
        bne main
        lda #$20        ; page 0 takes 5 ...
        sta $2006
        lda #0
        sta $2006
        lda #5
        sta $2007
        lda #$10        ; ... page 1 takes 9
        ldx #0
        sta $8000,x
        lda #$20
        sta $2006
        lda #0
        sta $2006
        lda #9
        sta $2007
        lda #0
        sta $8000
        lda #$28        ; page 0 everywhere
        sta $2006
        lda #0
        sta $2006
        lda $2007
        lda $2007
        cmp #5
        bne bad
        lda $11         ; 20 * (1 + 3 + 2 + 4)
        cmp #$c8
        bne bad
        ldx #$16        ; red
        jmp show
bad:
        ldx #$12        ; blue
show:
        lda #$3f
        sta $2006
        lda #0
        sta $2006
        stx $2007
        lda #$08
        sta $2001
idle:
        jmp idle
k:
        clc
        lda #1          ; per bank
        adc $9000
        clc
        adc $11
        sta $11
        rts
"""


def axrom(work):
    """two 32 KiB banks: the switch moves the running code, a subroutine and
    a table; the mirroring bit picks the single screen's page"""
    code, labels = assemble(AXROM)
    prg = b""
    for bank in (0, 1):
        page = bytearray(code.ljust(32768, b"\xEA"))
        page[labels["k"] - 0x8000 + 2] = 1 + bank
        page[0x1000] = 3 + bank
        page[-6:] = bytes([labels["idle"] & 0xFF, labels["idle"] >> 8]) + bytes([0x00, 0x80]) * 2
        prg += bytes(page)
    rom = work / "axrom.nes"
    rom.write_bytes(bytes([0x4E, 0x45, 0x53, 0x1A, 4, 0, 0x70, 0x00] + [0] * 8) + prg)
    frames = ("--frames", "30")
    host = project(rom, work / "axrom-interp", "--nes-interp")
    reference = run_hash(run(host, *frames, "--ppm", work / "axrom.ppm"))
    px = (work / "axrom.ppm").read_bytes().split(b"\n255\n", 1)[1][:3]
    assert px[0] > 150 and px[2] < 100, f"AxROM checks failed: {tuple(px)}"
    coverage = work / "axrom.cov"
    run(host, *frames, "--coverage", coverage)
    banks = {l.split()[0] for l in coverage.read_text().splitlines() if l and not l.startswith("#")}
    assert {"00", "02"} <= banks, f"coverage banks: {banks}"
    for name, options in (("static", ()), ("profiled", ("--coverage", coverage))):
        host = project(rom, work / f"axrom-{name}", "--meta-precise", *options)
        native = run_hash(run(host, *frames))
        assert native == reference, f"AxROM {name} {native} != interpreter {reference}"
    return reference


def unrom_window_switch(work):
    """bank switches by indexed and (zp),Y stores run from the $8000 window:
    the bytes under the program counter change, so the recompiled region
    has to leave; a 512-byte trainer precedes the PRG and is skipped"""
    fixed, labels = assemble("""
reset:
    sei
    cld
    ldx #$FF
    txs
    lda #$00
    sta $20
    sta $21
    sta $22
    sta $23
    sta $24
    sta $30
    lda #$C0
    sta $31           ; ($30) -> $C000
main:
    inc $24           ; every other pass stays in bank 0
    lda $24
    and #$01
    sta $24
    lda #$00
    sta $FFF0
    jsr $8000
    lda #$00
    sta $FFF0
    jsr $8100
    jmp main
irq:
    rti
""", origin=0xC000)

    def switcher(store, counter):
        code, _ = assemble(f"""
entry:
    lda $24
    ldx #$00
    ldy #$00
    {store}
    inc {counter}
    rts
""")
        return code

    banks = []
    for first, second in (("$20", "$22"), ("$21", "$23")):
        page = bytearray(b"\xEA" * 16384)
        for at, code in ((0, switcher("sta $FFF0,x", first)), (0x100, switcher("sta ($30),y", second))):
            page[at:at + len(code)] = code
        banks.append(bytes(page))
    page = bytearray(fixed.ljust(16384, b"\xEA"))
    page[-6:] = bytes([labels["irq"] & 0xFF, labels["irq"] >> 8, 0x00, 0xC0,
                       labels["irq"] & 0xFF, labels["irq"] >> 8])
    rom = work / "unrom-window.nes"
    # flags 6 = $24: mapper 2, trainer
    rom.write_bytes(bytes([0x4E, 0x45, 0x53, 0x1A, 4, 0, 0x24, 0x00] + [0] * 8) + bytes(512)
                    + banks[0] + banks[1] + banks[1] + bytes(page))
    frames = ("--frames", "30")
    coverage = work / "window.cov"
    interp = project(rom, work / "window-interp", "--nes-interp")
    reference = run_hash(run(interp, *frames, "--coverage", coverage))
    precise = project(rom, work / "window-precise", "--meta-precise", "--coverage", coverage)
    native = run_hash(run(precise, *frames))
    assert native == reference, f"bank switch from the window: precise {native} != interpreter {reference}"
    plain = work / "unrom-window-plain.nes"
    data = rom.read_bytes()
    plain.write_bytes(data[:6] + b"\x20" + data[7:16] + data[16 + 512:])
    untrained = run_hash(run(project(plain, work / "window-plain", "--nes-interp"), *frames))
    assert untrained == reference, f"the trainer shifted the PRG: {reference} != {untrained}"


def prg_ram(work):
    """an NROM cartridge without a battery still has its PRG-RAM on the PC:
    the backdrop is red when $6000 reads back what was stored"""
    code, labels = assemble("""
reset:
    sei
    cld
    lda #$5A
    sta $6000
    ldx #$16
    lda $6000
    cmp #$5A
    beq show
    ldx #$12
show:
    lda #$3F
    sta $2006
    lda #$00
    sta $2006
    stx $2007
    lda #$08
    sta $2001
idle:
    jmp idle
""", origin=0xC000)
    page = bytearray(code.ljust(16384, b"\xEA"))
    page[-6:] = bytes([labels["idle"] & 0xFF, labels["idle"] >> 8, 0x00, 0xC0,
                       labels["idle"] & 0xFF, labels["idle"] >> 8])
    rom = work / "prgram.nes"
    rom.write_bytes(bytes([0x4E, 0x45, 0x53, 0x1A, 1, 0, 0x00, 0x00] + [0] * 8) + bytes(page))
    run(project(rom, work / "prgram", "--meta-precise"), "--frames", "10", "--ppm", work / "prgram.ppm")
    px = (work / "prgram.ppm").read_bytes().split(b"\n255\n", 1)[1][:3]
    assert px[0] > 150 and px[2] < 100, f"PRG-RAM did not read back: {tuple(px)}"


def mmc1_write(register):
    """A into an MMC1 register, a bit at a time"""
    return "".join(f"    sta {register}\n    lsr a\n" for _ in range(4)) + f"    sta {register}\n"


MMC1 = """
reset:
        sei
        cld
        ldx #$ff
        txs
        lda #0
        sta $2000
        sta $2001
        sta $11
        sta $12
        lda #$80
        sta $8000
        lda #$1e        ; 4 KiB CHR, the last bank at $C000, vertical
""" + mmc1_write("$8000") + """
        ldx #0
copy:
        lda far,x
        sta $0300,x
        inx
        cpx #80
        bne copy
main:
        lda #0
""" + mmc1_write("$e000") + """
        jsr $8000       ; bank 0 switches to 2 and goes on there
        lda #1
""" + mmc1_write("$e000") + """
        jsr $8000       ; bank 1, then 2 again
        inc $12
        lda $12
        cmp #20
        bne main
        jsr $0300       ; 32 KiB mode from RAM, and back
        lda $13
        cmp #$71
        bne bad
        lda #3
""" + mmc1_write("$a000") + """
        lda #1
""" + mmc1_write("$c000") + """
        lda $2002
        lda #0          ; CHR pages 3 and 1
        sta $2006
        sta $2006
        lda $2007
        lda $2007
        cmp #$33
        bne bad
        lda #$10
        sta $2006
        lda #0
        sta $2006
        lda $2007
        lda $2007
        cmp #$31
        bne bad
        lda $11         ; 20 * (3 + 3)
        cmp #120
        bne bad
        ldx #$16        ; red
        jmp show
bad:
        ldx #$12        ; blue
show:
        lda #$3f
        sta $2006
        lda #0
        sta $2006
        stx $2007
        lda #$08
        sta $2001
idle:
        jmp idle
far:
        lda #0
""" + mmc1_write("$e000") + """
        lda #$02        ; 32 KiB mode: bank 1 at $C000
""" + mmc1_write("$8000") + """
        lda $f000
        sta $13
        lda #$1e
""" + mmc1_write("$8000") + """
        rts
"""

MMC1_BANK = """
entry:
        lda #2
""" + mmc1_write("$e000") + """
        clc
        lda $9000       ; this bank's
        adc $11
        sta $11
        rts
"""


def mmc1(work):
    """four 16 KiB PRG banks and four 4 KiB CHR pages: bank switches from the
    fixed and the switchable window, the 32 KiB mode, split CHR pages"""
    code, labels = assemble(MMC1, origin=0xC000)
    banked, _ = assemble(MMC1_BANK)
    prg = b""
    for bank in range(4):
        page = bytearray((code if bank == 3 else banked).ljust(16384, b"\xEA"))
        page[0x1000] = 1 + bank          # $9000
        page[0x3000] = 0x70 + bank       # $B000 / $F000
        if bank == 3:
            page[-6:] = bytes([labels["idle"] & 0xFF, labels["idle"] >> 8]) + bytes([0x00, 0xC0]) * 2
        prg += bytes(page)
    chr_rom = b"".join(bytes([0x30 + n]) * 4096 for n in range(4))
    rom = work / "mmc1.nes"
    rom.write_bytes(bytes([0x4E, 0x45, 0x53, 0x1A, 4, 2, 0x10, 0x00] + [0] * 8) + prg + chr_rom)
    frames = ("--frames", "30")
    host = project(rom, work / "mmc1-interp", "--nes-interp")
    reference = run_hash(run(host, *frames, "--ppm", work / "mmc1.ppm"))
    px = (work / "mmc1.ppm").read_bytes().split(b"\n255\n", 1)[1][:3]
    assert px[0] > 150 and px[2] < 100, f"MMC1 checks failed: {tuple(px)}"
    coverage = work / "mmc1.cov"
    run(host, *frames, "--coverage", coverage)
    for name, options in (("static", ()), ("profiled", ("--coverage", coverage))):
        host = project(rom, work / f"mmc1-{name}", "--meta-precise", *options)
        native = run_hash(run(host, *frames))
        assert native == reference, f"MMC1 {name} {native} != interpreter {reference}"
    return reference


def mmc3_write(select, value):
    return f"    lda #{select}\n    sta $8000\n    lda #{value}\n    sta $8001\n"


MMC3 = """
reset:
        sei
        cld
        ldx #$ff
        txs
        lda #0
        sta $2000
        sta $2001
        sta $10
        sta $11
        lda #1          ; horizontal
        sta $a000
""" + mmc3_write(6, 2) + mmc3_write(7, 3) + """
        jsr $8100       ; code in a switchable window (bank 2)
        lda $12
        cmp #5
        beq routine_ran
        jmp bad
routine_ran:
        lda $8000       ; 8 KiB banks 2 and 3
        clc
        adc $a000
        sta $11
""" + mmc3_write(0x46, 1) + """
        lda $c000       ; swapped: bank 1 at $C000, the second last at $8000
        clc
        adc $11
        sta $11
        lda $8000
        clc
        adc $11
        sta $11
""" + mmc3_write(0, 4) + mmc3_write(2, 9) + """
        lda #0
        sta $2006
        sta $2006
        lda $2007
        lda $2007
        cmp #$34
        bne bad
        lda #$10
        sta $2006
        lda #0
        sta $2006
        lda $2007
        lda $2007
        cmp #$39
        bne bad
        lda $11         ; 3 + 4 + 2 + 7
        cmp #16
        bne bad
        lda #20         ; an IRQ every 21 rendered lines
        sta $c000
        sta $c001
        sta $e001
        lda #$08
        sta $2001
        lda #$40        ; no APU frame IRQ: only the mapper's
        sta $4017
        cli
wait:
        lda $10
        cmp #30
        bcc wait
        sei
        sta $e000
        ldx #$16        ; red
        jmp show
bad:
        ldx #$12        ; blue
show:
        lda #0
        sta $2001
        lda #$3f
        sta $2006
        lda #0
        sta $2006
        stx $2007
        lda #$08
        sta $2001
idle:
        jmp idle
irq:
        sta $e000
        sta $e001
        inc $10
        rti
"""


def mmc3(work):
    """eight 8 KiB PRG banks and sixteen 1 KiB CHR pages: both PRG modes, the
    CHR pages and the line counter's IRQ; the fixed $E000 window is translated"""
    code, labels = assemble(MMC3, origin=0xE000)
    prg = b""
    for bank in range(8):
        page = bytearray([1 + bank]) + bytearray([0xEA]) * 8191
        if bank == 7:
            page = bytearray(code.ljust(8192, b"\xEA"))
            page[-6:] = b"".join(bytes([labels[n] & 0xFF, labels[n] >> 8]) for n in ("idle", "reset", "irq"))
        if bank == 2:
            routine, _ = assemble("    lda #5\n    sta $12\n    rts\n", origin=0x8100)
            page[0x100:0x100 + len(routine)] = routine
        prg += bytes(page)
    chr_rom = b"".join(bytes([0x30 + n]) * 1024 for n in range(16))
    rom = work / "mmc3.nes"
    rom.write_bytes(bytes([0x4E, 0x45, 0x53, 0x1A, 4, 2, 0x40, 0x00] + [0] * 8) + prg + chr_rom)
    host = project(rom, work / "mmc3-interp", "--nes-interp")
    hashes = []
    for name, player, options in (("interp", host, ()), ("fast", project(rom, work / "mmc3-fast"), ()),
                                  ("precise", project(rom, work / "mmc3-precise", "--meta-precise"), ())):
        picture = work / f"mmc3-{name}.ppm"
        out = run(player, "--frames", "30", "--ppm", picture, *options)
        px = picture.read_bytes().split(b"\n255\n", 1)[1][:3]
        assert px[0] > 150 and px[2] < 100, f"MMC3 {name} checks failed: {tuple(px)}"
        hashes.append((out.split("run_hash=")[1].split()[0], picture.read_bytes()))
    assert hashes[2] == hashes[0], "MMC3: precise translation differs from the interpreter"
    assert hashes[1][1] == hashes[0][1], "MMC3: fast translation shows another picture"
    # the run's coverage names the 8 KiB bank: its code is translated in turn
    coverage = work / "mmc3.cov"
    run(work / "mmc3-precise" / "host" / "build" / "synth_host", "--frames", "30", "--coverage", coverage)
    assert any(line.startswith("01 0100 ") for line in coverage.read_text().splitlines()), "MMC3: bank 2 not covered"
    again = project(rom, work / "mmc3-profiled", "--meta-precise", "--coverage", coverage)
    out = run(again, "--frames", "30")
    assert out.split("run_hash=")[1].split()[0] == hashes[0][0], "MMC3: translated bank differs"
    assert "0x8100" in (work / "mmc3-profiled" / "src" / "nes_gen.c").read_text(), "MMC3: bank 2 not translated"


def main():
    work = Path(tempfile.mkdtemp(prefix="nes_e2e_"))
    h = picture(work)
    r = recompiler(work)
    u = unrom(work)
    unrom_window_switch(work)
    unrom_32k(work)
    prg_ram(work)
    cnrom(work)
    axrom(work)
    mmc1(work)
    mmc3(work)
    p = pokitto(work)
    print("ok: NES e2e (picture stable", h + "; recompiled precise = interpreter", r + ", static and profiled; UNROM",
          u + "; Pokitto", p + ")")


if __name__ == "__main__":
    main()
