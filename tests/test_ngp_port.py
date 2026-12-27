#!/usr/bin/env python3
"""Neo Geo Pocket true-port mode (--ngp-port) on synthetic cartridges.

The synthetic cartridge draws through the K2GE V-INT handler and waits in a
RAM-counter loop.  The port build must resolve constant device writes, call
translated subroutines directly where present, list its waits, and produce
the same picture, sound and run hash as the faithful build and --interp."""
from __future__ import annotations
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from ngp_fixture import fixture  # noqa: E402
from ngp_stress import coverage, stress  # noqa: E402


def run(*args):
    env = dict(os.environ, SDL_AUDIODRIVER='dummy', SDL_VIDEODRIVER='dummy')
    r = subprocess.run([str(a) for a in args], text=True, capture_output=True, env=env)
    if r.returncode:
        raise RuntimeError(' '.join(map(str, args)) + '\n' + r.stdout + r.stderr)
    return r.stdout


def build(cli, work, tag, rom, cov, options):
    p = work / tag
    out = run(cli, '--system', 'ngp', rom, '--target', 'desktop', '--coverage', cov,
              '--output-prefix', tag, '-o', p, *options)
    b = work / (tag + '_build')
    run('cmake', '-G', 'Ninja', '-S', p / 'host', '-B', b, '-DCMAKE_BUILD_TYPE=Release')
    run('cmake', '--build', b)
    exe = next(x for x in b.iterdir() if x.is_file() and os.access(x, os.X_OK))
    return p, exe, out


def main():
    cli, root = sys.argv[1], Path(sys.argv[2])
    root.mkdir(parents=True, exist_ok=True)
    harness = Path(cli).resolve().parent / 'ngp_host'
    rom = root / 'fixture.ngp'
    rom.write_bytes(fixture(mode=0x00))
    cov = root / 'fixture.cov'
    cov.write_text(coverage(run(harness, rom, '--frames', '0', '--trace', '120000')))
    pf, hf, _ = build(cli, root, 'faithful', rom, cov, [])
    pp, hp, report = build(cli, root, 'port', rom, cov, ['--ngp-port'])
    assert 'true port' in report and 'waits' in report, report
    waits = (pp / 'ngp_waits.txt').read_text()
    assert 'poll' in waits or 'self-jump' in waits, waits
    src = (pp / 'src' / 'ngp_gen.c').read_text()
    assert 'ngp_gen_ld' in src or 'ngp_gen_st' in src, 'constant ports not resolved'
    files = {}
    outputs = {}
    for tag, exe in (('faithful', hf), ('port', hp)):
        ppm, wav = root / (tag + '.ppm'), root / (tag + '.wav')
        outputs[tag] = run(exe, rom, '--frames', '10', '--ppm', ppm, '--wav', wav)
        files[tag] = (ppm.read_bytes(), wav.read_bytes())
    assert files['port'] == files['faithful'], 'port picture or sound differs'
    assert outputs['port'].splitlines()[-1] == outputs['faithful'].splitlines()[-1], 'run hash differs'
    interp = run(hp, rom, '--frames', '10', '--interp', '--ppm', root / 'interp.ppm',
                 '--wav', root / 'interp.wav')
    assert interp.splitlines()[-1] == outputs['faithful'].splitlines()[-1]
    assert (root / 'interp.ppm').read_bytes() == files['faithful'][0]
    assert (root / 'interp.wav').read_bytes() == files['faithful'][1]
    assert len(set(files['port'][0].partition(b'\n255\n')[2])) > 1, 'blank picture'
    # a program with calls exercises the direct call/return path
    srom = root / 'stress.ngp'
    srom.write_bytes(stress(1))
    scov = root / 'stress.cov'
    scov.write_text(coverage(run(harness, srom, '--frames', '0', '--trace', '120000')))
    sp, she, _ = build(cli, root, 'stress_port', srom, scov, ['--ngp-port'])
    ssrc = (sp / 'src' / 'ngp_gen.c').read_text()
    assert 'direct call to translated function' in ssrc and 'direct return' in ssrc, \
        'direct call/return not emitted'
    out = run(she, srom, '--frames', '7').splitlines()[-1]
    ref = run(she, srom, '--frames', '7', '--interp').splitlines()[-1]
    assert out == ref, (out, ref)
    print('ngp port ok')


if __name__ == '__main__':
    main()
