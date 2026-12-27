#!/usr/bin/env python3
"""PC Engine true-port mode (--pce-port) end to end on a synthetic HuCard.

The fixture sets up the VDC/VCE/PSG, polls the VDC status for VBlank, calls
a drawing subroutine that rewrites a character pattern and runs a register
compute loop.  The port build must match the faithful picture and sound,
resolve constant hardware ports, call translated subroutines directly, carry
no cycle budget and list its polling waits."""
from __future__ import annotations
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from pce_port_fixture import fixture  # noqa: E402


def run(*args):
    env = dict(os.environ, SDL_AUDIODRIVER='dummy', SDL_VIDEODRIVER='dummy')
    r = subprocess.run([str(a) for a in args], text=True, capture_output=True, env=env)
    if r.returncode:
        raise RuntimeError(' '.join(map(str, args)) + '\n' + r.stdout + r.stderr)
    return r.stdout


def build_project(work, tag, rom, options):
    p = work / tag
    out = run(*options, '--target', 'desktop', '--output-prefix', tag, '-o', p)
    b = work / (tag + '_build')
    run('cmake', '-G', 'Ninja', '-S', p / 'host', '-B', b, '-DCMAKE_BUILD_TYPE=Release')
    run('cmake', '--build', b)
    return p, b / (tag + '_host'), out


def main():
    cli, root = sys.argv[1], Path(sys.argv[2])
    root.mkdir(parents=True, exist_ok=True)
    rp = root / 'fixture.pce'
    rp.write_bytes(fixture(64))
    # interpreter seed project records the deepeel v1 coverage
    seed = root / 'seed'
    run(cli, '--system', 'pce', rp, '--target', 'desktop', '--nes-interp',
        '--output-prefix', 'seed', '-o', seed)
    sb = root / 'seed_build'
    run('cmake', '-G', 'Ninja', '-S', seed / 'host', '-B', sb, '-DCMAKE_BUILD_TYPE=Release')
    run('cmake', '--build', sb)
    cov = root / 'fixture.cov'
    run(sb / 'seed_host', '--frames', '10', '--interp', '--coverage', cov)
    pf, hf, _ = build_project(root, 'faithful', rp,
                              [cli, '--system', 'pce', rp, '--coverage', cov])
    pp, hp, report = build_project(root, 'port', rp,
                                   [cli, '--system', 'pce', rp, '--coverage', cov, '--pce-port'])
    assert 'true port' in report and 'waits' in report, report
    waits = (pp / 'pce_waits.txt').read_text()
    assert waits.count('poll io/status') >= 1, waits
    src = ''.join(f.read_text() for f in sorted((pp / 'src').glob('pce_gen*.c')))
    assert 'pce_gen_port_rd' in src and 'pce_gen_port_wr' in src, 'constant ports not resolved'
    assert 'direct call to translated function' in src, 'call not direct'
    assert 'portwait:' in src and 'pce_gen_port_wait_request' in src, 'wait not routed to event'
    assert 'budget -=' not in src and 'budget <= 0' not in src, 'cycle budget left in port code'
    files = {}
    for tag, exe in (('faithful', hf), ('port', hp)):
        ppm, wav = root / (tag + '.ppm'), root / (tag + '.wav')
        run(exe, '--frames', '10', '--ppm', ppm, '--wav', wav)
        files[tag] = (ppm.read_bytes(), wav.read_bytes())
    assert files['port'] == files['faithful'], 'port picture or sound differs'
    run(hp, '--frames', '10', '--interp', '--ppm', root / 'interp.ppm', '--wav', root / 'interp.wav')
    assert (root / 'interp.ppm').read_bytes() == files['faithful'][0]
    assert (root / 'interp.wav').read_bytes() == files['faithful'][1]
    assert len(set(files['port'][0].partition(b'\n255\n')[2])) > 1, 'blank picture'
    assert any(x != 128 for x in files['port'][1][44:]), 'silent sound'
    # --port selects the same mode
    p2, h2, rep2 = build_project(root, 'alias', rp,
                                 [cli, '--system', 'pce', rp, '--coverage', cov, '--port'])
    assert 'true port' in rep2 and (p2 / 'pce_waits.txt').is_file()
    run(h2, '--frames', '10', '--ppm', root / 'alias.ppm', '--wav', root / 'alias.wav')
    assert (root / 'alias.ppm').read_bytes() == files['faithful'][0]
    assert (root / 'alias.wav').read_bytes() == files['faithful'][1]
    print('pce port ok')


if __name__ == '__main__':
    main()
