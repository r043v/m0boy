#!/usr/bin/env python3
"""SG-1000 true-port mode (--sg1000-port) end to end on a synthetic cartridge.

The fixture initialises the TMS9918A and SN76489, waits for VBlank through
HALT or a status poll, calls a drawing subroutine and runs a register compute
loop.  The port build must match the faithful picture and sound, resolve
constant ports, call translated subroutines directly, carry no cycle
accounting and list its polling waits."""
from __future__ import annotations
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from sg_port_fixture import fixture  # noqa: E402


def run(*args):
    env = dict(os.environ, SDL_AUDIODRIVER='dummy', SDL_VIDEODRIVER='dummy')
    r = subprocess.run([str(a) for a in args], text=True, capture_output=True, env=env)
    if r.returncode:
        raise RuntimeError(' '.join(map(str, args)) + '\n' + r.stdout + r.stderr)
    return r.stdout


def coverage_for(starts, path: Path):
    lines = ['# deepeel sg1000 coverage v1: bank offset flags hits @address ~context']
    for pc in starts:
        lines.append(f'00 {pc & 0x3fff:04x} 21 1 @{pc:04x} ~0')
    path.write_text('\n'.join(lines) + '\n')


def build(cli, work, tag, rom, cov, options):
    p = work / tag
    out = run(cli, rom, '--system', 'sg1000', '--target', 'desktop', '--coverage', cov,
              '--output-prefix', tag, '-o', p, *options)
    b = work / (tag + '_build')
    run('cmake', '-G', 'Ninja', '-S', p / 'host', '-B', b, '-DCMAKE_BUILD_TYPE=Release')
    run('cmake', '--build', b)
    return p, b / (tag + '_host'), out


def main():
    cli, root = sys.argv[1], Path(sys.argv[2])
    root.mkdir(parents=True, exist_ok=True)
    rom, starts = fixture(wait='poll')
    rp, cov = root / 'fixture.sg', root / 'fixture.cov'
    rp.write_bytes(rom)
    coverage_for(starts, cov)
    pf, hf, _ = build(cli, root, 'faithful', rp, cov, [])
    pp, hp, report = build(cli, root, 'port', rp, cov, ['--sg1000-port'])
    assert 'true port' in report and 'waits' in report, report
    waits = (pp / 'sg1000_waits.txt').read_text()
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
    # the HALT variant is generated and runs the same picture/sound
    rom2, starts2 = fixture(compute_iters=64, wait='halt')
    rp2, cov2 = root / 'halt.sg', root / 'halt.cov'
    rp2.write_bytes(rom2)
    coverage_for(starts2, cov2)
    _pf2, hf2, _ = build(cli, root, 'halt_faithful', rp2, cov2, [])
    p2, h2, _ = build(cli, root, 'halt', rp2, cov2, ['--sg1000-port'])
    assert (p2 / 'sg1000_waits.txt').is_file()
    run(hf2, '--frames', '10', '--shot', root / 'halt_faithful.ppm', '--wav', root / 'halt_faithful.wav')
    run(h2, '--frames', '10', '--shot', root / 'halt.ppm', '--wav', root / 'halt.wav')
    assert (root / 'halt.ppm').read_bytes() == (root / 'halt_faithful.ppm').read_bytes()
    assert (root / 'halt.wav').read_bytes() == (root / 'halt_faithful.wav').read_bytes()
    print('sg1000 port ok')


if __name__ == '__main__':
    main()
