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


sys.path.insert(0, str(Path(__file__).resolve().parent))
from dos_fixture import Asm, build_le  # noqa: E402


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
    emit("8cc8 8ec0")                            # es = cs
    emit("b448 bb0800 cd21 a32006 8ec0 b449 cd21")   # allocate, free
    emit("b448 bb0400 cd21 a32206")               # the freed segment comes back
    emit("8cc8 8ec0")
    emit("b41a ba4006 cd21 b42f cd21 891e2406 8cc8 8ec0")
    name = len(code) + 1
    emit("be0000 bf6006 b80129 cd21 a22606 89362806")   # parse the FCB
    path = len(code) + 1
    emit("ba0000 b80043 cd21 890e2a06")           # attributes of a prefixed path
    emit("b8003d cd21 a32c06 89c3 b90200 ba3006 b43f cd21")  # open, read "MZ"/first bytes
    emit("b80044 cd21 89162e06 b43e cd21")
    emit("b8004c cd21")
    sub = len(code)
    emit("89e5 8b5e02 011e0806 4b 7501 43 c3")
    struct.pack_into("<h", code, call, sub - (call + 2))
    struct.pack_into("<H", code, patch, org + immediate)
    text = b"c:\\.\\REAL." + (b"EXE" if mz else b"COM") + b"\0"
    at = len(code)
    code += text
    struct.pack_into("<H", code, path, org + at)
    struct.pack_into("<H", code, name, org + at)
    return bytes(code), reloc


def build_mz():
    code, reloc = program(0, True)
    header = 32
    total = header + len(code)
    fields = [0x5A4D, total % 512, (total + 511) // 512, 1, header // 16,
              0x500, 0xFFFF, 0x400, 0x400, 0, 0, 0, 28, 0]
    image = struct.pack("<14H", *fields) + struct.pack("<HH", reloc, 0)
    return image.ljust(header, b"\0") + code


def timer_program():
    """A COM that hooks INT 1Ch through INT 21h and INT 08h in the IVT, chaining to the BIOS handler."""
    code, org = bytearray(), 0x100

    def emit(hexa):
        code.extend(bytes.fromhex(hexa))

    emit("b030 e643 b000 e640 b010 e640")         # PIT channel 0: reload 1000h
    emit("ba0000 b81c25 cd21")                    # INT 21h: INT 1Ch = tick
    tick_ref = len(code) - 7
    emit("31c0 8ec0 26a12000 a30006 26a12200 a30206")  # old INT 08h
    emit("26c70620000000 268c0e2200")             # INT 08h = irq
    irq_ref = len(code) - 7
    emit("fb")
    wait = len(code)
    emit("833e0406 05")
    emit("72 %02x" % ((wait - len(code) - 2) & 255))
    emit("b8004c cd21")
    tick = len(code)
    emit("2eff060406 cf")
    irq = len(code)
    emit("2eff060606 2eff2e0006")                 # count, then jmp far to the old handler
    struct.pack_into("<H", code, tick_ref, org + tick)
    struct.pack_into("<H", code, irq_ref, org + irq)
    return bytes(code)


def timer(cli, work):
    root = work / "timer"
    root.mkdir()
    exe = root / "TIMER.COM"
    exe.write_bytes(timer_program())
    os.chdir(root)
    _, plain = build(cli, root / "plain", exe)
    cov = root / "timer.cov"
    full = summary(run(plain, "--steps", 2000000, env=dict(ENV, M0_COVERAGE=str(cov))))
    assert full[3] != "0" and 300000 < int(full[0]) < 2000000, full   # five ticks, then INT 21h/4C
    _, native = build(cli, root / "native", exe, "--coverage", cov)
    for steps in (1000, 63000, 64000, 200003, 2000000):
        ram_n, ram_i = root / f"n{steps}.ram", root / f"i{steps}.ram"
        out_n = run(native, "--steps", steps, "--ram-dump", ram_n)
        out_i = run(native, "--steps", steps, "--interp", "--ram-dump", ram_i)
        assert summary(out_n) == summary(out_i), f"timer steps {steps}: native != interp\n{out_n}\n{out_i}"
        assert ram_n.read_bytes() == ram_i.read_bytes(), f"timer steps {steps}: RAM differs"
    ram = (root / "i2000000.ram").read_bytes()
    ticks, irqs = struct.unpack_from("<2H", ram, 0x10604)
    assert ticks == 5 and irqs == 5, (ticks, irqs)


