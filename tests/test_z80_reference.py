#!/usr/bin/env python3
"""External Z80 CPU reference corpus (not stored in the repository).

M0BOY_Z80_CORPUS points to:
  * a SingleStepTests Z80 JSON file or directory of JSON files: every vector
    is run through the reference interpreter (z80_step) and the fast path
    (z80_step_fast), compared with the expected final state and memory;
  * a ZEXALL CP/M .com file: run through a minimal BDOS harness on both the
    interpreter and the fast path; its output and final state must agree and
    report success (no ERROR, "Tests complete").
Without the variable or when the path is missing the test skips (77).

Generated code is checked against the interpreter by tests/z80_diff.py on the
seven Z80 targets; this corpus test pins the shared CPU core both paths use.
"""
from __future__ import annotations
import json
import os
import subprocess
import sys
from pathlib import Path

HELPER = Path(sys.argv[1]).resolve()
FIELDS = ["pc", "sp", "a", "b", "c", "d", "e", "f", "h", "l", "i", "r",
          "im", "iff1", "iff2", "ei_delay", "halted"]
ALIASES = {"ei": "ei_delay"}


def regs(d, mask_out):
    vals = []
    for f in FIELDS:
        v = d.get(f, d.get(next((k for k, a in ALIASES.items() if a == f), ""), 0))
        if f == "ei_delay" and "ei_delay" not in d and "ei" not in d:
            v = 0
        v = int(v)
        vals.append(v & 0xffff if f in ("pc", "sp") else v & 0xff)
    mask = 0
    for i, f in enumerate(FIELDS):
        if f in d or any(a == f and k in d for k, a in ALIASES.items()):
            mask |= 1 << i
    return vals, mask


def find_mem(d):
    m = d.get("memory", d.get("ram", []))
    out = []
    if isinstance(m, dict):
        for a, v in m.items():
            out.append((int(a), int(v) & 0xff))
    else:
        for item in m:
            if isinstance(item, dict):
                out.append((int(item.get("address", item.get("addr", 0))), int(item.get("value", 0)) & 0xff))
            else:
                out.append((int(item[0]), int(item[1]) & 0xff))
    return out


def emit_case(name, case):
    init, final = case["initial"], case["final"]
    iv, _ = regs(init, False)
    fv, fmask = regs(final, True)
    lines = [f"CASE {name}", "I " + " ".join(map(str, iv))]
    im = find_mem(init)
    lines.append(f"M {len(im)}")
    lines += [f"{a} {v}" for a, v in im]
    lines.append("F " + f"{fmask:x} " + " ".join(map(str, fv)))
    fm = find_mem(final)
    lines.append(f"W {len(fm)}")
    lines += [f"{a} {v}" for a, v in fm]
    lines.append("END")
    return "\n".join(lines) + "\n"


def main():
    corpus = os.environ.get("M0BOY_Z80_CORPUS") or os.environ.get("Z80_CORPUS")
    if not corpus or not Path(corpus).exists():
        print("z80 reference corpus absent (M0BOY_Z80_CORPUS): skipped")
        return 77
    p = Path(corpus)
    if p.is_file() and p.suffix.lower() in (".com", ".bin"):
        r = subprocess.run([str(HELPER), "--zexall", str(p)], text=True,
                           capture_output=True)
        if r.returncode:
            sys.stderr.write(r.stdout + r.stderr)
            return r.returncode
        tail = [l for l in r.stdout.splitlines() if l.strip()][-3:]
        print("z80 reference com: ok (" + " | ".join(tail) + ")")
        return 0
    files = sorted([p] if p.is_file() else list(p.glob("*.json")))
    if not files:
        print(f"z80 reference corpus directory is empty: {p} (skipped)")
        return 77
    stream = []
    count = 0
    for file in files:
        data = json.loads(file.read_text())
        if isinstance(data, dict):
            data = [data]
        for i, case in enumerate(data):
            stream.append(emit_case(f"{file.name}:{i}", case))
            count += 1
    r = subprocess.run([str(HELPER), "--vectors"], input="".join(stream),
                       text=True, capture_output=True)
    sys.stderr.write(r.stderr)
    sys.stdout.write(r.stdout)
    if r.returncode:
        return r.returncode
    print(f"z80 reference vectors: {count} cases from {len(files)} file(s) ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
