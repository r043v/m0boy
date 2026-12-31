#!/usr/bin/env python3
"""SNES true-port mode (--snes-port) end to end on a synthetic LoROM.

The fixture initialises the PPU, draws a red backdrop, computes in the tail
and idles on a self-branch.  The port build must resolve constant I/O ports,
list its waits and match the faithful build and --interp picture and state."""
from __future__ import annotations
import os
import shutil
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
    # the window is built without SNES_TRACE: the harness alone does not prove it compiles
    if shutil.which('pkg-config') and subprocess.run(['pkg-config', '--exists', 'sdl2']).returncode == 0:
        # the window is the pc target's project; the desktop one holds the harness only
        pc, w = work / (tag + '_pc'), work / (tag + '_window')
        run(cli, '--system', 'snes', rom, '--target', 'pc', '--coverage', cov,
            '--output-prefix', tag, '-o', pc, *options)
        run('cmake', '-G', 'Ninja', '-S', pc, '-B', w, '-DCMAKE_BUILD_TYPE=Release')
        run('cmake', '--build', w)
    return p, b / (tag + '_host'), out


def build_wait_rom():
    """The usual game shape: the main loop waits for a flag the NMI sets, then
    counts; the NMI shows the count as the backdrop colour."""
    rom = bytearray(0x8000)
    main = bytes([
        0x78, 0x18, 0xFB, 0xE2, 0x30,        # SEI, native, SEP #$30
        0x64, 0x10, 0x64, 0x11,              # STZ flag, count
        0xA9, 0x0F, 0x8D, 0x00, 0x21,        # display on
        0xA9, 0x80, 0x8D, 0x00, 0x42,        # NMI on
        0xA5, 0x10, 0xF0, 0xFC,              # wait: LDA flag / BEQ wait
        0x64, 0x10, 0xE6, 0x11,              # STZ flag / INC count
        0x80, 0xF6,                          # BRA wait
    ])
    nmi = bytes([
        0x48,                                # PHA
        0x9C, 0x21, 0x21,                    # STZ $2121
        0xA5, 0x11, 0x8D, 0x22, 0x21,        # colour = count
        0x9C, 0x22, 0x21,
        0xE6, 0x10,                          # INC flag
        0xAD, 0x10, 0x42,                    # LDA $4210
        0x68, 0x40,                          # PLA, RTI
    ])
    rom[:len(main)] = main
    rom[0x100:0x100 + len(nmi)] = nmi
    rom[0x7FC0:0x7FD5] = b"PORT WAIT".ljust(21)
    rom[0x7FD5:0x7FDA] = bytes([0x20, 0x00, 0x05, 0x00, 0x01])
    rom[0x7FDC:0x7FE0] = bytes([0xFF, 0xFF, 0x00, 0x00])
    rom[0x7FEA:0x7FEC] = bytes([0x00, 0x81])
    rom[0x7FFC:0x7FFE] = bytes([0x00, 0x80])
    return bytes(rom)


def wait_loop(cli, root):
    root.mkdir(parents=True, exist_ok=True)
    rom = root / 'wait.sfc'
    rom.write_bytes(build_wait_rom())
    seed = root / 'seed'
    run(cli, '--system', 'snes', rom, '--target', 'desktop', '--nes-interp',
        '--output-prefix', 'seed', '-o', seed)
    sb = root / 'seed_b'
    run('cmake', '-G', 'Ninja', '-S', seed / 'host', '-B', sb, '-DCMAKE_BUILD_TYPE=Release')
    run('cmake', '--build', sb)
    cov = root / 'wait.cov'
    run(sb / 'seed_host', rom, '--frames', '40', '--interp', '--coverage', cov)
    pp, hp, report = build(cli, root, 'port', rom, cov, ['--snes-port'])
    assert 'wait_event' in (pp / 'snes_waits.txt').read_text()
    assert 'SNES_PORT_WAIT' in (pp / 'src' / 'snes_gen.c').read_text(), 'wait loop not recognised'
    for tag, body in [('ram', [0xad, 0x10, 0x00]), ('status', [0xad, 0x10, 0x42]),
                      ('mailbox', [0xad, 0x40, 0x21]), ('toggle', [0x49, 1])]:
        data = bytearray(rom.read_bytes())
        data[:len(body) + 2] = bytes(body + [0xf0, 254 - len(body)])
        variant = root / (tag + '.sfc')
        variant.write_bytes(data)
        heads = root / (tag + '.cov')
        heads.write_text(cov.read_text().splitlines()[0] + '\n' + ''.join(
            f'00 {i:04x} 21 5 @{0x8000+i:06x} ~300000000\n' for i in [0, len(body)]))
        project = root / tag
        run(cli, '--system', 'snes', variant, '--target', 'desktop', '--snes-port',
            '--coverage', heads, '-o', project)
        assert ('wait_event' in (project / 'snes_waits.txt').read_text()) == (tag == 'ram')
    run(sb / 'seed_host', rom, '--frames', '40', '--interp', '--capture', root / 'interp.ppm')
    run(hp, rom, '--frames', '40', '--capture', root / 'port.ppm')
    a, b = (root / 'interp.ppm').read_bytes(), (root / 'port.ppm').read_bytes()
    assert a == b, 'the port and the interpreter show a different count'
    assert any(a[-3:]), 'the NMI never ran'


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
    assert 'budget -=' not in src and 'budget <= 0' not in src, 'cycle budget left in port code'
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
    wait_loop(cli, root / 'wait')
    print('snes port ok')


if __name__ == '__main__':
    main()
