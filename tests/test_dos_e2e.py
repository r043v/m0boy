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
    kw.setdefault('text', True)
    kw.setdefault('capture_output', True)
    result = subprocess.run([str(a) for a in args], **kw)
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
        assert (root / 'i.ppm').read_bytes() == (root / 'h.ppm').read_bytes() \
            if (root / 'h.ppm').exists() else True

    # translated regions driven by deepeel coverage v1 (the starts are the
    # fixture's own instruction heads; their file offsets are the coverage
    # indices the generic kernel exports)
    cov = root / 'dos.cov'
    with cov.open('w') as f:
        f.write('# deepeel dos coverage v1 (generic kernel): bank offset flags hits run\n')
        for off in starts:
            f.write(f'{off >> 14:x} {off:x} 21 1 1\n')
    native_project = root / 'native'
    report = run(cli, '--system', 'dos', program, '--target', 'desktop', '--coverage', cov,
                 '--output-prefix', 'dosfix', '-o', native_project)
    m = re.search(r'instructions:\s+(\d+) translated \((\d+) played bytes\)',
                  report)
    assert m and int(m.group(1)) > 20, report
    assert 'regions:' in report and 'entries' in report, report
    native_host = build_host(native_project, root / 'native_build')
    out_n = run(native_host, '--steps', 100000, '--ram-dump', root / 'n.ram',
                '--ppm', root / 'n.ppm')
    sn = summary(out_n)
    assert sn == si, (out_n, out_i)
    assert (root / 'n.ram').read_bytes() == (root / 'i.ram').read_bytes(), 'native RAM differs'
    assert (root / 'n.ppm').read_bytes() == (root / 'i.ppm').read_bytes(), 'native image differs'
    # the same native binary forced back through the interpreter oracle
    out_no = run(native_host, '--steps', 100000, '--interp',
                 '--ram-dump', root / 'no.ram')
    assert summary(out_no) == si, (out_no, out_i)
    assert (root / 'no.ram').read_bytes() == (root / 'i.ram').read_bytes()

    # without a profile m0recomp does no static analysis: the project is an
    # interpreter and ends on the same fingerprints as the oracle.
    plain_project = root / 'plain'
    report_plain = run(cli, '--system', 'dos', program, '--target', 'desktop',
                       '--output-prefix', 'dosfix', '-o', plain_project)
    assert int(re.search(r'instructions:\s+(\d+) translated', report_plain).group(1)) == 0, report_plain
    assert not (plain_project / 'src/dos_gen.c').exists()
    plain_host = build_host(plain_project, root / 'plain_build')
    out_p = run(plain_host, '--steps', 100000)
    assert summary(out_p) == si, (out_p, out_i)

    # coverage loop: a native run reports the interpreter's fallback heads in
    # deepeel v1 format; regenerating with that file keeps the fingerprints
    rep = root / 'report.cov'
    out_cov = run(plain_host, '--steps', 100000, env=dict(os.environ, M0_COVERAGE=str(rep)))
    assert summary(out_cov) == si, (out_cov, out_i)
    text = rep.read_text()
    assert text.splitlines()[0].startswith('# deepeel dos coverage v1'), text[:200]
    lines = [l for l in text.splitlines() if l and not l.startswith('#')]
    assert lines and all(len(l.split()) == 5 for l in lines), lines[:5]
    assert any(l.startswith('# rom ') for l in text.splitlines())
    # INT, IN/OUT and segment register loads are translated: the regenerated
    # project reports none of them as missing again (checked on rep2 below)
    regen = root / 'regen'
    report_regen = run(cli, '--system', 'dos', program, '--target', 'desktop',
                       '--coverage', rep, '--output-prefix', 'dosfix', '-o', regen)
    assert int(re.search(r'instructions:\s+(\d+) translated', report_regen).group(1)) > 20, report_regen
    regen_host = build_host(regen, root / 'regen_build')
    out_r = run(regen_host, '--steps', 100000, '--ram-dump', root / 'r.ram')
    assert summary(out_r) == si, (out_r, out_i)
    assert (root / 'r.ram').read_bytes() == (root / 'i.ram').read_bytes()
    rep2 = root / 'report2.cov'
    run(regen_host, '--steps', 100000, env=dict(os.environ, M0_COVERAGE=str(rep2)))
    data = program.read_bytes()
    missed = []
    for line in (rep2.read_text().splitlines() if rep2.exists() else []):
        if line and not line.startswith('#'):
            off = int(line.split()[1], 16)
            if data[off] in (0x07, 0x17, 0x1F, 0x8E, 0xCD, 0xE4, 0xE5, 0xE6, 0xE7, 0xEC, 0xED, 0xEE, 0xEF):
                missed.append((off, data[off]))
    assert not missed, missed
    print('dos e2e ok: ' + ' '.join(si) +
          f' translated={m.group(1)} coverage_lines={len(lines)}')


if __name__ == '__main__':
    main()
