#!/usr/bin/env python3
"""Neo Geo sound Z80 recompiler against its interpreter on random code.

Each synthetic cartridge (no ROM data) has an M-ROM program of random
translated Z80 instructions: ALU and rotate forms, INC/DEC, loads and stores
through HL/DE/BC and absolute / banked windows, stack pushes/pops, CB bit and
rotate forms, ED signed/16-bit arithmetic, exchanges and the refresh counter.
Coverage names every instruction head; full and thinned profiles are tried.
The recompiled host and --interp must print the same whole-machine state hash
(board, Z80, 68000, sound) and the same sound image on every seed.  No game or
BIOS data is used."""
from __future__ import annotations
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

ENV = dict(os.environ, SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="dummy")
ENV.pop("DISPLAY", None)
ENV.pop("WAYLAND_DISPLAY", None)


def run(*args, env=None):
    p = subprocess.run([str(a) for a in args], env=env or ENV, text=True, capture_output=True)
    if p.returncode:
        raise RuntimeError(" ".join(map(str, args)) + "\n" + p.stdout + p.stderr)
    return p.stdout + p.stderr


def neogeo_cart(path: Path, mrom: bytes):
    p = bytearray([0xFF] * 0x20000)
    p[0:4] = (0x0010F000).to_bytes(4, "big")
    p[4:8] = (0x00000122).to_bytes(4, "big")
    for i in range(2, 64):
        p[i * 4:i * 4 + 4] = (0x122).to_bytes(4, "big")
    p[0x100:0x107] = b"NEO-GEO"
    p[0x107] = 0x00
    p[0x108:0x110] = b"RANDZ80!"
    p[0x114] = 0
    p[0x11E:0x122] = (0x150).to_bytes(4, "big")
    p[0x150:0x160] = b"RAND NEO        "
    p[0x160:0x170] = b"\xFF" * 16
    p[0x122:0x124] = bytes.fromhex("60fe")
    swapped = bytes(p[i ^ 1] for i in range(len(p)))
    m = bytearray([0x00] * 0x8000)
    m[:len(mrom)] = mrom
    with zipfile.ZipFile(path, "w", zipfile.ZIP_STORED) as z:
        z.writestr("game-p1.bin", swapped)
        z.writestr("game-m1.bin", bytes(m))


def coverage(starts, keep=None):
    rows = ["# deepeel neogeo coverage v1: bank offset flags hits @address ~context",
            "00 0122 23 21 @0122 ~0",
            "00 0123 1 1"]
    mbase = 0x40000  # P 0x20000 + HLE BIOS placeholder 0x20000
    for a in starts:
        if keep is not None and a not in keep:
            continue
        idx = mbase + a
        rows.append(f"{idx >> 14:02x} {idx & 0x3fff:04x} 21 1 @{a:04x} ~0")
    return "\n".join(rows) + "\n"


def state_line(out: str):
    m = re.search(r"^frames=.*$", out, re.M)
    assert m, out
    return m.group(0)


def main():
    cli = Path(sys.argv[1])
    seeds = [1, 2, 3, 4] if len(sys.argv) < 3 else [int(x) for x in sys.argv[2:]]
    work = Path(tempfile.mkdtemp(prefix="neogeo_z80_random_"))
    try:
        for seed in seeds:
            root = work / f"s{seed}"
            root.mkdir()
            mrom, starts = z80_program_with_starts(seed)
            cart = root / f"rand{seed}.zip"
            neogeo_cart(cart, mrom)
            for tag, keep in (("full", None), ("thin", set(starts[::4]) | {starts[0], starts[-1]})):
                cov = root / f"{tag}.cov"
                cov.write_text(coverage(starts, keep))
                project = root / f"p_{tag}"
                out = run(cli, cart, "--system", "neogeo", "--target", "desktop",
                          "--coverage", cov, "--output-prefix", "rand", "-o", project)
                assert "Z80=" in out, out
                build = root / f"b_{tag}"
                run("cmake", "-G", "Ninja", "-S", project, "-B", build,
                    "-DCMAKE_BUILD_TYPE=Release", "-DM0BOY_LTO=OFF")
                run("cmake", "--build", build, "--parallel", "1")
                host = build / "neogeo_host"
                assert host.is_file(), host
                for frames in (5, 11):
                    out_n = run(host, cart, "--frames", frames)
                    out_i = run(host, cart, "--frames", frames, "--interp")
                    if state_line(out_n) != state_line(out_i):
                        raise AssertionError(f"seed {seed} {tag} frames {frames} differ:\n{out_n}\n{out_i}")
            print(f"neogeo z80 random seed {seed}: ok ({len(starts)} heads)")
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("neogeo z80 random: ok")