def packed_program():
    """A COM whose payload is ciphered in the file and unpacked 64 KiB higher, like a packed program."""
    payload = bytes.fromhex("b9d007 31db"            # cx = 2000, bx = 0
                            "01cb 2eff068000 e2f7"   # add bx,cx ; inc word cs:[80h] ; loop
                            "2e891e8200 b8004c cd21")
    stub = bytearray.fromhex("8cc8 050010 8ec0 be0000 31ff b9 0000 fc"
                             "ac 345a aa e2fa"       # unpack
                             "06 31c0 50 cb")        # retf to the copy
    struct.pack_into("<H", stub, 8, 0x100 + len(stub))
    struct.pack_into("<H", stub, 13, len(payload))
    return bytes(stub) + bytes(b ^ 0x5a for b in payload)


def packed(cli, work):
    root = work / "packed"
    root.mkdir()
    exe = root / "PACKED.COM"
    exe.write_bytes(packed_program())
    os.chdir(root)
    _, plain = build(cli, root / "plain", exe)
    cov, ramcode = root / "packed.cov", root / "packed.ram"
    run(plain, "--steps", 100000, env=dict(ENV, M0_COVERAGE=str(cov), M0_RAMCODE=str(ramcode)))
    assert len(ramcode.read_text().splitlines()) == 9, ramcode.read_text()   # the payload's 8 heads
    _, native = build(cli, root / "native", exe, "--coverage", cov, "--coverage", ramcode)
    for steps in (1, 7, 100, 1001, 100000):
        ram_n, ram_i = root / f"n{steps}.bin", root / f"i{steps}.bin"
        out_n = run(native, "--steps", steps, "--ram-dump", ram_n)
        out_i = run(native, "--steps", steps, "--interp", "--ram-dump", ram_i)
        assert summary(out_n) == summary(out_i), f"packed steps {steps}: native != interp\n{out_n}\n{out_i}"
        assert ram_n.read_bytes() == ram_i.read_bytes(), f"packed steps {steps}: RAM differs"
    assert struct.unpack_from("<2H", (root / "i100000.bin").read_bytes(), 0x20080) == (2000, 2001000 & 0xffff)
    left = root / "left.ram"
    run(native, "--steps", 100000, env=dict(ENV, M0_RAMCODE=str(left)))
    assert len(left.read_text().splitlines()) <= 3, left.read_text()   # the translated payload runs


def rep_program():
    """Long REP MOVSW under a fast IRQ0: the interrupt cuts the string move, which resumes where it stopped."""
    code, org = bytearray(), 0x100

    def emit(hexa):
        code.extend(bytes.fromhex(hexa))

    emit("b034 e643 b040 e640 b000 e640")         # PIT channel 0: reload 40h
    emit("ba0000 b81c25 cd21")                    # INT 21h: INT 1Ch = tick
    tick_ref = len(code) - 7
    emit("8cc8 050010 8ed8 8ec0 fb fc bd0600")    # ds = es = cs + 1000h, six laps
    emit("2e833e040600 74f8")                     # the new period starts with the first tick
    lap = len(code)
    emit("31f6 bf0040 b90018 f3a5")               # rep movsw, 1800h words
    emit("4d")
    emit("75 %02x" % ((lap - len(code) - 2) & 255))
    emit("b8004c cd21")
    tick = len(code)
    emit("2eff060406 2e890e0606 2e010e0806 cf")   # count; CX where the move was cut, and their sum
    struct.pack_into("<H", code, tick_ref, org + tick)
    return bytes(code)


