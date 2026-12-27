#!/usr/bin/env python3
"""MSX1 true-port mode (--msx-port) end to end on a synthetic cartridge.

The fixture sets up screen 2 and the AY directly, polls VDP status $99 for
VBlank, calls a drawing subroutine and runs a register compute loop.  The
port build must match the faithful picture and sound, resolve constant ports,
call translated subroutines directly, carry no cycle accounting and list its
polling waits."""
from __future__ import annotations
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from msx_port_fixture import fixture  # noqa: E402


def run(*args):
    env = dict(os.environ, SDL_AUDIODRIVER='dummy', SDL_VIDEODRIVER='dummy')
    r = subprocess.run([str(a) for a in args], text=True, capture_output=True, env=env)
    if r.returncode:
        raise RuntimeError(' '.join(map(str, args)) + '\n' + r.stdout + r.stderr)
    return r.stdout


def coverage_for(starts, path: Path):
    lines = ['# deepeel msx coverage v1: bank offset flags hits @address ~context']
    for pc in starts:
        lines.append(f'00 {pc & 0x3fff:04x} 21 1 @{pc:04x} ~000000')
    path.write_text('\n'.join(lines) + '\n')


def build(cli, work, tag, rom, cov, options):
    p = work / tag
    out = run(cli, rom, '--system', 'msx', '--target', 'desktop', '--coverage', cov,
              '--output-prefix', tag, '-o', p, *options)
    b = work / (tag + '_build')
    run('cmake', '-G', 'Ninja', '-S', p / 'host', '-B', b, '-DCMAKE_BUILD_TYPE=Release')
    run('cmake', '--build', b)
    return p, b / (tag + '_host'), out


def main():
    cli, root = sys.argv[1], Path(sys.argv[2])
    root.mkdir(parents=True, exist_ok=True)
    rom, starts = fixture(wait='poll')
    rp, cov = root / 'fixture.mx1', root / 'fixture.cov'
    rp.write_bytes(rom)
    coverage_for(starts, cov)
    pf, hf, _ = build(cli, root, 'faithful', rp, cov, [])
    pp, hp, report = build(cli, root, 'port', rp, cov, ['--msx-port'])
    assert 'true port' in report and 'waits' in report, report
    waits = (pp / 'msx_waits.txt').read_text()
    assert waits.count('poll io/status') >= 1, waits
    src = (pp / 'src' / 'sg_gen.c').read_text()
    assert 'sg_gen_port_out_const' in src and 'sg_gen_port_in_const' in src
    assert 'direct call to translated function' in src and 'direct return' in src
    assert 'sg_gen_port_wait' in src
    for left in ('CY(', 'ADV(', 'SYNC(', 'BSYNC(', 'SG_IDLE('):
        assert left not in src, f'{left} left in port code'
    files = {}
    for tag, exe in (('faithful', hf), ('port', hp)):
        ppm, wav = root / (tag + '.ppm'), root / (tag + '.wav')
        run(exe, '--frames', '10', '--shot', ppm, '--wav', wav)
        files[tag] = (ppm.read_bytes(), wav.read_bytes())
    assert files['port'] == files['faithful'], 'port picture or sound differs'
    run(hp, '--frames', '10', '--interp', '--shot', root / 'interp.ppm', '--wav', root / 'interp.wav')
    assert (root / 'interp.ppm').read_bytes() == files['faithful'][0]
    assert (root / 'interp.wav').read_bytes() == files['faithful'][1]
    assert len(set(files['port'][0].partition(b'\n255\n')[2])) > 1, 'blank picture'
    assert len(set(files['port'][1][44:])) > 1, 'silent sound'
    # the --port alias selects the same mode
    p2, h2, rep2 = build(cli, root, 'alias', rp, cov, ['--port'])
    assert 'true port' in rep2 and (p2 / 'msx_waits.txt').is_file()
    run(h2, '--frames', '10', '--shot', root / 'alias.ppm', '--wav', root / 'alias.wav')
    assert (root / 'alias.ppm').read_bytes() == files['faithful'][0]
    assert (root / 'alias.wav').read_bytes() == files['faithful'][1]
    print('msx port ok')


if __name__ == '__main__':
    main()
