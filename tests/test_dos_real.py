#!/usr/bin/env python3
"""Real-mode DOS (MZ and COM) translated code against the interpreter.

A synthetic program covers 16-bit stack and calls, string moves, LOOP, code
that rewrites its own immediate, the INT 21h memory and vector calls and, for
MZ, a relocation and a separate stack segment.  Its coverage comes from the
interpreter run; the translated host must then end every step budget with the
same registers, image hash and RAM.  No game data is used.
"""
from __future__ import annotations
import os
import re
import shutil
import struct
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_dos_random import ENV, run, summary  # noqa: E402


def program(org: int, mz: bool):
    code = bytearray()

    def emit(text: str):
        code.extend(bytes.fromhex(text))

    def word(value: int):
        code.extend(struct.pack("<H", value & 0xFFFF))

    emit("bb0010 b44a cd21")                     # shrink the program block
    emit("8cc8 8ed8")                            # ds = cs
    reloc = None
    if mz:
        emit("b8")
        reloc = len(code)
        word(0)
        emit("a30a06")
    emit("b448 bb1000 cd21 a30006")              # allocate 16 paragraphs
    emit("8ec0 bf0000 b83412 ab")                # write through the new block
    emit("8cc8 8ec0")                            # es = cs
    emit("b9e803 31c0 bf0008 fc")
    top = len(code)
    emit("01c8 50 e8")
    call = len(code)
    word(0)
    emit("58 ab")
    emit("e2")
    code.append((top - len(code) - 1) & 0xFF)
    emit("be0008 bf0018 b9f401 f3a5 1e 07 b90500")
    again = len(code)
    emit("c606")
    patch = len(code)
    word(0)
    emit("07 b001")
    immediate = len(code) - 1
    emit("00060206 e2")
    code.append((again - len(code) - 1) & 0xFF)
    emit("b86025 ba3412 cd21 b86035 cd21 891e0406 8cc0 a30606")
    emit("b8004c cd21")
    sub = len(code)
    emit("89e5 8b5e02 011e0806 4b 7501 43 c3")
    struct.pack_into("<h", code, call, sub - (call + 2))
    struct.pack_into("<H", code, patch, org + immediate)
    return bytes(code), reloc


def build_mz():
    code, reloc = program(0, True)
    header = 32
    total = header + len(code)
    fields = [0x5A4D, total % 512, (total + 511) // 512, 1, header // 16,
              0x500, 0xFFFF, 0x400, 0x400, 0, 0, 0, 28, 0]
    image = struct.pack("<14H", *fields) + struct.pack("<HH", reloc, 0)
    return image.ljust(header, b"\0") + code


def build(cli, project, exe, *extra):
    out = run(cli, exe, "--system", "dos", "--target", "desktop", "--output-prefix", "real",
              "-o", project, *extra)
    directory = project.parent / (project.name + "_build")
    run("cmake", "-G", "Ninja", "-S", project / "host", "-B", directory,
        "-DCMAKE_BUILD_TYPE=Release", "-DM0BOY_LTO=OFF")
    run("cmake", "--build", directory, "--parallel", "1")
    return out, directory / "real_host"


def main():
    cli = Path(sys.argv[1])
    work = Path(tempfile.mkdtemp(prefix="dos_real_"))
    try:
        for name, data in (("REAL.COM", program(0x100, False)[0]), ("REAL.EXE", build_mz())):
            root = work / name.replace(".", "_")
            root.mkdir()
            exe = root / name
            exe.write_bytes(data)
            _, plain = build(cli, root / "plain", exe)
            cov = root / "real.cov"
            full = summary(run(plain, "--steps", 100000, env=dict(ENV, M0_COVERAGE=str(cov))))
            assert full[3] != "0" and int(full[0]) > 5000, full   # halted by INT 21h/4C
            out, native = build(cli, root / "native", exe, "--coverage", cov)
            m = re.search(r"instructions:\s+(\d+) translated", out)
            assert m and int(m.group(1)) > 40, out
            for steps in (1, 3, 9, 31, 137, 1000, 6001, 9007, 100000):
                ram_n, ram_i = root / f"n{steps}.ram", root / f"i{steps}.ram"
                out_n = run(native, "--steps", steps, "--ram-dump", ram_n)
                out_i = run(native, "--steps", steps, "--interp", "--ram-dump", ram_i)
                if summary(out_n) != summary(out_i):
                    raise AssertionError(f"{name} steps {steps}: native != interp\n{out_n}\n{out_i}")
                assert ram_n.read_bytes() == ram_i.read_bytes(), f"{name} steps {steps}: RAM differs"
            # the translated regions really run: the interpreter keeps few heads
            left = root / "left.cov"
            run(native, "--steps", 100000, env=dict(ENV, M0_COVERAGE=str(left)))
            heads, rest = len(cov.read_text().splitlines()) - 1, len(left.read_text().splitlines()) - 1
            assert rest * 3 < heads, (name, rest, heads)
            ram = (root / "i100000.ram").read_bytes()
            base = 0x10100 if name.endswith("EXE") else 0x10000
            assert ram[base + 0x604:base + 0x606] == b"\x34\x12", "vector read back"
            assert ram[base + 0x602] == 35, ram[base + 0x602]     # five patched additions of 7
            print(f"{name}: ok ({m.group(1)} translated, {full[0]} steps, {rest}/{heads} heads interpreted)")
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("dos real: ok")


if __name__ == "__main__":
    main()