def z80_program_with_starts(seed: int):
    """Same deterministic generator as z80_program, also returning the heads."""
    rnd = random.Random(seed)
    code = bytearray()
    starts = []
    def emit(*bs):
        starts.append(len(code)); code.extend(bs)
    def r8(): return rnd.randrange(8)
    emit(0xF3); emit(0x31,0x00,0xF9); emit(0x21,0x00,0xF9); emit(0x11,0x00,0xFA); emit(0x01,0x00,0xFB)
    def rand_ins():
        k = rnd.randrange(24)
        if k == 0:
            r=r8(); emit(0x06+8*r, rnd.randrange(256))
        elif k == 1:
            a=r8(); b=r8()
            if (a<<3|b)==0x76: b^=1
            emit(0x40|(a<<3)|b)
        elif k == 2: emit(0x80|(rnd.randrange(8)<<3)|r8())
        elif k == 3: emit(0xC6+8*rnd.randrange(8), rnd.randrange(256))
        elif k == 4: emit(rnd.choice([0x04,0x05])+8*r8())
        elif k == 5:
            p=rnd.randrange(4); emit(0x01+16*p, rnd.randrange(256), rnd.randrange(256))
        elif k == 6:
            p=rnd.randrange(4); emit(rnd.choice([0x03,0x0B])+16*p)
        elif k == 7: emit(0x09+16*rnd.randrange(4))
        elif k == 8: emit(rnd.choice([0x07,0x0F,0x17,0x1F,0x27,0x2F,0x37,0x3F]))
        elif k == 9:
            nn=0xF800+rnd.randrange(0x800); emit(rnd.choice([0x32,0x3A]), nn&255, nn>>8)
        elif k == 10: emit(rnd.choice([0x02,0x0A,0x12,0x1A]))
        elif k == 11:
            p=rnd.randrange(4); emit(0xC5+16*p); emit(0xC1+16*p)
        elif k == 12: emit(rnd.choice([0xEB,0x08,0xD9,0xE3]))
        elif k == 13: emit(0xCB, (rnd.randrange(8)<<3)|r8())
        elif k == 14:
            op=rnd.choice([0x40,0x80,0xC0]); emit(0xCB, op|(rnd.randrange(8)<<3)|r8())
        elif k == 15:
            choice=rnd.randrange(4)
            if choice==0: emit(0xED,0x44)
            elif choice==1: emit(0xED,(0x4A if rnd.randrange(2) else 0x42)|16*rnd.randrange(4))
            elif choice==2: emit(0xED,0x4F)
            else: emit(0xED,0x5F)
        elif k == 16:
            if rnd.randrange(2): emit(0x36, rnd.randrange(256))
            else:
                nn=0xF800+rnd.randrange(0x800); emit(rnd.choice([0x22,0x2A]), nn&255, nn>>8)
        elif k == 17: emit(0xF9)
        elif k == 18:
            nn=0xF800+rnd.randrange(0x800)
            emit(0xED,(0x43 if rnd.randrange(2) else 0x4B)|16*rnd.randrange(4), nn&255, nn>>8)
        elif k == 19: emit(rnd.choice([0xF3,0x37,0x3F]))
        elif k == 20: emit(0x00)
        elif k == 21:
            pre=rnd.choice([0xDD,0xFD]); off=rnd.randrange(256)
            if rnd.randrange(2): emit(pre,0x36,off,rnd.randrange(256))
            else: emit(pre,0x46,off)
        elif k == 22: emit(rnd.choice([0x34,0x35]))
        else: emit(rnd.choice([0x2F,0x27]))
    for _ in range(160):
        rand_ins()
    emit(0xC3,0x00,0x00)
    return bytes(code), starts


if __name__ == "__main__":
    main()
