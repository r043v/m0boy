#!/usr/bin/env python3
"""A recompiled GBA cartridge ends in the interpreter's state, cycle for cycle,
on a synthetic program: ARM and Thumb, ROM and RAM, interrupts, Halt, and a
routine in RAM whose code an interrupt handler rewrites at each frame.

usage: test_gba_native.py M0RECOMP
"""
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

# Assembled for ARMv4T from this source, at 0x080000c0.
SOURCE = """
main:   ldr r0, =0x03000000
        adr r1, ramcode
        mov r2, #12
copy:   ldr r3, [r1], #4
        str r3, [r0], #4
        subs r2, r2, #1
        bne copy
        adr r1, handler
        ldr r0, =0x03007ffc
        str r1, [r0]
        ldr r0, =0x04000000
        mov r1, #8
        strh r1, [r0, #4]
        mov r1, #1
        ldr r2, =0x04000200
        str r1, [r2]
        strh r1, [r2, #8]
        ldr sp, =0x03007f00
        mov r4, #0
loop:   ldr r5, =0x03000000
        mov r0, r4
        mov lr, pc
        bx r5
        mov r4, r0
        mov r1, #0x05000000
        strh r4, [r1]
        tst r4, #0x70
        swieq 0x020000
        b loop
handler:
        ldr r1, =0x04000202
        mov r0, #1
        strh r0, [r1]
        ldr r1, =0x03000004
        ldrb r0, [r1]
        add r0, r0, #1
        strb r0, [r1]
        bx lr
ramcode:                        @ runs at 0x03000000
        push {r6, lr}
        add r0, r0, #3          @ the handler changes this immediate
        ldr r6, [pc, #24]
        mov lr, pc
        bx r6
        adds r0, r0, r0, ror #7
        eorcs r0, r0, #0x55
        str r0, [pc, #8]
        pop {r6, lr}
        bx lr
        .word thumb + 0x08000001
        .word 0
.thumb
thumb:  push {r4, r5, lr}
        movs r4, #5
        movs r5, #0
1:      muls r0, r4, r0
        lsls r2, r0, #3
        eors r0, r2
        adds r5, r5, r0
        subs r4, #1
        bne 1b
        bl 2f
        movs r0, r5
        pop {r4, r5}
        pop {r1}
        bx r1
2:      add r5, pc
        asrs r5, r5, #1
        bx lr
.ltorg
"""
WORDS = """
    e3a00403 e28f1088 e3a0200c e4913004 e4803004 e2522001 1afffffb e28f1050
    e59f00c0 e5801000 e3a00301 e3a01008 e1c010b4 e3a01001 e59f20ac e5821000
    e1c210b8 e59fd0a4 e3a04000 e3a05403 e1a00004 e1a0e00f e12fff15 e1a04000
    e3a01405 e1c140b0 e3140070 0f020000 eafffff5 e59f1078 e3a00001 e1c100b0
    e59f1070 e5d10000 e2800001 e5c10000 e12fff1e e92d4040 e2800003 e59f6018
    e1a0e00f e12fff16 e09003e0 22200055 e58f0008 e8bd4040 e12fff1e 08000185
    00000000 2405b530 43602500 405000c2 3c01182d f000d1f9 0028f804 bc02bc30
    447d4708 4770106d 03007ffc 04000200 03007f00 04000202 03000004
"""

# A minimal BIOS: start of the cartridge, interrupts and the Halt service.
BIOS = """
    ea000012 ea000011 ea000004 ea00000f ea00000e ea00000d ea000006 ea00000b
    e1a00000 e3a0c301 e3a0b000 e5ccb301 e1a00000 e1b0f00e e92d500f e3a00301
    e28fe000 e510f004 e8bd500f e25ef004 e3a000d2 e129f000 e59fd018 e3a0005f
    e129f000 e59fd010 e28f0001 e12fff10 06c02001 47704686 03007fa0 03007f00
"""


def cartridge():
    head = bytearray(struct.pack("<I", 0xEA00002E).ljust(0xC0, b"\0"))
    head[0xA0:0xA8] = b"GBA TEST"
    head[0xB2] = 0x96
    return bytes(head) + b"".join(struct.pack("<I", int(w, 16)) for w in WORDS.split())


def received():
    """The same program sent through the link cable: it runs in the external RAM,
    past the bytes where the receiver notes how it was sent."""
    image = cartridge()
    return (image[:0xC0] + struct.pack("<I", 0xEA000006).ljust(0x20, b"\0") +
            image[0xC0:].replace(struct.pack("<I", 0x08000185), struct.pack("<I", 0x020001A5)))


def run(*command, **options):
    result = subprocess.run([str(item) for item in command], capture_output=True, text=True, **options)
    if result.returncode:
        sys.exit(f"{command}\n{result.stdout}\n{result.stderr}")
    return result.stdout


