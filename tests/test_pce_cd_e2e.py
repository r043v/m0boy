#!/usr/bin/env python3
"""PC Engine CD recompilation end to end on a synthetic disc.

The fixture is a four-sector data track built here, no BIOS and no game:
the IPL header loads sector 2 at $4000 into CD RAM page $80, and the
program sets up the VDC/VCE/PSG, reads a table in CD RAM, writes CD RAM and
WRAM and draws through a subroutine on every VBlank.  The interpreter host
records its coverage v1 (disc offsets, CPU addresses and MPR contexts); the
recompiled precise host must run the translated code with the interpreter's
run_hash and identical PPM/WAV captures."""
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_pce_e2e import assemble  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
M0RECOMP = Path(os.environ.get("M0RECOMP", ROOT / "build" / "bin" / "m0recomp"))
ENV = dict(os.environ, SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="dummy")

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
    lda #$80
    tam #$04
    ; VDC: 256 pixels wide, 60 lines, background on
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
    lda #$3B
    sta $0002
    lda #$00
    sta $0003
    lda #$0C
    sta $0000
    lda #$00
    sta $0002
    sta $0003
    lda #$0E
    sta $0000
    lda #$00
    sta $0002
    sta $0003
    lda #$09
    sta $0000
    lda #$10
    sta $0002
    lda #$00
    sta $0003
    lda #$05
    sta $0000
    lda #$88
    sta $0002
    lda #$00
    sta $0003
    ; BAT (4,4) = character 1
    lda #$00
    sta $0000
    lda #$04
    sta $0002
    lda #$01
    sta $0003
    lda #$02
    sta $0000
    lda #$01
    sta $0002
    lda #$00
    sta $0003
    ; character 1 planes: copy 16 table bytes from CD RAM to two VDC words each
    lda #$00
    sta $0000
    lda #$10
    sta $0002
    lda #$00
    sta $0003
    lda #$02
    sta $0000
    ldx #$00
copy:
    lda table,x
    sta $0002
    lda #$00
    sta $0003
    inx
    cpx #$10
    bne copy
    ; VCE: backdrop green, entry 1 red
    lda #$00
    sta $0402
    lda #$00
    sta $0404
    lda #$01
    sta $0405
    lda #$01
    sta $0402
    lda #$38
    sta $0404
    lda #$00
    sta $0405
    ; PSG channel 0 DDA at constant level
    lda #$00
    sta $0800
    lda #$FF
    sta $0801
    lda #$FF
    sta $0805
    lda #$DF
    sta $0804
    lda #$1F
    sta $0806
    lda #$00
    sta $2010
    lda #$5A
    sta $2011
main:
wait_vbl:
    lda $0000
    and #$20
    beq wait_vbl
    jsr draw
    lda $2010
    clc
    adc #$5A
    eor #$A5
    rol a
    sta $2011
    inc $2012
    jmp main
draw:
    inc $2010
    lda $2010
    eor #$A5
    sta $5900
    lda #$00
    sta $0000
    lda #$10
    sta $0002
    lda #$00
    sta $0003
    lda #$02
    sta $0000
    lda $2010
    eor #$A5
    sta $0002
    lda #$00
    sta $0003
    lda table+1
    eor $5900
    sta $2013
    rts
    .org $4400
table:
    .byte $FF,$FF,$FF,$FF,$FF,$FF,$FF,$FF
    .byte $00,$00,$00,$00,$00,$00,$00,$00
"""


def synthetic_disc() -> bytes:
    code, labels = assemble(PROGRAM, 0x4000)
    assert len(code) <= 0x800, len(code)
    sector = code.ljust(2048, b"\xFF")
    disc = bytearray(4 * 2048)
    ipl = memoryview(disc)[2048:4096]
    ipl[2] = 2                 # sector 2 holds the program
    ipl[3] = 1                 # one sector
    ipl[4], ipl[5] = 0x00, 0x40  # load at $4000
    ipl[6], ipl[7] = 0x00, 0x40  # entry $4000
    ipl[32:32 + 23] = b"PC Engine CD-ROM SYSTEM"
    ipl[8:13] = bytes([0, 1, 2, 3, 4])  # MPR2..6 = $80..$84
    disc[2 * 2048:3 * 2048] = sector
    return bytes(disc)


def run(*args):
    r = subprocess.run([str(a) for a in args], text=True, capture_output=True, env=ENV)
    if r.returncode:
        raise RuntimeError(" ".join(map(str, args)) + "\n" + r.stdout + r.stderr)
    return r.stdout + r.stderr


def build(recompiler, disc, work, tag, *options):
    project = work / tag
    report = run(recompiler, "--system", "pce", disc, "--target", "desktop",
                 "--output-prefix", tag, "-o", project, *options)
    run("cmake", "-G", "Ninja", "-S", project / "host", "-B", project / "build",
        "-DCMAKE_BUILD_TYPE=Release")
    run("ninja", "-C", project / "build", "-j1")
    return project, project / "build" / f"{tag}_host", report


def hash_of(text):
    m = re.search(r"run_hash=([0-9a-f]+)", text)
    assert m, text
    return m.group(1)


def main():
    with tempfile.TemporaryDirectory(prefix="pce_cd_e2e_") as tmp:
        work = Path(tmp)
        disc = work / "synthetic.pcecd"
        disc.write_bytes(synthetic_disc())
        interp, interp_host, _ = build(M0RECOMP, disc, work, "cd_interp", "--nes-interp")
        cov = work / "cd.cov"
        out = run(interp_host, "--frames", "4", "--coverage", cov,
                  "--ppm", work / "interp.ppm", "--wav", work / "interp.wav")
        assert cov.is_file() and cov.read_text().startswith("# deepeel pce coverage v1")
        rows = [l for l in cov.read_text().splitlines() if l and not l.startswith("#")]
        assert rows and all(" @" in l and " ~" in l for l in rows), rows[:4]
        assert any(int(l.split()[1], 16) >= 0x1000 for l in rows), "coverage is not on the disc track"
        ref = hash_of(out)
        native, native_host, report = build(M0RECOMP, disc, work, "cd_native",
                                            "--meta-precise", "--coverage", cov)
        assert "compiled" in report and re.search(r"instructions:\s+([1-9]\d*)\s+compiled", report), report
        gen = "".join(f.read_text() for f in sorted((native / "src").glob("pce_gen*.c")))
        assert "int32_t r_0(" in gen and "PCE_RD(" in gen and "PCE_WR(" in gen, "no translated code"
        out_native = run(native_host, "--frames", "4",
                         "--ppm", work / "native.ppm", "--wav", work / "native.wav")
        assert hash_of(out_native) == ref, (out_native, out)
        assert (work / "native.ppm").read_bytes() == (work / "interp.ppm").read_bytes()
        assert (work / "native.wav").read_bytes() == (work / "interp.wav").read_bytes()
        # --interp on the recompiled project is the same oracle
        out_interp = run(native_host, "--frames", "4", "--interp")
        assert hash_of(out_interp) == ref, (out_interp, out)
        print("pce cd e2e ok:", ref, len(rows), "coverage rows")


if __name__ == "__main__":
    main()
