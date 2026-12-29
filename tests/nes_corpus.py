#!/usr/bin/env python3
"""External NES 6502 CPU corpus test (not stored in the repository).

M0BOY_NES_CORPUS (or NES_CORPUS) points to nestest.nes.  The test builds
the same CPU-only probe three ways -- interpreter-only project
(--nes-interp), precise generated code (--meta-precise) and fast generated
code -- runs the cartridge through its reset vector, and requires the same
final CPU/RAM state and a passing result ($02=$03=0).  The interpreter run
supplies the full coverage profile used by the two generated builds.

Without the variable or with a missing file the test skips (exit 77).
No cartridge or corpus is copied into the repository; temporary projects
live in the work directory given by CTest (under the build tree).
"""
from __future__ import annotations

import os
import shutil
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from nes_probe import (build_project, compile_probe, parse_state, probe_run,
                       same_state, cov_lines)  # noqa: E402

CYCLES = 0
FRAMES = 2


def main():
    if len(sys.argv) < 2:
        sys.stderr.write("usage: nes_corpus.py M0RECOMP [WORKDIR]\n")
        return 2
    cli = Path(sys.argv[1]).resolve()
    work = Path(sys.argv[2]) if len(sys.argv) > 2 else Path.cwd() / "nes_corpus"
    corpus = os.environ.get("M0BOY_NES_CORPUS") or os.environ.get("NES_CORPUS")
    if not corpus or not Path(corpus).is_file():
        print("NES reference corpus absent (M0BOY_NES_CORPUS): skipped")
        return 77
    rom = Path(corpus).resolve()
    if rom.read_bytes()[:4] != b"NES\x1a":
        print(f"NES reference corpus is not an iNES image: {rom}")
        return 2
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)

    # 1. interpreter-only project supplies the reference run and coverage
    src_i, _ = build_project(cli, rom, work / "interp", (), ("--nes-interp",))
    exe_i = compile_probe(src_i, work / "probe_interp", native=False)
    cov = work / "full.cov"
    out_i = probe_run(exe_i, CYCLES, "--coverage", cov, "--pc", "0xC000", "--frames", str(FRAMES))
    si = parse_state(out_i)
    if si["result"] != 0:
        raise AssertionError(f"nestest failed in the interpreter: result=${si['result']:04x}\n{out_i}")
    entries = cov_lines(cov)
    if not entries:
        raise AssertionError("interpreter run recorded no coverage")

    # 2. precise and fast generated projects from that profile
    results = {"interp": si}
    for tag, extra in (("precise", ("--meta-precise",)),
                       ("fast", ())):
        src, report = build_project(cli, rom, work / tag, (cov,), extra)
        m = __import__("re").search(r"instructions:\s+(\d+) compiled", report)
        if not m or int(m.group(1)) == 0:
            raise AssertionError(f"{tag}: nothing compiled from the corpus profile\n{report}")
        exe = compile_probe(src, work / f"probe_{tag}", native=True)
        out_ref = probe_run(exe, CYCLES, "--interp", "--pc", "0xC000", "--frames", str(FRAMES))
        sref = parse_state(out_ref)
        if not same_state(sref, si):
            raise AssertionError(
                f"{tag} --interp differs from the interpreter-only project\n{out_ref}\n{out_i}")
        out_n = probe_run(exe, CYCLES, "--pc", "0xC000", "--frames", str(FRAMES))
        sn = parse_state(out_n)
        if not same_state(sn, si):
            raise AssertionError(
                f"nestest seed: {tag} native state differs from interpreter\n{out_n}\n{out_i}")
        if sn["calls"] == 0:
            raise AssertionError(f"{tag}: generated code was never entered\n{out_n}")
        if tag == "precise" and sn["cycles"] != si["cycles"]:
            raise AssertionError(
                f"precise cycles {sn['cycles']} != interpreter {si['cycles']}\n{out_n}\n{out_i}")
        results[tag] = sn

    print("nes reference corpus nestest: ok "
          f"pc=${si['pc']:04x} result=${si['result']:04x} "
          f"cycles={si['cycles']} state={si['state_hash']:08x} "
          f"precise_calls={results['precise']['calls']} "
          f"fast_calls={results['fast']['calls']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
