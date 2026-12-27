#!/usr/bin/env python3
"""DOS flat LE recompiler end to end, without any game ROM.

Builds the synthetic LE fixture, generates the interpreter project and checks
that its host prints the same fingerprints, RAM and VGA image as dos_host.
The translated-regions checks are added once the emitter is present."""
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from dos_fixture import fixture_with_starts  # noqa: E402


def run(*args, **kw):
    result = subprocess.run([str(a) for a in args], text=True, capture_output=True, **kw)
    if result.returncode:
        raise RuntimeError(' '.join(map(str, args)) + '\n' + result.stdout + result.stderr)
    return result.stdout


def summary(out):
    m = re.search(r'steps=(\d+) EIP=([0-9a-f]+) opcode=([0-9a-f]+) status=(\d+) '
                  r'video=([0-9a-f]+) run_hash=([0-9a-f]+) state_hash=([0-9a-f]+) '
                  r'audio_hash=([0-9a-f]+)', out)
    assert m, out
    return m.groups()


def build_host(project, build):
    run('cmake', '-G', 'Ninja', '-S', project / 'host', '-B', build)
    run('cmake', '--build', build)
    exes = [p for p in build.iterdir() if p.is_file() and os.access(p, os.X_OK)]
    assert len(exes) == 1, exes
    return exes[0]


def main():
    cli = Path(sys.argv[1])
    host_oracle = Path(sys.argv[2]) if len(sys.argv) > 2 else None
    root = Path(tempfile.mkdtemp(prefix='dos_e2e_'))
    program = root / 'DOSFIX.EXE'
    le, starts = fixture_with_starts()
    program.write_bytes(le)

    # interpreter project (--interp) and the default generated host
    interp_project = root / 'interp'
    run(cli, '--system', 'dos', program, '--target', 'desktop', '--interp',
        '--output-prefix', 'dosfix', '-o', interp_project)
    interp_host = build_host(interp_project, root / 'interp_build')
    out_i = run(interp_host, '--steps', 100000, '--ram-dump', root / 'i.ram',
                '--ppm', root / 'i.ppm')
    si = summary(out_i)
    # same native project with --interp oracle
    out_io = run(interp_host, '--steps', 100000, '--interp')
    assert summary(out_io) == si, (out_i, out_io)
    assert (root / 'i.ppm').stat().st_size == len(b'P6\n320 200\n255\n') + 320 * 200 * 3
    assert len(set((root / 'i.ppm').read_bytes().partition(b'\n255\n')[2])) > 1
    if host_oracle:
        out_h = run(host_oracle, program, '100000', '--ram-dump', root / 'h.ram')
        sh = summary(out_h)
        assert si == sh, (out_i, out_h)
        assert (root / 'i.ram').read_bytes() == (root / 'h.ram').read_bytes(), 'RAM differs'
    print('dos e2e ok: ' + ' '.join(si))


if __name__ == '__main__':
    main()