def wrap_program(straddle: bool):
    """An MZ whose code runs off the end of its 64 KiB segment, between two instructions or inside one."""
    image = bytearray(0x10000)
    back = 1 if straddle else 0   # where execution continues at the start of the segment
    tail = bytes.fromhex("b80100 40434343 ba3412" if straddle else "b80100 4043434343")
    start = 0x10000 - len(tail) + back
    for i, byte in enumerate(tail):
        image[(start + i) & 0xffff] = byte
    at = back
    rest = bytearray.fromhex("01d1 4f 7403 e90000 b8004c cd21")   # add cx,dx ; dec di ; jz ; jmp near
    struct.pack_into("<H", rest, 6, (start - (at + 8)) & 0xffff)
    image[at:at + len(rest)] = rest
    entry = bytearray.fromhex("bf0500 31c9 e90000")
    struct.pack_into("<H", entry, 6, (start - (0x40 + 8)) & 0xffff)
    image[0x40:0x40 + len(entry)] = entry
    total = 0x20 + len(image)
    header = struct.pack("<2s13H", b"MZ", total % 512, (total + 511) // 512, 0, 2, 0x20, 0xffff, 0x1000, 0x100,
                         0, 0x40, 0, 0x1c, 0)
    return header.ljust(0x20, b"\0") + bytes(image)


def edges(cli, work):
    for name, data, least in (("REP.COM", rep_program(), 10), ("WRAP.EXE", wrap_program(False), 8),
                              ("STRAD.EXE", wrap_program(True), 7)):
        root = work / name.replace(".", "_")
        root.mkdir()
        exe = root / name
        exe.write_bytes(data)
        os.chdir(root)
        _, plain = build(cli, root / "plain", exe)
        cov = root / "edge.cov"
        full = summary(run(plain, "--steps", 2000000, env=dict(ENV, M0_COVERAGE=str(cov))))
        assert full[3] != "0" and int(full[0]) < 2000000, (name, full)
        out, native = build(cli, root / "native", exe, "--coverage", cov)
        m = re.search(r"instructions:\s+(\d+) translated", out)
        assert m and int(m.group(1)) >= least, (name, out)
        for steps in (1, 3, 5, 9, 12, 31, 137, 1001, 6007, 20011, 2000000):
            ram_n, ram_i = root / f"n{steps}.ram", root / f"i{steps}.ram"
            out_n = run(native, "--steps", steps, "--ram-dump", ram_n)
            out_i = run(native, "--steps", steps, "--interp", "--ram-dump", ram_i)
            assert summary(out_n) == summary(out_i), f"{name} steps {steps}: native != interp\n{out_n}\n{out_i}"
            assert ram_n.read_bytes() == ram_i.read_bytes(), f"{name} steps {steps}: RAM differs"
        if name == "REP.COM":
            ticks, cut = struct.unpack_from("<2H", (root / "i2000000.ram").read_bytes(), 0x10604)
            assert ticks > 3 and 0 < cut < 0x1800, (ticks, cut)   # an interrupt landed inside the move
        print(f"{name}: ok ({m.group(1)} translated, {full[0]} steps)")


