"""M0+ firmware C dispatch and interpreter agree for both flash maps."""
from __future__ import annotations

import pathlib
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile


def run(*args: object) -> str:
    return subprocess.check_output([str(arg) for arg in args], text=True)


def peripheral_firmware() -> tuple[bytes, list[int]]:
    """A Pokitto loop on the board: CT32B0 interrupts, the three SRAM banks,
    GPIO outputs and the pad.  Returns the image and its instruction offsets."""
    image = bytearray(0x200)
    code: list[int] = []
    literals: list[tuple[int, int, int]] = []

    def op(value: int) -> None:
        code.append(len(image))
        image.extend(struct.pack("<H", value))

    def load(register: int, value: int) -> None:  # ldr register, =value
        literals.append((len(image), register, value))
        op(0)

    def store(rt: int, rn: int, at: int = 0) -> None:
        op(0x6000 | (at // 4) << 6 | rn << 3 | rt)

    def read(rt: int, rn: int, at: int = 0) -> None:
        op(0x6800 | (at // 4) << 6 | rn << 3 | rt)

    reset = len(image)
    load(0, 0x40014000)                       # CT32B0
    op(0x2100 | 200); store(1, 0, 0x1C)       # MR1 = 200
    op(0x2100 | 3 << 3); store(1, 0, 0x14)    # MR1I, MR1R
    load(2, 0xE000E100); load(1, 1 << 18); store(1, 2)
    op(0x2100 | 1); store(1, 0, 4)            # CEN
    load(3, 0xA0002000)                       # GPIO DIR0
    op(0x2100 | 15); store(1, 3, 8)           # DIR2
    load(4, 0x40044060)                       # IOCON PIO1_9: pull-down
    op(0x2100 | 0x88); store(1, 4, 36)
    load(4, 0x20000000); load(6, 0x20004000); load(7, 0x10000000)
    op(0x2500)                                # movs r5, #0
    loop = len(image)
    read(1, 7); store(1, 4, 4); store(1, 6, 8)    # the handler's count to SRAM1, USB SRAM
    load(2, 0xA0002104); read(1, 2)               # PIN1
    op(0x1800 | 1 << 6 | 5 << 3 | 5); store(5, 7, 4)
    load(2, 0xA0002308); op(0x2100 | 5); store(1, 2)   # NOT2
    op(0xE000 | ((loop - (len(image) + 4)) // 2) & 0x7FF)
    handler = len(image)
    load(0, 0x40014000); op(0x2102); store(1, 0)  # IR = MR1INT
    load(0, 0x10000000); read(1, 0); op(0x3101); store(1, 0)
    op(0x4770)                                    # bx lr
    if len(image) & 2:
        image.extend(b"\0\0")
    for at, register, value in literals:
        offset = (len(image) - ((at + 4) & ~3)) // 4
        struct.pack_into("<H", image, at, 0x4800 | register << 8 | offset)
        image.extend(struct.pack("<I", value))
    struct.pack_into("<II", image, 0, 0x10008000, reset | 1)
    struct.pack_into("<I", image, 4 * (16 + 18), handler | 1)
    return bytes(image), code


def pokitto_board(recompiler: pathlib.Path, root: pathlib.Path) -> None:
    """The recompiled host on the common board, generated from a runtime tree
    without the gm0 sources: nothing of them may be needed or produced."""
    targets = pathlib.Path(__file__).resolve().parents[1] / "targets"
    bare = root / "bare"
    for name in ("meta", "common", "m0plus", "consoles/pc"):
        shutil.copytree(targets / name, bare / name, ignore=shutil.ignore_patterns("gm0"))
    firmware = root / "board.bin"
    image, code = peripheral_firmware()
    firmware.write_bytes(image)
    coverage = root / "board.cov"
    coverage.write_text("".join(["# deepeel pokitto coverage v1: bank offset flags hits @address ~context\n"] +
                                [f"00 {off:04x} 21 1 @{off:08x} ~0\n" for off in code]))
    project = root / "board_pc"
    run(recompiler, firmware, "--system", "pokitto", "--target", "pc", "--meta-dir", bare / "meta",
        "--coverage", coverage, "-o", project)
    for path in project.rglob("*"):
        assert "gm0" not in path.name.lower(), path
        if path.is_file() and path.suffix not in (".bin",):
            assert "gm0" not in path.read_text(errors="replace").lower(), path
    run("cmake", "-G", "Ninja", "-S", project, "-B", project / "build")
    run("ninja", "-C", project / "build")
    # a loader .pop: tagged records before the image, stripped at conversion
    pop = root / "board.pop"
    pop.write_bytes(b"".join(tag.to_bytes(4, "little") + len(body).to_bytes(4, "little") + body
                             for tag, body in ((1, b"picture" * 40), (2, b"name\0"))) + image)
    packed = root / "board_pop"
    run(recompiler, pop, "--system", "pokitto", "--target", "pc", "--meta-dir", bare / "meta",
        "--coverage", coverage, "-o", packed)
    assert (packed / "firmware.bin").read_bytes() == image
    pad = root / "pad.txt"
    pad.write_text("0 0\n2 10\n4 0\n")           # A from frame 2 to 4
    exe = project / "build" / "m0_native_pc"

    def state(*args: object) -> tuple[str, int]:
        line = run(exe, "--steps", 600000, *args)
        assert "fault=0 bus_fault=0" in line, line
        assert int(re.search(r"frames=(\d+)", line).group(1)) >= 5, line
        return (re.search(r"run_hash=([0-9a-f]+)", line).group(1),
                int(re.search(r"native=(\d+)", line).group(1)))

    for extra in ((), ("--input", pad)):
        native, interpreted = state(*extra), state("--interp", *extra)
        assert native[0] == interpreted[0], (native, interpreted)
        assert native[1] > 400000 and interpreted[1] == 0, (native, interpreted)
    assert state()[0] != state("--input", pad)[0], "the pad did not reach the firmware"


def meta_ram_copy(recompiler: pathlib.Path, root: pathlib.Path) -> None:
    """A function copied to RAM then called: translated at its RAM address."""
    data = bytearray(0x2C)
    struct.pack_into("<II", data, 0, 0x20008000, 0x4009)
    # ldr r0/r1; ldmia; stmia; ldr r4; loop: movs r0; blx r4; adds r5; b loop; nop; movs r0,#7; bx lr
    ops = (0x4805, 0x4906, 0xC804, 0xC104, 0x4C05, 0x2000, 0x47A0, 0x182D, 0xE7FB, 0xBF00, 0x2007, 0x4770)
    struct.pack_into("<" + "H" * len(ops), data, 8, *ops)
    struct.pack_into("<III", data, 0x20, 0x401C, 0x20000100, 0x20000101)
    firmware = root / "copy.bin"
    firmware.write_bytes(data)
    rows = ["# deepeel m0plus coverage v1: bank offset flags hits @address ~context"]
    rows += [f"00 {off:04x} 21 1 @{0x4000 + off:08x} ~0" for off in range(8, 8 + 2 * len(ops), 2)]
    rows += ["#ram 20000100 001c", "#ram 20000102 001e"]
    coverage = root / "copy.cov"
    coverage.write_text("\n".join(rows) + "\n")
    project = root / "copy_pc"
    run(recompiler, firmware, "--system", "meta", "--target", "pc", "--coverage", coverage, "-o", project)
    assert (project / "src" / "m0_native_page_20000000.c").is_file()
    run("cmake", "-G", "Ninja", "-S", project, "-B", project / "build")
    run("ninja", "-C", project / "build", "m0_headless")
    exe = project / "build" / "m0_headless"
    native, interp = run(exe, "--frames", 2), run(exe, "--frames", 2, "--interp")
    assert "fault=0" in native, native
    assert re.sub(r"idle_skipped=\d+ ", "", native) == re.sub(r"idle_skipped=\d+ ", "", interp), (native, interp)


def main(recompiler: pathlib.Path) -> None:
    with tempfile.TemporaryDirectory(prefix="m0boy_m0plus_") as temporary:
        root = pathlib.Path(temporary)
        meta_ram_copy(recompiler, root)
        for board, flash, ram in (("meta", 0x4000, 0x20000000),
                                  ("pokitto", 0, 0x10000000)):
            firmware = root / f"{board}.bin"
            data = bytearray(80)
            struct.pack_into("<II", data, 0, ram + 0x8000, flash + 9)
            ops = (0x2005, 0x2103, 0x1842, 0x3A01, 0xAC00, 0x6022,
                   0x6825, 0x2D07, 0xD100, 0xBF00,
                   0x0040, 0x0849, 0x108A, 0x4008, 0x4048, 0x4308,
                   0x4680, 0x4646, 0xB403, 0xBC0C, 0xB084, 0xA800,
                   0x2100, 0x5041, 0x5842, 0xB004, 0xF3EF, 0x8110,
                   0xF381, 0x8810, 0xF000, 0xF800, 0xE7FE, 0x469F)  # also compile MOV pc, r3
            struct.pack_into("<" + "H" * len(ops), data, 8, *ops)
            firmware.write_bytes(data)
            coverage = root / f"{board}.cov"
            # deepeel's coverage names every instruction head (kStart, flag 32);
            # m0recomp walks nothing by itself and compiles exactly these heads.
            rows = ["# deepeel m0plus coverage v1: bank offset flags hits @address ~context"]
            for i in range(len(ops)):
                off = 8 + 2 * i
                rows.append(f"00 {off:04x} 21 1 @{flash + off:08x} ~0")
            coverage.write_text("\n".join(rows) + "\n")
            project = root / f"{board}_pc"
            run(recompiler, firmware, "--system", board, "--target", "pc",
                "--coverage", coverage, "-o", project)
            status = (project / "native-status.txt").read_text()
            count = int(re.search(r"compiled_flash_entries=(\d+)", status).group(1))
            assert count >= 14, status
            run("cmake", "-G", "Ninja", "-S", project, "-B", project / "build")
            run("ninja", "-C", project / "build")
            if board == "meta":
                # No emulator: the translated entries, the CPU and the SAMD21
                # board.  The interpreter-only run must give the same line.
                assert not (project / "src" / "gm0.c").exists()
                exe = project / "build" / "m0_headless"
                native = run(exe, "--frames", 3)
                interp = run(exe, "--frames", 3, "--interp")
                assert "fault=0" in native, native
                assert re.sub(r"idle_skipped=\d+ ", "", native) == re.sub(r"idle_skipped=\d+ ", "", interp), (native, interp)
                window = project / "build" / "m0_firmware_pc"
                if window.is_file():  # SDL2: the common m0boy window, same hashes
                    env = os.environ.copy()
                    env.update(SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy")
                    shown = subprocess.check_output([str(window), "--frames", "3", "--window"],
                                                    env=env, text=True)
                    assert re.findall(r"\w+_hash=\w+", shown) == re.findall(r"\w+_hash=\w+", native), (shown, native)
                # the standard profile: coverage a regeneration reads back
                run(exe, "--frames", 3, "--random", 1, "--profile", project / "p")
                assert (project / "p.cov").read_text().strip(), "empty coverage"
                assert (project / "p.mmio").exists() and (project / "p.hot").exists()
                run(recompiler, firmware, "--system", board, "--target", "pc",
                    "--coverage", project / "p.cov", "-o", project)
                continue
            exe = project / "build" / "m0_native_pc"
            native = run(exe, "--steps", 40)
            interp = run(exe, "--interp", "--steps", 40)
            assert "fault=0 bus_fault=0" in native, native
            assert re.search(r"native=(\d+)", native).group(1) != "0", native
            assert re.search(r"run_hash=([0-9a-f]+)", native).group(1) == re.search(
                r"run_hash=([0-9a-f]+)", interp).group(1), (native, interp)
            assert "native=0" in interp, interp
            assert int(re.search(r"board_native_entries=(\d+)", status).group(1)) > 0
            # Exercise the translated instructions in the actual board model,
            # including its scheduler and peripheral state, against its own
            # interpreter. The headless build prints CPU and screen hashes.
            run("ninja", "-C", project / "build", "m0_board_test")
            board_test = project / "build" / "m0_board_test"
            card = root / f"{board}_card"
            card.mkdir()
            def board_run(interpreted: bool) -> tuple[str, str]:
                env = os.environ.copy()
                if interpreted:
                    env["M0_INTERP"] = "1"
                else:
                    env.pop("M0_INTERP", None)
                result = subprocess.run([str(board_test), str(firmware), str(card), "2"],
                                        env=env, text=True, capture_output=True, check=True)
                final = re.search(r"FINAL (\d+ [0-9a-f]+)", result.stderr)
                screen = re.search(r"ECRAN ([0-9a-f]+ nz=\d+)", result.stderr)
                assert final and screen, result.stderr
                return final.group(1), screen.group(1)
            assert board_run(False) == board_run(True)
            # The graphical executable contains the original firmware and can
            # boot without the separate .bin, including with an explicit card.
            (project / "firmware.bin").unlink()
            env = os.environ.copy()
            env.update(SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy")
            result = subprocess.run([str(project / "build" / "m0_gm0_viewer"),
                                     "--target", board, str(card), "--frames", "2"],
                                    env=env, text=True, capture_output=True, check=True)
            assert "firmware.bin" in result.stdout + result.stderr, result.stdout + result.stderr
            # the common window: same hashes as the headless program
            window = project / "build" / "m0_firmware_pc"
            shown = subprocess.check_output([str(window), "--frames", "2", "--window"], env=env, text=True)
            hidden = run(exe, "--frames", 2)
            assert re.findall(r"\w+_hash=\w+", shown) == re.findall(r"\w+_hash=\w+", hidden), (shown, hidden)
        pokitto_board(recompiler, root)


if __name__ == "__main__":
    main(pathlib.Path(sys.argv[1]))
