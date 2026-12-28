#!/usr/bin/env python3
"""Neo Geo sound Z80 recompiler against its interpreter on seeded random code.

The shared module tests/z80_diff.py builds the synthetic cartridge, profile
and runs the generated sound CPU against --interp, including full/thinned
coverage and the exported-miss round trip (seed 1 there).  This entry point
keeps the historical four-seed sweep on the same shared generator."""
from __future__ import annotations
import os
import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import z80_diff  # noqa: E402


def main():
    cli = sys.argv[1]
    seeds = [1, 2, 3, 4] if len(sys.argv) < 3 else [int(x) for x in sys.argv[2:]]
    root = Path(tempfile.mkdtemp(prefix="neogeo_z80_random_",
                                 dir=os.environ.get("TMPDIR") or None))
    try:
        for seed in seeds:
            z80_diff.check_target(cli, "neogeo", seed, root, cov_return=False)
            print(f"neogeo z80 random seed {seed}: ok")
    finally:
        shutil.rmtree(root, ignore_errors=True)
    print("neogeo z80 random: ok")


if __name__ == "__main__":
    main()
