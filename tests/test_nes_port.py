#!/usr/bin/env python3
"""NES true-port mode (--nes-port) end-to-end on a synthetic NROM fixture.

The fixture initialises PPU/APU, computes in registers, polls $2002 for
VBlank, calls a subroutine that draws (scroll, map, palette, OAM DMA).  The
port build must match the faithful build's images and sound, resolve constant
PPU/APU registers, call translated subroutines directly, carry no per-
instruction budget and list its waits."""
from __future__ import annotations
import os
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from nes_port_fixture import fixture  # noqa: E402


def run(*args):
    env = dict(os.environ, SDL_AUDIODRIVER='dummy', SDL_VIDEODRIVER='dummy')
    r = subprocess.run([str(a) for a in args], text=True, capture_output=True, env=env)
    if r.returncode:
        raise RuntimeError(' '.join(map(str, args)) + '\n' + r.stdout + r.stderr)
    return r.stdout


def coverage_for(starts, path: Path):
    lines = ['# deepeel nes coverage v1: bank offset flags hits @address ~context']
    for pc in sorted(set(starts)):
        at = pc - 0x8000
        lines.append(f'{at >> 14:02x} {at & 0x3fff:04x} 21 1 @{pc:04x} ~00')
    path.write_text('\n'.join(lines) + '\n')


def build(cli, work, tag, rom, cov, options):
    p = work / tag
    out = run(cli, rom, '--system', 'nes', '--target', 'desktop', '--coverage', cov,
              '--output-prefix', tag, '-o', p, *options)
    b = work / (tag + '_build')
    run('cmake', '-G', 'Ninja', '-S', p / 'host', '-B', b, '-DCMAKE_BUILD_TYPE=Release')
    run('cmake', '--build', b)
    return p, b / (tag + '_host'), out


def main():
    cli, root = sys.argv[1], Path(sys.argv[2])
    root.mkdir(parents=True, exist_ok=True)
    rom, starts = fixture(wait='poll')
    rp, cov = root / 'fixture.nes', root / 'fixture.cov'
    rp.write_bytes(rom)
    coverage_for(starts, cov)
    pf, hf, _ = build(cli, root, 'faithful', rp, cov, [])
    pp, hp, report = build(cli, root, 'port', rp, cov, ['--nes-port'])
    assert 'true port' in report and 'waits' in report, report
    waits = (pp / 'nes_waits.txt').read_text()
    assert '$2002' in waits and 'poll' in waits, waits
    src = (pp / 'src' / 'nes_gen.c').read_text()
    assert 'nes_gen_port_ppu_wr' in src and 'nes_gen_port_ppu_rd' in src and \
        'nes_gen_port_io_wr' in src, 'constant hardware registers not resolved'
    assert 'direct call to translated function' in src, 'subroutine call not direct'
    assert 'portwait:' in src and 'nes_gen_port_wait_request' in src, 'wait not routed to event'
    assert 'budget -=' not in src and 'budget <= 0' not in src, 'cycle budget left in port code'
    # port with --interp is the faithful oracle on the same generated runtime
    outputs = {}
    files = {}
    for tag, exe in (('faithful', hf), ('port', hp)):
        ppm, wav = root / (tag + '.ppm'), root / (tag + '.wav')
        outputs[tag] = run(exe, '--frames', '10', '--ppm', ppm, '--wav', wav)
        files[tag] = (ppm.read_bytes(), wav.read_bytes())
        assert 'out_mismatch=0' in outputs[tag] and 'hit_mismatch=0' in outputs[tag], outputs[tag]
    assert files['port'] == files['faithful'], 'port picture or sound differs'
    interp = run(hp, '--frames', '10', '--interp', '--ppm', root / 'interp.ppm', '--wav', root / 'interp.wav')
    assert (root / 'interp.ppm').read_bytes() == files['faithful'][0]
    assert (root / 'interp.wav').read_bytes() == files['faithful'][1]
    assert len(set(files['port'][0].partition(b'\n255\n')[2])) > 1, 'blank picture'
    # the NMI-driven fixture recognises its self-JMP wait too (generation only)
    rom2, starts2 = fixture(wait='self')
    rp2, cov2 = root / 'self.nes', root / 'self.cov'
    rp2.write_bytes(rom2)
    coverage_for(starts2, cov2)
    p2 = root / 'self'
    run(cli, rp2, '--system', 'nes', '--target', 'desktop', '--coverage', cov2,
        '--nes-port', '--output-prefix', 'self', '-o', p2)
    assert 'self-jmp' in (p2 / 'nes_waits.txt').read_text()
    print('nes port ok')


if __name__ == '__main__':
    main()
