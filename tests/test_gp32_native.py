#!/usr/bin/env python3
"""A GP32 native project (--coverage) builds and ends in the interpreter's
machine state, on a synthetic ARM and Thumb application.

usage: test_gp32_native.py M0RECOMP SOURCE_DIR
"""
import hashlib
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess
import sys
import tempfile

BASE = 0x0C000000


def application():
    """A loop on the pad register: a conditional branch, a computed jump
    through a table, a Thumb routine and a counter kept in SDRAM."""
    ldr = lambda rd, at, literal: 0xE59F0000 | rd << 12 | (literal - at - 8)
    jump = lambda op, at, to: op | ((to - at - 8) >> 2 & 0xFFFFFF)
    words = [
        ldr(1, 0x1C, 0x70),            # 1c ldr r1, =PEDAT
        0xE5910000,                    # 20 ldr r0, [r1]
        0xE3100C01,                    # 24 tst r0, #0x100
        jump(0x0A000000, 0x28, 0x34),  # 28 beq 34
        0xE2833001,                    # 2c add r3, r3, #1
        jump(0xEA000000, 0x30, 0x38),  # 30 b 38
        0xE2833002,                    # 34 add r3, r3, #2
        0xE2032001,                    # 38 and r2, r3, #1
        0xE79FF102,                    # 3c ldr pc, [pc, r2, lsl #2]
        0xE1A00000,                    # 40 nop
        BASE + 0x4C, BASE + 0x54,      # 44 the table
        0xE2833004,                    # 4c add r3, r3, #4
        jump(0xEA000000, 0x50, 0x58),  # 50 b 58
        0xE2833008,                    # 54 add r3, r3, #8
        ldr(4, 0x58, 0x74),            # 58 ldr r4, =thumb
        0xE1A0E00F,                    # 5c mov lr, pc
        0xE12FFF14,                    # 60 bx r4
        ldr(5, 0x64, 0x78),            # 64 ldr r5, =counter
        0xE5853000,                    # 68 str r3, [r5]
        jump(0xEA000000, 0x6C, 0x8C),  # 6c b 8c
        0x15600030, BASE + 0x7C + 1, BASE + 0x1000,
        0xF0004676,                    # 7c mov r6, lr ; 7e bl 86 (high)
        0x4730F802,                    # 80 bl 86 (low) ; 82 bx r6
        0x20010000,                    # 84 padding ; 86 movs r0, #1
        0x4770D0FD,                    # 88 beq 86 (not taken) ; 8a bx lr
        0xE1B07063,                    # 8c movs r7, r3, rrx
        0xE09F821F,                    # 90 adds r8, pc, pc, lsl r2
        0xE0B79028,                    # 94 adcs r9, r7, r8, lsr #32
        0xE28FA018,                    # 98 add r10, pc, #0x18 (b8)
        0xE28FF003,                    # 9c add pc, pc, #3 (a7 aligned to a4)
        0xEAFFFFFE,                    # a0 trap
        0xE321F0D2,                    # a4 msr cpsr_c, #0xd2 (IRQ)
        0xE361F0F3,                    # a8 msr spsr_c, #0xf3 (Thumb SVC)
        0xE28FE003,                    # ac add lr, pc, #3 (IRQ lr = b7)
        0xE1B0F00E,                    # b0 movs pc, lr (restore before aligning)
        0xE001E7FE,                    # b4 trap ; b6 b bc
        jump(0xEA000000, 0xB8, 0x1C),
    ]
    # Immediate shifts, all sixteen register ALU operations on r7 and r3, then BX r10.
    thumb = [0x001F, 0x083F, 0x101F] + [0x401F | op << 6 for op in range(16)]
    # MOV r8, pc; CMP r8, pc; ADD r8, r3; MOV r9, r8. MOV pc, pc skips the trap.
    thumb += [0x46F8, 0x45F8, 0x4498, 0x46C1, 0x46FF, 0xE7FE]
    # BMI checks that CMP's negative result survived ADD and both MOVs.
    # CMP pc, r8; MOVS r0, #0; ADD pc, r0 skips the last trap.
    thumb += [0xD400, 0xE7FE, 0x45C7, 0x2000, 0x4487, 0xE7FE]
    # At fa and fc, aligned PC + 4 and aligned PC must yield the same address.
    thumb += [0xA701, 0xA600, 0x42BE, 0xD000, 0xE7FE]
    # Save SP in r7, subtract 508, reconstruct the original SP in r6 and restore SP.
    thumb += [0xAF00, 0xB0FF, 0xAE7F, 0xB07F]
    # Check both r6 and the restored SP against r7. BNE at 10e targets the trap at 102.
    thumb += [0x42BE, 0xD1F8, 0x45BD, 0xD000, 0xE7FE]
    # Both LDRs at 116 and 118 read the literal at 120. BNE returns to the trap at 114.
    thumb += [0x4F02, 0x4E01, 0x42BE, 0xD1FA, 0xE001]  # Branch over the literal.
    words.extend(lo | hi << 16 for lo, hi in zip(thumb[::2], thumb[1::2]))
    words.append(0x89ABCDEF)
    # Use the SDRAM counter address as a temporary SP. Store r7 at SP + 1020,
    # clear r6, reload it, restore SP and compare before returning to ARM.
    thumb = [0x46E8, 0x46AD, 0x97FF, 0x2600, 0x9EFF, 0x46C5, 0x42BE, 0xD000, 0xE7FE,
             # Store and reload at r5 + 124. BNE returns to the trap at 134.
             0x67EF, 0x2600, 0x6FEE, 0x42BE, 0xD1F9, 0x4750, 0x46C0]
    words.extend(lo | hi << 16 for lo, hi in zip(thumb[::2], thumb[1::2]))
    # Independent run for budget, flag forwarding and changed opcode exits.
    words.extend([0x300120ff, 0x38012800])  # MOVS, ADDS, CMP, SUBS
    words.extend([0xE5910000, 0xE3500000, 0x0AFFFFFC])  # Poll a zero SDRAM word at 14c.
    size = 0x1C + 4 * len(words)
    head = [jump(0xEA000000, 0, 0x1C), BASE] + [BASE + size] * 5
    return struct.pack("<%dI" % (7 + len(words)), *head, *words)