def memext_program():
    """A COM that detects EMS and XMS, pages expanded memory through the frame and moves blocks to extended
    memory and back; the results lie at 600h."""
    code = bytearray()

    def emit(hexa):
        code.extend(bytes.fromhex(hexa))

    emit("b86735 cd21 26a10a00 a30006")            # INT 67h vector segment:000A
    emit("b441 cd67 891e0206")                     # page frame
    emit("b443 bb0200 cd67 89160406")              # two pages
    emit("b80044 31db cd67 8e060206 26c70600001111")
    emit("b80044 bb0100 cd67 26c70600002222")
    emit("b80044 31db cd67 26a10000 a30606")       # page 0 is back
    emit("b80144 bb0100 cd67 26a10040 a30806")     # page 1 in the second window
    emit("b445 cd67 88260a06")
    emit("b80043 cd2f a20b06 b81043 cd2f 891e1006 8c061206")
    emit("b409 ba4000 ff1e1006 a31406 89161606")   # 64 KiB of extended memory
    emit("c70640060010 c70642060000 c70644060000 c70646060001 8c1e4806")
    emit("89164a06 c7064c060002 c7064e060000 b40b be4006 ff1e1006 a31806")
    emit("8b161606 89164406 c70646060002 c70648060000")
    emit("c7064a060000 c7064c060020 8c1e4e06 b40b be4006 ff1e1006 a31a06")
    emit("b408 ff1e1006 89161c06")
    emit("8b161606 b40a ff1e1006 a31e06 b8004c cd21")
    return bytes(code)


def memext(cli, work):
    root = work / "memext"
    root.mkdir()
    exe = root / "MEM.COM"
    exe.write_bytes(memext_program())
    os.chdir(root)
    _, plain = build(cli, root / "plain", exe)
    cov = root / "mem.cov"
    full = summary(run(plain, "--steps", 100000, env=dict(ENV, M0_COVERAGE=str(cov))))
    assert full[3] != "0" and int(full[0]) < 100000, full
    out, native = build(cli, root / "native", exe, "--coverage", cov)
    assert int(re.search(r"instructions:\s+(\d+) translated", out).group(1)) > 40, out
    for steps in (3, 9, 31, 47, 61, 100000):
        ram_n, ram_i = root / f"n{steps}.ram", root / f"i{steps}.ram"
        out_n = run(native, "--steps", steps, "--ram-dump", ram_n)
        out_i = run(native, "--steps", steps, "--interp", "--ram-dump", ram_i)
        assert summary(out_n) == summary(out_i), (steps, out_n, out_i)
        assert ram_n.read_bytes() == ram_i.read_bytes(), f"memext steps {steps}: RAM differs"
    ram = (root / "i100000.ram").read_bytes()
    word = lambda at: struct.unpack_from("<H", ram, 0x10000 + at)[0]
    got = [word(at) for at in (0x600, 0x602, 0x606, 0x608, 0x614, 0x618, 0x61a, 0x61c, 0x61e)]
    assert got == [0x4D45, 0xE000, 0x1111, 0x2222, 1, 1, 1, 960, 1], got      # 1 MiB of XMS less 64 KiB
    assert ram[0x10000 + 0x60a] == 0 and ram[0x10000 + 0x60b] == 0x80
    size = len(memext_program())
    assert ram[0x12000:0x12000 + size] == memext_program(), "moved to extended memory and back"
    print("MEM.COM: ok")


def le_timer_program():
    """A protected-mode (LE) program that hooks INT 08h, sets the PIT, waits for five ticks, chains every
    other one to the old handler, then restores the vector; the count lies at 20000h."""
    a = Asm(0x10000)
    count, old = 0x20000, 0x20004                   # the old vector: offset, then selector
    a.e(0xB8, a.u32(0x3508), 0xCD, 0x21)            # ES:EBX = old INT 08h
    a.e(0x89, 0x1D, a.u32(old))
    a.e(0x8C, 0x05, a.u32(old + 4))
    a.e(0x1E)                                       # push ds
    a.e(0x0E)                                       # push cs
    a.e(0x1F)                                       # pop ds
    a.abs_imm = len(a.b) + 1
    a.e(0xBA, a.u32(0))                             # mov edx,handler (patched below)
    a.e(0xB8, a.u32(0x2508), 0xCD, 0x21)
    a.e(0x1F)                                       # pop ds
    a.e(0xB0, 0x36, 0xE6, 0x43)
    a.e(0xB0, 0x00, 0xE6, 0x40)
    a.e(0xB0, 0x08, 0xE6, 0x40)                     # reload 0800h
    a.e(0xFB)
    a.label("wait")
    a.e(0x80, 0x3D, a.u32(count), 0x05)
    a.rel8(0x72, "wait")
    a.e(0xFA)
    a.e(0x1E)
    a.e(0x8B, 0x15, a.u32(old))                     # mov edx,[old]
    a.e(0x8E, 0x1D, a.u32(old + 4))                 # mov ds,[old+4]
    a.e(0xB8, a.u32(0x2508), 0xCD, 0x21)
    a.e(0x1F)
    a.e(0xB8, a.u32(0x4C00), 0xCD, 0x21)
    handler = a.here()
    a.e(0x50)
    a.e(0xFF, 0x05, a.u32(count))
    a.e(0xF6, 0x05, a.u32(count), 0x01)
    a.rel8(0x75, "chain")
    a.e(0xB0, 0x20, 0xE6, 0x20)
    a.e(0x58)
    a.e(0xCF)
    a.label("chain")
    a.e(0x58)
    a.e(0xFF, 0x2D, a.u32(old))                     # jmp far [old]
    code = bytearray(a.resolve())
    code[a.abs_imm:a.abs_imm + 4] = struct.pack("<I", handler)
    return build_le(bytes(code)), sorted(set(0x300 + at - 0x10000 for at in a.starts))


