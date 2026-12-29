#!/usr/bin/env python3
"""Shared helpers for the NES CPU-only generated-project probes (corpus and
random differential).  Projects are generated under the test's work
directory; no cartridge, corpus or generated source lives in the tree."""
from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
PROBE_C = HERE / "nes_cpu_probe.c"
ENV = dict(os.environ, SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="dummy")
ENV.pop("DISPLAY", None)
ENV.pop("WAYLAND_DISPLAY", None)
ENV.pop("M0_COVERAGE", None)


def run(*args, env=None, timeout=600, check=True):
    e = dict(ENV)
    if env:
        e.update(env)
    p = subprocess.run([str(a) for a in args], env=e, text=True,
                       capture_output=True, timeout=timeout)
    if check and p.returncode:
        raise RuntimeError(" ".join(map(str, args)) + "\n" + p.stdout + p.stderr)
    return p.stdout + p.stderr


def build_project(cli, rom: Path, out: Path, coverage=(), extra=()):
    if out.exists():
        shutil.rmtree(out)
    args = [cli, rom, "--system", "nes", "--target", "desktop",
            "--output-prefix", "probe", "-o", out]
    for cov in coverage:
        args += ["--coverage", cov]
    args += list(extra)
    report = run(*args)
    src = out / "src"
    if not (src / "nes.c").is_file():
        raise RuntimeError(f"no generated project in {out}:\n{report}")
    return src, report


def compile_probe(src: Path, exe: Path, native: bool):
    files = ["nes.c", "6502.c", "ppu.c", "apu.c", "nes_cart.c"]
    if native:
        files.append("nes_gen.c")
    cmd = ["cc", "-O2", "-std=gnu11", "-w", "-DNDEBUG",
           "-DNES_EMBEDDED", "-DNES_COVERAGE",
           "-I", str(src), str(PROBE_C)]
    if native:
        cmd.append("-DNES_GEN_STATS")
    cmd += [str(src / f) for f in files]
    cmd += ["-o", str(exe), "-lm"]
    run(*cmd)
    return exe


def parse_state(text: str):
    line = next((l for l in text.splitlines() if l.startswith("cycles=")), "")
    if not line:
        raise RuntimeError("no state line:\n" + text)
    fields = dict(t.split("=", 1) for t in line.split())
    hex_fields = ("pc", "a", "x", "y", "s", "p", "result", "nmi", "irq",
                  "ram_hash", "state_hash")
    out = {k: int(fields[k], 16) for k in hex_fields}
    out["cycles"] = int(fields["cycles"])
    dispatch = re.search(r"dispatch calls=(\d+) steps=(\d+)", text)
    out["calls"] = int(dispatch.group(1)) if dispatch else 0
    out["steps"] = int(dispatch.group(2)) if dispatch else 0
    return out


def same_state(a: dict, b: dict, fields=("pc", "a", "x", "y", "s", "p", "result",
                                         "ram_hash", "state_hash")):
    return all(a.get(f) == b.get(f) for f in fields)


def probe_run(exe, cycles=1000000, *args):
    return run(exe, str(cycles), *args, timeout=600)


def cov_lines(path: Path):
    if not path.is_file():
        return []
    return [l for l in path.read_text().splitlines()
            if l and not l.startswith("#")]
