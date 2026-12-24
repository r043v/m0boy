#!/usr/bin/env python3
"""A disc nobody has run: m0recomp without any profile must still recompile the first program of the disc, every
function its code and its pointers reach, and no data.  The disc is made here."""
import pathlib, re, shutil, struct, subprocess, sys, tempfile

SECTOR = 2048
LOAD = 0x06004000


def record(name, lba, size, directory):
    both = lambda v: struct.pack("<I", v) + struct.pack(">I", v)
    body = bytes([0]) + both(lba) + both(size) + bytes(7) + bytes([2 if directory else 0, 0, 0]) + b"\1\0\0\1" + bytes([len(name)]) + name
    body += bytes((len(body) + 1) % 2)
    return bytes([len(body) + 1]) + body


def program():
    words = [0xd002, 0x400b, 0x0009, 0xaffe, 0x0009, 0x0009,         # MOV.L called,R0 ; JSR @R0 ; BRA itself
             (LOAD + 0x20) >> 16, (LOAD + 0x20) & 0xffff]            # called
    words += [0xffff] * (0x10 - len(words))                          # not instructions
    words += [0x2fe6, 0x4f22, 0xe001, 0x7001, 0x4f26, 0x000b, 0x6ef6]
    return struct.pack(">%dH" % len(words), *words)


def disc():
    code = program()
    header = bytearray(SECTOR)
    header[:16] = b"SEGA SEGASATURN "
    struct.pack_into(">I", header, 0xe0, 0x1000)
    struct.pack_into(">I", header, 0xf0, LOAD)
    volume = bytearray(SECTOR)
    volume[:7] = b"\1CD001\1"
    root = record(b"\0", 18, SECTOR, True)
    volume[156:156 + len(root)] = root
    names = root + record(b"\1", 18, SECTOR, True) + record(b"0.BIN;1", 19, len(code), False)
    sectors = [bytes(header)] + [bytes(SECTOR)] * 15 + [bytes(volume), bytes(SECTOR), names.ljust(SECTOR, b"\0"), code.ljust(SECTOR, b"\0")]
    return b"".join(sectors)


def main():
    with tempfile.TemporaryDirectory() as folder:
        folder = pathlib.Path(folder)
        image, out = folder / "unseen.iso", folder / "out"
        image.write_bytes(disc())
        done = subprocess.run([sys.argv[1], image, "--system", "saturn", "--target", "pc", "-o", out], capture_output=True, text=True)
        assert not done.returncode, done.stderr
        found = re.search(r"Port code: (\d+) regions, (\d+) instructions", done.stdout)
        assert found, "nothing was recompiled:\n" + done.stdout
        assert int(found[2]) == 12, done.stdout      # five, then seven: neither the constant nor the words after it
        table = (out / "port/port_table.c").read_text().lower()
        assert "0x%x" % LOAD in table and "0x%x" % (LOAD + 0x20) in table
        manifest = (out / "m0boy.build").read_text()
        assert "SATURN_PORT=1" in manifest
        # both builds find every file they name (a dry run: nothing is compiled)
        shaders = re.findall(r"^spirv (\S+) (\S+)", manifest, re.M)
        assert shaders and all((out / file).exists() for file, _ in shaders), shaders
        assert {name for _, name in shaders} == {"saturn_%s_spirv" % line.split()[0]
                                                 for line in (out / "video/shaders.txt").read_text().splitlines()}
        if shutil.which("cmake") and shutil.which("ninja"):
            for command in (["cmake", "-S", out, "-B", out / "b", "-G", "Ninja"], ["ninja", "-n", "-C", out / "b", "saturn_host"]):
                done = subprocess.run(command, capture_output=True, text=True)
                assert not done.returncode, done.stdout + done.stderr
    print("saturn unseen disc: ok")


main()