def main():
    recompiler = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="m0-gba-") as name:
        work = Path(name)
        rom = work / "test.gba"
        rom.write_bytes(cartridge())
        info = run(recompiler, rom, "--info")
        assert "system=gba\ncpu=arm7tdmi" in info and "title=GBA TEST" in info, info

        def project(kind, *options, rom=rom):
            out = work / kind
            run(recompiler, rom, "--target", "desktop", "-o", out, *options)
            run("cmake", "-S", out, "-B", out / "build", "-DM0_GBA_WINDOW=OFF")
            run("cmake", "--build", out / "build", "--parallel", "2")
            return out / "build/m0_gba"

        code = work / "test.code"
        frames = ("--frames", "400")
        expected = run(project("interpreted"), rom, *frames, "--code", code)
        lines = code.read_text().splitlines()
        assert any(re.match("fb0000", line) for line in lines), "no code met in RAM"

        # Enable prefetch and switch to Thumb. Wait for VCOUNT to leave
        # line zero, then spin at a separate, unclassified back edge.
        poll = work / "poll.gba"
        poll.write_bytes(cartridge()[:0xc0] + struct.pack("<6I6HI",
            0xe59f000c, 0xe3a01901, 0xe1c010b0, 0xe28f0005, 0xe12fff10, 0x04000204,
            0x4a02, 0x8810, 0x2800, 0xd0fc, 0xe7fe, 0x46c0, 0x04000006))
        coverage = work / "poll.code"
        wanted = run(work / "interpreted/build/m0_gba", poll, "--frames", "2", "--code", coverage)
        program = project("poll", "--coverage", coverage, rom=poll)
        report = (work / "poll/aot/game.c").read_text()
        assert "ARM_WAIT thumb 080000de -> 080000da stable" in report
        assert "ARM_WAIT thumb 080000e0 -> 080000e0 unclassified" in report
        assert run(program, poll, "--frames", "2").splitlines()[0] == wanted.strip()
        run("cmake", "-S", work / "poll", "-B", program.parent, "-DCMAKE_C_FLAGS=-DM0_ARM_EVENT_WAIT")
        run("cmake", "--build", program.parent, "--parallel", "2")
        event = run(program, poll, "--frames", "2").splitlines()[0]
        before, after = wanted.split(), event.split()
        assert int(after[1].split("=")[1]) < int(before[1].split("=")[1]), (event, wanted)
        assert after[:1] + after[2:] == before[:1] + before[2:], (event, wanted)

        def native(kind, *maps):
            options = [item for path in maps for item in ("--coverage", path)]
            state, counts = run(project(kind, *options), rom, *frames).splitlines()
            assert state + "\n" == expected, f"{kind}: {state}\ninterpreted: {expected}"
            return [int(n) for n in re.findall(r"=(\d+)", counts)[:2]]

        recompiled, interpreted = native("native", code)
        def generated(kind):
            return "".join(p.read_text() for p in (work / kind / "aot").glob("game.part*.c"))

        assert "armv4t_swi(cpu, &bus, 131072u, pc)" in generated("native")
        versions = [line for line in lines if line.startswith("fb000004 4 natural arm ")]
        assert len(set(versions)) == len(versions) == 256
        assert recompiled > 0 and interpreted == 0, (recompiled, interpreted)
        partial = work / "partial.code"
        partial.write_text("\n".join(line for line in lines if line != versions[0]) + "\n")
        assert native("partial", partial)[1] > 0

        # Holes in the map change neither the state nor the cycles, and two maps add up.
        holes, rest = work / "holes.code", work / "rest.code"
        holes.write_text("\n".join(l for i, l in enumerate(lines) if i % 5 != 3) + "\n")
        rest.write_text(lines[0] + "\n" + "\n".join(l for i, l in enumerate(lines) if i % 5 == 3) + "\n")
        assert native("holes", holes)[1] > interpreted
        assert native("merged", holes, rest) == [recompiled, interpreted]

        # The BIOS image the user gives is recompiled too; without it, the same
        # program runs the services in C.
        bios, booted = work / "bios.bin", work / "booted.code"
        bios.write_bytes(b"".join(struct.pack("<I", int(w, 16)) for w in BIOS.split()).ljust(0x4000, b"\0"))
        image = ("--bios", bios)
        wanted = run(work / "interpreted/build/m0_gba", rom, *frames, *image, "--code", booted)
        assert re.search("^f8000018 4 natural arm", booted.read_text(), re.M), "no code met in the BIOS"
        program = project("booted", "--coverage", booted)
        state, counts = run(program, rom, *frames, *image).splitlines()
        assert state + "\n" == wanted, f"booted: {state}\ninterpreted: {wanted}"
        state, bare = run(program, rom, *frames).splitlines()
        assert state + "\n" == expected, "without its BIOS"
        # Waking from Halt must resume in the recompiled region.
        assert "interpreted=0 " in counts and "interpreted=0 " in bare, (counts, bare)

        assert "armv4t_psr(cpu," in generated("booted")

        # A Thumb BIOS call returns inside the same region. R15 must point
        # past SWI even if the region keeps it implicit between branches.
        sqrt = work / "sqrt.gba"
        sqrt.write_bytes(cartridge().replace(bytes.fromhex("04f82800"), bytes.fromhex("04f808df")))
        services = work / "sqrt.code"
        wanted = run(work / "interpreted/build/m0_gba", sqrt, *frames, "--code", services)
        state, _ = run(project("sqrt", "--coverage", services, rom=sqrt), sqrt, *frames).splitlines()
        assert state + "\n" == wanted, f"Thumb SWI: {state}\ninterpreted: {wanted}"
        assert "armv4t_swi(cpu, &bus, 8u, pc)" in generated("sqrt")

        cable = work / "cable.gba"
        cable.write_bytes(received())
        moved = work / "cable.code"
        wanted = run(project("cable-interpreted", rom=cable), cable, *frames, "--code", moved)
        assert re.search("^fa0001a4 2 natural thumb", moved.read_text(), re.M), "not started in RAM"
        state, counts = run(project("cable", "--coverage", moved, rom=cable), cable, *frames).splitlines()
        assert state + "\n" == wanted, f"cable: {state}\ninterpreted: {wanted}"
        assert "recompiled=0" not in counts, counts
    print(f"native = interpreted: {expected.strip()}, {interpreted} instructions interpreted")


main()
