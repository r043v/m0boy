#!/usr/bin/env python3
"""The Mega Drive sound Z80 translated from a profile against the interpreter:
a synthetic driver is profiled, the project regenerated from the profile, and
the native run must end on the interpreter's hashes."""
import argparse
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from md_z80_fixture import z80_image  # noqa: E402


def run(*args):
    env = dict(os.environ, SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="dummy")
    result = subprocess.run([str(x) for x in args], text=True, capture_output=True, env=env)
    assert result.returncode == 0, result.stdout + result.stderr
    return result.stdout


def build(recompiler, rom, project, *extra):
    log = run(recompiler, rom, "--system", "megadrive", "--target", "pc", "-o", project, *extra)
    run("cmake", "-G", "Ninja", "-S", project, "-B", project / "build")
    run("ninja", "-C", project / "build")
    return log, project / "build" / "md_pc"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--recompiler", required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="m0_md_z80_") as temporary:
        work = Path(temporary)
        rom = work / "z80.md"
        rom.write_bytes(z80_image())
        coverage = work / "z80.cov"
        _, host = build(args.recompiler, rom, work / "plain")
        run(host, "--frames", "200", "--coverage", coverage)
        text_cov = coverage.read_text()
        assert text_cov.startswith("# deepeel md coverage v1"), "not a v1 profile"
        assert re.search(r"^00 [0-9a-f]{4} [0-9a-f]+ \d+ @[0-9a-f]{4} ~[89a-f][0-9a-f]{15}$", text_cov, re.M), "no Z80 RAM profile"
        log, host = build(args.recompiler, rom, work / "native", "--coverage", coverage)
        assert "Z80 instructions" in log, log
        hashes = lambda text: re.findall(r"(?:run|image|audio)_hash=([a-f0-9]+)", text)
        native = hashes(run(host, "--frames", "300"))
        assert len(native) == 3 and native == hashes(run(host, "--interp", "--frames", "300")), native


if __name__ == "__main__":
    main()