def fxe(payload):
    """The FXE wrapper with a 4 byte key of zeros."""
    header = struct.pack("<4sII32s", b"fxe ", 32, 0x454, b"GP32 native").ljust(1116, b"\0")
    return header + struct.pack("<II", len(payload), 4) + b"\xff" * 4 + payload


def run(*command, **options):
    result = subprocess.run([str(item) for item in command], capture_output=True, text=True, **options)
    if result.returncode:
        sys.exit(f"{command}\n{result.stdout}\n{result.stderr}")
    return result.stdout


def check_bundle(project, work):
    # The reset vector reads GPBDAT. Active-low A selects the loop at 0xc.
    bios, card, script = (work / name for name in ("bios.bin", "test.smc", "boot.txt"))
    bios.write_bytes(struct.pack("<6I", 0xE59F000C, 0xE5901000, 0xE3110901,
                                 0x0AFFFFFE, 0xEAFFFFFE, 0x1560000C).ljust(524288, b"\0"))
    card.write_bytes(bytes(2048 * 264))
    script.write_text("0:A\n1:+START\n3:-START\n")
    build = work / "standalone"
    run("cmake", "-S", project, "-B", build, "-DM0_GP32_LTO=OFF",
        f"-DM0_GP32_STANDALONE_SMC={card}", f"-DM0_GP32_STANDALONE_BIOS={bios}",
        f"-DM0_GP32_STANDALONE_BOOT_INPUT={script}", "-DM0_GP32_STEPS=15000")
    run("cmake", "--build", build, "--target", "run_headless", "--parallel", "2")
    boot = next(build.rglob("m0_gp32_boot"))

    def launch(*args):
        return subprocess.run([boot, *args], cwd=build, check=True, text=True,
                              capture_output=True).stderr

    saved = build / "game-save/game.smc"
    assert saved.read_bytes() == card.read_bytes()
    with saved.open("r+b") as output:
        output.write(b"save")
    assert "steps=15000 pc=0000000c" in launch("--bundle", "15000", "script.ppm")
    assert saved.read_bytes().startswith(b"save")
    assert struct.unpack_from("<4H", (build / "game.pkg").read_bytes(), 88 + 524288) == (64, 256, 256, 0)
    script.write_text("0:B\n")
    run("cmake", "--build", build, "--target", "m0_gp32_boot")
    embedded = launch("--bundle", "15000", "embedded.ppm")
    external = launch(bios, "15000", "external.ppm", "--smc", saved, "--readonly")
    assert "steps=15000 pc=00000010" in embedded and embedded == external, (embedded, external)
    assert (build / "embedded.ppm").read_bytes() == (build / "external.ppm").read_bytes()


