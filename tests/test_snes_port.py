#!/usr/bin/env python3
"""SNES true-port mode (--snes-port) end to end on a synthetic LoROM.

The fixture initialises the PPU, draws a red backdrop, computes in the tail
and idles on a self-branch.  The port build must resolve constant I/O ports,
list its waits and match the faithful build and --interp picture and state."""
from __future__ import annotations
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_snes_e2e import build_rom, stable  # noqa: E402


def run(*args):
    env = dict(os.environ, SDL_AUDIODRIVER='dummy', SDL_VIDEODRIVER='dummy')
    r = subprocess.run([str(a) for a in args], text=True, capture_output=True, env=env)
    if r.returncode:
        raise RuntimeError(' '.join(map(str, args)) + '\n' + r.stdout + r.stderr)
    return r.stdout


def build(cli, work, tag, rom, cov, options):
    p = work / tag
    out = run(cli, '--system', 'snes', rom, '--target', 'desktop', '--coverage', cov,
              '--output-prefix', tag, '-o', p, *options)
    b = work / (tag + '_build')
    run('cmake', '-G', 'Ninja', '-S', p / 'host', '-B', b, '-DCMAKE_BUILD_TYPE=Release')
    run('cmake', '--build', b)
    return p, b / (tag + '_host'), out


def main():
    cli, root = sys.argv[1], Path(sys.argv[2])
    root.mkdir(parents=True, exist_ok=True)
    rom = root / 'fixture.sfc'
    rom.write_bytes(build_rom())
    # interpreter seed records coverage
    seed = root / 'seed'
    run(cli, '--system', 'snes', rom, '--target', 'desktop', '--nes-interp',
        '--output-prefix', 'seed', '-o', seed)
    sb = root / 'seed_b'
    run('cmake', '-G', 'Ninja', '-S', seed / 'host', '-B', sb, '-DCMAKE_BUILD_TYPE=Release')
    run('cmake', '--build', sb)
    cov = root / 'fixture.cov'
    run(sb / 'seed_host', rom, '--frames', '2', '--interp', '--coverage', cov)
    pf, hf, _ = build(cli, root, 'faithful', rom, cov, [])
    pp, hp, report = build(cli, root, 'port', rom, cov, ['--snes-port'])
    assert 'true port' in report and 'waits' in report, report
    waits = (pp / 'snes_waits.txt').read_text()
    assert 'self-branch' in waits, waits
    src = (pp / 'src' / 'snes_gen.c').read_text()
    assert 'snes_gen_port_rd' in src and 'snes_gen_port_wr' in src, 'constant ports not resolved'
    nat = run(hf, rom, '--frames', '2', '--capture', root / 'faithful.ppm')
    por = run(hp, rom, '--frames', '2', '--capture', root / 'port.ppm')
    if stable(nat) != stable(por):
        raise AssertionError((nat, por))
    assert (root / 'faithful.ppm').read_bytes() == (root / 'port.ppm').read_bytes()
    interp = run(hp, rom, '--frames', '2', '--interp', '--capture', root / 'interp.ppm')
    assert stable(interp) == stable(por)
    assert (root / 'interp.ppm').read_bytes() == (root / 'faithful.ppm').read_bytes()
    # --port selects the same mode
    p2, h2, rep2 = build(cli, root, 'alias', rom, cov, ['--port'])
    assert 'true port' in rep2 and (p2 / 'snes_waits.txt').is_file()
    print('snes port ok')


if __name__ == '__main__':
    main()
