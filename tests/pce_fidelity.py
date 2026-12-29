#!/usr/bin/env python3
"""PC Engine events against region boundaries: native code must take each interrupt where the interpreter does.

Synthetic HuCard.  The main loop drifts (a delay of varying length), switches the CPU speed and runs block
transfers; a raster interrupt whose line moves and the timer interrupt fire across it.  Each handler writes the
address it interrupted to RAM and shows the count as the backdrop colour, so one late interrupt changes the
fingerprint.  Compared: interpreter, recompilation from the reported coverage, and from half of it."""
from __future__ import annotations

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_pce_e2e as e2e  # noqa: E402

PROGRAM = """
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
    sta $00
    sta $10
    lda #$48
    sta $11
    lda #$0B
    sta $0000
    lda #$1F
    sta $0002
    lda #$04
    sta $0003
    lda #$0A
    sta $0000
    lda #$02
    sta $0002
    lda #$00
    sta $0003
    lda #$0D
    sta $0000
    lda #$EF
    sta $0002
    lda #$00
    sta $0003
    lda #$0C
    sta $0000
    lda #$02
    sta $0002
    lda #$17
    sta $0003
    lda #$06
    sta $0000
    lda #$48
    sta $0002
    lda #$00
    sta $0003
    lda #$05
    sta $0000
    lda #$8C
    sta $0002
    lda #$00
    sta $0003
    lda #$05
    sta $0C00
    lda #$01
    sta $0C01
    lda #$00
    sta $1402
    cli
main:
    inc $10
    lda $10
    and #$1F
    tax
delay:
    dex
    bpl delay
    lda $10
    and #$04
    beq fast
    csl
    bra go
fast:
    csh
go:
    tii $E000,$2800,$0040
    tdd $E03F,$283F,$0007
    lda $10
    sta $2900
    tai $2900,$2A00,$0021
    jmp main
irq1:
    pha
    phx
    lda $0000
    jsr log
    lda $11
    clc
    adc #$13
    sta $11
    lda #$06
    sta $0000
    lda $11
    sta $0002
    lda #$00
    sta $0003
    plx
    pla
    rti
timer:
    pha
    phx
    sta $1403
    jsr log
    plx
    pla
    rti
log:
    tsx
    lda $2106,x
    pha
    lda $2107,x
    ldx $00
    sta $2400,x
    pla
    sta $2300,x
    inc $00
    lda #$00
    sta $0402
    sta $0403
    lda $00
    sta $0404
    lda #$00
    sta $0405
    rts
"""


def card():
    code, labels = e2e.assemble(PROGRAM, 0xE000)
    rom = bytearray(code.ljust(0x8000, b"\xFF"))
    for at, name in ((0x1FF6, "irq1"), (0x1FF8, "irq1"), (0x1FFA, "timer"), (0x1FFC, "irq1"), (0x1FFE, "boot")):
        rom[at] = labels[name] & 0xFF
        rom[at + 1] = labels[name] >> 8
    return bytes(rom)


def main():
    e2e.M0RECOMP = sys.argv[1]
    work = Path(sys.argv[2])
    work.mkdir(parents=True, exist_ok=True)
    rom = work / "events.pce"
    rom.write_bytes(card())
    interp = e2e.project(rom, work / "interp", "--nes-interp")
    coverage = work / "events.cov"
    coverage.unlink(missing_ok=True)
    e2e.run(interp, "--frames", "30", "--coverage", coverage)
    lines = coverage.read_text().splitlines(keepends=True)
    heads = [l for l in lines if not l.startswith("#")]
    thin = work / "thin.cov"                      # half the heads: native and interpreted code alternate
    thin.write_text("".join(l for l in lines if l.startswith("#")) + "".join(heads[::2]))
    covered = e2e.project(rom, work / "covered", "--meta-precise", "--coverage", coverage)
    thinned = e2e.project(rom, work / "thinned", "--meta-precise", "--coverage", thin)
    for name in ("covered", "thinned"):           # a project with nothing translated would prove nothing
        sources = "".join(f.read_text() for f in (work / name / "src").glob("pce_gen*.c"))
        assert "int32_t r_0(" in sources, f"{name}: nothing was translated"
    seen = set()
    for frames in ("1", "2", "3", "7", "30", "120"):
        reference = e2e.run_hash(e2e.run(interp, "--frames", frames))
        for name, host in (("covered", covered), ("thinned", thinned)):
            got = e2e.run_hash(e2e.run(host, "--frames", frames))
            assert got == reference, f"{name} after {frames} frames: {got} != interpreter {reference}"
        seen.add(reference)
    assert len(seen) > 3, f"the program does not evolve: {seen}"
    e2e.run(interp, "--frames", "30", "--ppm", work / "shot.ppm")
    body = (work / "shot.ppm").read_bytes().split(b"\n255\n", 1)[1]
    assert any(body), "no interrupt was taken: the backdrop stayed black"
    print("pce fidelity ok")


if __name__ == "__main__":
    main()
