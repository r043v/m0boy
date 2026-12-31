#!/usr/bin/env python3
"""Game Boy true-port mode (--gb-port) end-to-end on a synthetic DMG fixture.

The fixture computes and draws every frame, calls a subroutine and waits for
VBlank.  The port build must keep the faithful build's pictures, sound, WRAM
and run hash, resolve constant registers, split the subroutine into its own C
function with a direct call, carry no cycle accounting and list its waits."""
from __future__ import annotations
import os
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from gb_port_fixture import fixture  # noqa: E402


def run(*args):
    env = dict(os.environ, SDL_AUDIODRIVER='dummy', SDL_VIDEODRIVER='dummy')
    result = subprocess.run([str(a) for a in args], text=True, capture_output=True, env=env)
    if result.returncode:
        raise RuntimeError(' '.join(map(str, args)) + '\n' + result.stdout + result.stderr)
    return result.stdout


def build(project: Path, root: Path, tag: str) -> Path:
    b = root / (tag + '_build')
    run('cmake', '-G', 'Ninja', '-S', project / 'host', '-B', b)
    run('cmake', '--build', b)
    return b / 'gbport_host'


def main():
    cli, work = sys.argv[1], Path(sys.argv[2])
    work.mkdir(parents=True, exist_ok=True)
    rom, starts = fixture(wait='poll')
    # Uncalled blocks exercise both SM83 delay idioms and a false positive
    # (INC C carries another register across laps).
    rom = bytearray(rom)
    for addr, code, offsets in [
        (0x3000, '05 20 fd c9', [0, 1, 3]),
        (0x3010, '1b 7b b2 20 fb c9', [0, 1, 2, 3, 5]),
        (0x3020, '0c 05 20 fc c9', [0, 1, 2, 4]),
    ]:
        data = bytes.fromhex(code)
        rom[addr:addr + len(data)] = data
        starts.extend(addr + i for i in offsets)
    rp = work / 'fixture.gb'
    rp.write_bytes(rom)
    cov = work / 'fixture.cov'
    cov.write_text('# deepeel gb coverage v1: bank offset flags hits @address ~context\n' +
                   ''.join(f'00 {a:04x} 21 1\n' for a in starts))
    projects = {}
    for mode, extra in (('faithful', []), ('port', ['--gb-port'])):
        p = work / mode
        out = run(cli, rp, '--target', 'meta', '--coverage', cov, '--output-prefix', 'gbport',
                  '-o', p, *extra)
        if mode == 'port':
            assert 'true port' in out and 'waits' in out, out
            waits = (p / 'gb_waits.txt').read_text()
            assert ' poll ' in waits, waits
            assert '00 3001 delay8 16 0' in waits and '00 3013 delay16 28 0' in waits, waits
            assert '00 3022 ' not in waits, waits
            off = work / 'disabled'
            run(cli, rp, '--target', 'meta', '--coverage', cov, '--output-prefix', 'gbport',
                '-o', off, '--gb-port', '--no-pattern=delay')
            disabled = (off / 'gb_waits.txt').read_text()
            assert '00 3001 ' not in disabled and '00 3013 ' not in disabled and ' poll ' in disabled, disabled
            src = (p / 'src' / 'gbport_gen.c').read_text()
            assert 'direct call to translated function' in src, 'subroutine call not direct'
            assert 'gbl_ppu_write' in src and 'gbl_apu_write' in src and 'gbl_ppu_read' in src, \
                'constant hardware registers not resolved'
            assert 'CY(' not in src and 'SYNC(gbr.pc)' not in src, 'cycle accounting or generic sync left'
            assert re.search(r'void r0_[0-9a-f]+\(void\) \{\n    ENTER\(\);\n    switch \(gbr.pc\)', src)
        projects[mode] = build(p, work, f'gbport_{mode}')
    outputs = {}
    files = {}
    for mode, exe in projects.items():
        ppm, wav, wram = work / (mode + '.ppm'), work / (mode + '.wav'), work / (mode + '.wram')
        outputs[mode] = run(exe, '--frames', '10', '--dump-frame', '9', ppm, '--wav', wav,
                            '--dump-wram', wram)
        files[mode] = (ppm.read_bytes(), wav.read_bytes(), wram.read_bytes())
    assert files['port'] == files['faithful'], 'port picture, sound or WRAM differs'
    assert re.search(r'run_hash ([0-9a-f]+)', outputs['port']).group(1) == \
        re.search(r'run_hash ([0-9a-f]+)', outputs['faithful']).group(1)
    # the same port binary with --interp is the oracle
    interp = run(projects['port'], '--frames', '10', '--interp')
    assert re.search(r'run_hash ([0-9a-f]+)', interp).group(1) == \
        re.search(r'run_hash ([0-9a-f]+)', outputs['faithful']).group(1)
    looks = sorted(set(files['port'][0].partition(b'\n255\n')[2]))
    assert len(looks) > 1, 'blank picture'
    print('gb port ok')


if __name__ == '__main__':
    main()