def le_timer(cli, work):
    root = work / "letimer"
    root.mkdir()
    exe = root / "TICK.EXE"
    exe.write_bytes(le_timer_program()[0])
    os.chdir(root)
    _, plain = build(cli, root / "plain", exe)
    cov = root / "tick.cov"
    # the first expiry keeps the BIOS period (about 1,009,000 instructions); then one every 31,500
    full = summary(run(plain, "--steps", 2000000, env=dict(ENV, M0_COVERAGE=str(cov))))
    assert full[3] != "0" and 1100000 < int(full[0]) < 2000000, full
    out, native = build(cli, root / "native", exe, "--coverage", cov)
    assert int(re.search(r"instructions:\s+(\d+) translated", out).group(1)) > 25, out
    for steps in (1000, 1009000, 1010000, 1041000, 1100000, 2000000):
        ram_n, ram_i = root / f"n{steps}.ram", root / f"i{steps}.ram"
        out_n = run(native, "--steps", steps, "--ram-dump", ram_n)
        out_i = run(native, "--steps", steps, "--interp", "--ram-dump", ram_i)
        assert summary(out_n) == summary(out_i), (steps, out_n, out_i)
        assert ram_n.read_bytes() == ram_i.read_bytes(), f"le timer steps {steps}: RAM differs"
    assert (root / "i2000000.ram").read_bytes()[0x20000] == 5
    print("TICK.EXE: ok")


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
        packed(cli, work)
        timer(cli, work)
        edges(cli, work)
        memext(cli, work)
        le_timer(cli, work)
        for name, data in (("REAL.COM", program(0x100, False)[0]), ("REAL.EXE", build_mz())):
            root = work / name.replace(".", "_")
            root.mkdir()
            exe = root / name
            exe.write_bytes(data)
            os.chdir(root)   # the generated host opens assets next to the program name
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
            word = lambda at: struct.unpack_from("<H", ram, base + at)[0]
            assert word(0x620) == word(0x622) and word(0x624) == 0x640, "arena, DTA"
            assert (word(0x62a), word(0x62c), word(0x62e)) == (0x20, 5, 2), ("file calls", word(0x620), word(0x624), word(0x626), word(0x628), word(0x62a), word(0x62c), word(0x62e))
            assert ram[base + 0x630:base + 0x632] == exe.read_bytes()[:2], "file read"
            assert ram[base + 0x602] == 35, ram[base + 0x602]     # five patched additions of 7
            print(f"{name}: ok ({m.group(1)} translated, {full[0]} steps, {rest}/{heads} heads interpreted)")
    finally:
        os.chdir("/")
        shutil.rmtree(work, ignore_errors=True)
    print("dos real: ok")


if __name__ == "__main__":
    main()