def main():
    m0recomp, source = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    environment = dict(os.environ, SDL_AUDIODRIVER="dummy")
    with tempfile.TemporaryDirectory() as work:
        work = Path(work)
        payload = application()
        image = payload + bytes(4)
        (work / "app.fxe").write_bytes(fxe(payload))
        code = work / "app.code"
        (work / "app.code.image.bin").write_bytes(image)
        # 34 (one side of the branch) is left out: the interpreter must run it.
        code.write_text("# deepeel gp32 code v1: offset length class mode\n"
                        f"base {BASE:08x}\nimage {len(image)} {hashlib.sha1(image).hexdigest()}\n"
                        "0000001c 00000018 natural arm\n00000038 0000000c natural arm\n"
                        "0000004c 00000024 static arm\n0000007c 00000008 natural thumb\n00000086 00000006 natural thumb\n"
                        "0000008c 00000014 natural arm\n000000a4 00000010 natural arm\n"
                        "000000b6 00000002 natural thumb\n000000b8 00000004 natural arm\n"
                        "000000bc 00000064 natural thumb\n00000124 0000001e natural thumb\n00000144 00000008 natural thumb\n"
                        "0000014c 0000000c natural arm\n")
        project = work / "project"
        out = run(m0recomp, work / "app.fxe", "--target", "desktop", "--coverage", code, "-o", project,
                  "--meta-dir", source / "targets/meta")
        assert "GP32 native project" in out, out
        # Compile the C++ generator's pages directly from the exported tree.
        runtime = project / "gp32/runtime"
        exits = work / "exits"
        report = (project / "aot/app_aot.c").read_text()
        assert "ARM_WAIT arm 0c000154 -> 0c00014c stable" in report
        for flags in ([], ["-DM0_ARM_EVENT_WAIT"]):
            run(*shlex.split(os.environ.get("CC") or "cc"), "-std=c11", "-DM0_GP32_PC_TOOLS=0",
                "-DM0_GP32_AOT", *flags, "-I", runtime, source / "tests/gp32_aot_exits.c",
                *sorted((project / "aot").glob("app_aot*.c")), runtime / "s3c2400_bus.c", "-o", exits)
            run(exits)
        plain = work / "desktop"
        run(m0recomp, work / "app.fxe", "--target", "desktop", "-o", plain,
            "--meta-dir", source / "targets/meta")
        check_bundle(plain, work)
        # The bare program is recognised by its file name alone and builds the same code.
        (work / "app.gxb").write_bytes(payload)
        run(m0recomp, work / "app.gxb", "--target", "desktop", "--coverage", code, "-o", work / "bare",
            "--meta-dir", source / "targets/meta")
        for page in (project / "aot").glob("app_aot*.c"):
            assert (work / "bare/aot" / page.name).read_bytes() == page.read_bytes(), page.name
        found = work / "found.code"
        states = {}
        for name, directory in (("native", project), ("interpreter", plain)):
            build = work / name
            run("cmake", "-S", directory, "-B", build, "-DM0_GP32_LTO=OFF", env=environment)
            run("cmake", "--build", build, "--target", "m0_gp32_bench", "--parallel", "2", env=environment)
            bench = next(build.rglob("m0_gp32_bench"))
            out = run(bench, "--hle", "2000000", "--exec", work / "app.fxe",
                      "--found", found, env=environment)
            assert "skipped=0.0%" in out, out
            states[name] = re.search(r"state=([0-9a-f]+)", out).group(1)
            if name == "native":
                share = float(re.search(r"interpreted=([0-9.]+)%", out).group(1))
                assert 0 < share < 25, out
        assert states["native"] == states["interpreter"], states
        # Reinject the missing branch into the original image's map.
        assert "34 4 natural arm" in found.read_text().splitlines()
        merged = work / "merged.code"
        merged.write_text(code.read_text() + found.read_text())
        runtime, counts = project / "gp32/runtime", work / "counts.txt"
        recompile = [sys.executable, "-P", "-B", runtime / "recompile.py", code, work / "app.code.image.bin"]

        run(*recompile[:4], merged, recompile[-1], work / "merged.c")
        assert any("case 0x0c000034u:" in part.read_text() for part in work.glob("merged.part*.c"))

        # Exported and in-tree builds must use the same generator.
        run(*recompile, work / "app_aot.c")
        parts = sorted((project / "aot").glob("app_aot.part*.c"))
        assert parts
        for part in parts:
            assert part.read_bytes() == (work / part.name).read_bytes(), part
        generated = "".join(part.read_text() for part in parts)
        assert "region_arm_" in generated and "region_thumb_" in generated
        for target in ("0c00001c", "0c000086"):
            assert f"at_{target}:" in generated or f"near_{target}:" in generated, target
        assert "goto after_" in generated and "goto near_" in generated
        run(*recompile, work / "local.c")
        run(*shlex.split(os.environ.get("CC") or "cc"), "-std=c11", "-DM0_GP32_PC_TOOLS=0",
            "-DM0_GP32_AOT", "-I", runtime, source / "tests/gp32_aot_exits.c",
            *sorted(work.glob("local*.c")), runtime / "s3c2400_bus.c", "-o", exits)
        run(exits)
        assert "armv4t_arm_memory(" in generated
        for handler, operation in (("arm_e12fff14", "armv4t_exchange(cpu, cpu->r[4])"),
                                   ("thumb_4770", "armv4t_exchange(cpu, cpu->r[14])"),
                                   ("arm_e2833001", "cpu->r[3] = gp32_alu(cpu, 4,"),
                                   ("thumb_46f8", "cpu->r[8] = gp32_alu(cpu, 13, 0u, pc + 4u, false,"),
                                   ("thumb_45f8", "gp32_alu(cpu, 10, cpu->r[8], pc + 4u, true,"),
                                   ("thumb_4498", "cpu->r[8] = gp32_alu(cpu, 4, cpu->r[8], cpu->r[3], false,"),
                                   ("thumb_4487", "gp32_alu(cpu, 4, pc + 4u, cpu->r[0], false,"),
                                   ("thumb_45c7", "gp32_alu(cpu, 10, pc + 4u, cpu->r[8], true,"),
                                   ("thumb_67ef", "return gp32_thumb_word(cpu, pc, T4_STR, 7, 5, 124);"),
                                   ("thumb_6fee", "return gp32_thumb_word(cpu, pc, T4_LDR, 6, 5, 124);"),
                                   ("thumb_97ff", "return gp32_thumb_word(cpu, pc, T4_STR, 7, 13, 1020);"),
                                   ("thumb_9eff", "return gp32_thumb_word(cpu, pc, T4_LDR, 6, 13, 1020);"),
                                   ("thumb_4f02", "return gp32_thumb_word(cpu, pc, T4_LDR, 7, 15, 8);"),
                                   ("thumb_4e01", "return gp32_thumb_word(cpu, pc, T4_LDR, 6, 15, 4);"),
                                   ("thumb_a701", "cpu->r[7] = ((pc + 4u) & ~3u) + 4u;"),
                                   ("thumb_ae7f", "cpu->r[6] = cpu->r[13] + 508u;"),
                                   ("thumb_b0ff", "cpu->r[13] = cpu->r[13] - 508u;"),
                                   ("thumb_b07f", "cpu->r[13] = cpu->r[13] + 508u;"),
                                   ("thumb_46ff", "armv4t_jump(cpu, target)"),
                                   ("thumb_83f", "shift(cpu->r[7], 1, 32u, cpu->cpsr)"),
                                   ("thumb_41df", "shift(cpu->r[7], 3, cpu->r[3], cpu->cpsr)"),
                                   ("thumb_425f", "gp32_alu(cpu, 2, 0u, cpu->r[3], true,"),
                                   ("thumb_435f", "cpu->r[7] *= cpu->r[3]"),
                                   ("thumb_2001", "cpu->r[0] = gp32_alu(cpu, 13,"),
                                   ("arm_e1b07063", "shift(cpu->r[3], 4, 0u, cpu->cpsr)"),
                                   ("arm_e09f821f", "shift(pc + 12u, 0, cpu->r[2], cpu->cpsr)"),
                                   ("arm_e09f821f", "gp32_alu(cpu, 4, pc + 12u, rhs.value, true, rhs.carry)"),
                                   ("arm_e0b79028", "shift(cpu->r[8], 1, 32u, cpu->cpsr)"),
                                   ("arm_e28ff003", "armv4t_jump(cpu, target)"),
                                   ("arm_e1b0f00e", "gp32_alu(cpu, 13, 0u, rhs.value, false, rhs.carry)"),
                                   ("arm_e1b0f00e", "armv4t_restore(cpu, target)"),
                                   ("arm_e3100c01", "gp32_alu(cpu, 8,")):
            body = generated.split(f"Step {handler}(", 1)[1].split("}", 1)[0]
            assert operation in body, body

        def hybrid(name, *options):
            generated = work / f"{name}-aot/app_aot.c"
            generated.parent.mkdir()
            if options[0] in ("--compact", "--page-profile"):
                run(*recompile[:4], options[0], generated, *options[1:])
            else:
                run(*recompile, generated, *options)
            build = work / name
            run("cmake", "-S", runtime, "-B", build, "-DM0_GP32_LTO=OFF", f"-DM0_GP32_AOT={generated}",
                env=environment)
            run("cmake", "--build", build, "--target", "m0_gp32_bench", "--parallel", "2", env=environment)
            bench = next(build.rglob("m0_gp32_bench"))
            return run(bench, "--hle", "2000000", "--exec", work / "app.fxe",
                       env=dict(environment, M0_GP32_COUNTS=str(counts), M0_GP32_PAGES=str(work / "pages")))

        hybrid("count", "--count")
        # Matching final states alone could hide a shared trap on exception return.
        visits = {int(address, 16) - BASE: int(hits)
                  for address, hits in map(str.split, counts.read_text().splitlines())}
        for offset in (0x9C, 0xB0, 0xB6, 0xB8, *range(0xBC, 0xEC, 2), 0xEE, 0xF2, 0xF4, 0xF6,
                       *range(0xFA, 0x102, 2), *range(0x104, 0x114, 2), *range(0x116, 0x120, 2),
                       *range(0x124, 0x134, 2), *range(0x136, 0x142, 2)):
            assert visits.get(offset, 0) > 1, (offset, visits)
        out = hybrid("whole", "--hybrid")
        assert re.search(r"state=([0-9a-f]+)", out).group(1) == states["interpreter"], out
        for share in ("1", "60", "100"):
            out = hybrid(f"hybrid{share}", "--hybrid", "--hot", counts, "--share", share)
            assert re.search(r"state=([0-9a-f]+)", out).group(1) == states["interpreter"], (share, out)
            assert float(re.search(r"interpreted=([0-9.]+)%", out).group(1)) < 25, (share, out)
        for name, options in (("profile", ["--page-profile"]), ("compact", ["--compact"]),
                              ("mixed", ["--compact", code, recompile[-1], work / "pages", "1"])):
            out = hybrid(name, *options)
            assert re.search(r"state=([0-9a-f]+)", out).group(1) == states["interpreter"], (name, out)
            if name == "profile":
                assert int((work / "pages").read_text().split()[0], 16) == BASE
            if name == "mixed":
                assert (work / "mixed-aot/app_aot.part000.c").exists()
        # A map without its image is refused.
        (work / "app.code.image.bin").unlink()
        failed = subprocess.run([str(m0recomp), str(work / "app.fxe"), "--target", "desktop", "--coverage",
                                 str(code), "-o", str(work / "refused"), "--meta-dir",
                                 str(source / "targets/meta")], capture_output=True, text=True)
        assert failed.returncode and "missing the covered image" in failed.stderr, failed.stderr
    print("ok")


if __name__ == "__main__":
    main()
