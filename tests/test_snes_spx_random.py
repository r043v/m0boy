#!/usr/bin/env python3
"""Random differential for the translated S-SMP driver (plan étape 2): on a
real game, the reference project runs the S-SMP entirely interpreted; the
--spx project and thinned ones (a random half of the driver's code spans
left to the interpreter) must print the same summary line.  A translated
region that diverges from the interpreter moves run_hash, image_hash or
audio_hash.

Without a game, only the all-opcodes generation check runs.

The games and their drivers come from deepeel's discovery (étape 1); they
stay outside the repository and ride the command line:
  --rom NAME=ROMPATH,SPXPATH   (repeatable)"""

import argparse
import random
import shutil
import subprocess
import tempfile
from pathlib import Path

FRAMES = 60
THINS = 2  # thinned drivers per seed


def run(*args):
    return subprocess.check_output([str(a) for a in args], text=True, stderr=subprocess.STDOUT)


def summary(host, frames):
    return [l for l in run(host, "--frames", frames).splitlines() if l.startswith("frames=")][0]


def thin(spx, out, rng):
    """Keep the header, the report lines and a random half of the code spans."""
    code, keep = [], []
    with open(spx) as f:
        for line in f.read().splitlines():
            (code if line.startswith("code ") else keep).append(line)
    kept = [l for l in code if rng.random() < 0.5]
    if not kept:
        kept = [rng.choice(code)]
    out.write_text("\n".join(["spx-driver v1"] + keep + kept) + "\n")


def every_opcode(m0recomp, tmp):
    """No game needed: a driver holding each of the 256 opcodes must come out
    with a body for all of them (the emitter writes #error otherwise)."""
    from test_snes_random import make_rom
    rom, spx, out = tmp / "ops.sfc", tmp / "ops.spx", tmp / "ops"
    rom.write_bytes(make_rom(1))
    spans = ["code %04x %04x 0000000000000000 %02x000000" % (0x400 + op * 16, 0x403 + op * 16, op)
             for op in range(256)]
    spx.write_text("\n".join(["spx-driver v1", "fingerprint 0000000000000000 0"] + spans) + "\n")
    run(m0recomp, "--system", "snes", rom, "--target", "desktop", "--output", out, "--spx", spx)
    bad = [l for l in (out / "src" / "snes_smp_gen.c").read_text().splitlines() if l.startswith("#error")]
    if bad:
        raise SystemExit(f"FAIL: {bad}")
    print("PASS: every SPC700 opcode has a translation")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--m0recomp", default="m0recomp")
    ap.add_argument("--rom", action="append", default=[])
    ap.add_argument("--frames", type=int, default=FRAMES)
    ap.add_argument("--seeds", default="1")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()

    games = {}
    for spec in args.rom:
        name, rest = spec.split("=", 1)
        rom, spx = rest.split(",", 1)
        games[name] = (Path(rom), Path(spx))
    if not games:
        tmp = Path(tempfile.mkdtemp(prefix="snes_spx_random_"))
        try:
            every_opcode(args.m0recomp, tmp)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
        return

    tmp = Path(tempfile.mkdtemp(prefix="snes_spx_random_"))
    failed = []
    try:
        for name, (rom, spx) in games.items():

            def project(tag, driver=None):
                out, build = tmp / f"{name}-{tag}", tmp / f"{name}-{tag}-build"
                cmd = [args.m0recomp, "--system", "snes", rom, "--target", "desktop", "--output", out]
                if driver:
                    cmd += ["--spx", driver]
                run(*cmd)
                run("cmake", "-G", "Ninja", "-S", out / "host", "-B", build)
                run("cmake", "--build", build, "--", "-j2")
                hosts = list(build.glob("*_host"))
                assert len(hosts) == 1, hosts
                return hosts[0]

            reference = summary(project("ref"), args.frames)
            ends = {"full": summary(project("full", spx), args.frames)}
            for seed in (int(s) for s in args.seeds.split(",")):
                for k in range(THINS):
                    tag = f"seed{seed}-{k}"
                    # the driver stays outside the project directory:
                    # m0recomp clears it before reading the driver
                    driver = tmp / f"{name}-{tag}.spx"
                    thin(spx, driver, random.Random(f"{name}:{seed}:{k}"))
                    ends[tag] = summary(project(tag, driver), args.frames)
            print(f"{name}: {reference}", flush=True)
            for tag, s in ends.items():
                if s != reference:
                    print(f"  {tag}: {s}", flush=True)
                    failed.append(f"{name}:{tag}")
    finally:
        if args.keep:
            print(tmp)
        else:
            shutil.rmtree(tmp, ignore_errors=True)
    if failed:
        raise SystemExit(f"FAIL: {failed}")
    print("PASS")


if __name__ == "__main__":
    main()
