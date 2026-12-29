#!/usr/bin/env python3
"""Generate a synthetic LoROM and compare precise and fast code with the interpreter."""
import pathlib
import re
import subprocess
import sys
import tempfile


def run(*args):
    return subprocess.check_output([str(a) for a in args], text=True, stderr=subprocess.STDOUT)


def stable(text):
    """The state summary without the two fields that depend on exact cycle
    accounting (the interpreter and the region dispatcher round the idle
    spin differently by one or two cycles)."""
    return re.sub(r"run_hash=[0-9a-f]+ ", "", re.sub(r"cycles=\d+ ", "", text))


# The program's tail exercises what the region code only runs in the fast
# mode: the long forms and an open-bus read inside a region (the precise
# mode leaves before both).  A wrong long read or a stale open-bus value
# repaints the backdrop blue.
_tail = bytes([
    0xc2, 0x20,                    # REP #$20: 16-bit accumulator
    0xa2, 0x00, 0x00,              # LDX #$0000
    0xbf, 0x00, 0x80, 0x00,        # LDA $008000,X: $105C (the bank's first bytes)
    0x8f, 0x00, 0x20, 0x7e,        # STA $7E2000: the long store into WRAM
    0xaf, 0x00, 0x20, 0x7e,        # LDA $7E2000: read back
    0xc9, 0x5c, 0x10,              # CMP #$105C
    0xe2, 0x20,                    # SEP #$20: 8-bit accumulator
    0xd0, 0x0d,                    # BNE fail (at $807F)
    0xad, 0x01, 0x42,              # LDA $4201: open bus returns the last fetch, $42
    0xc9, 0x42,                    # CMP #$42
    0xf0, 0x15,                    # BEQ ok (the idle loop at $808E)
    0x4c, 0x7f, 0x80,              # JMP fail
    0xea, 0xea, 0xea,              # pad up to $807F
    0xa9, 0x00, 0x8d, 0x21, 0x21,  # fail: CGADD = 0
    0xa9, 0x00, 0x8d, 0x22, 0x21,  # CGDATA low
    0xa9, 0x7c, 0x8d, 0x22, 0x21,  # CGDATA high: blue
    0x80, 0xfe,                    # ok: the idle loop
])

_program = bytes([
    0x18, 0xfb, 0xc2, 0x20,       # native mode, 16-bit accumulator
    0xa9, 0x04, 0x01, 0x8d, 0x20, 0x01,  # store $0104
    0x4e, 0x20, 0x01,             # shift memory
    0xc2, 0x10, 0xa9, 0x01, 0x00, # 16-bit indexes, move two bytes
    0xa2, 0x00, 0x80, 0xa0, 0x26, 0x01, 0x54, 0x7e, 0x00,
    0x4b, 0xab, 0xe2, 0x20,       # DBR = mirrored I/O bank; A is 8-bit
    0xa9, 0x00, 0x8d, 0x21, 0x21,  # CGADD = 0
    0xa9, 0x1f, 0x8d, 0x22, 0x21,  # red, low byte
    0xa9, 0x00, 0x8d, 0x22, 0x21,  # high byte
    0xa9, 0x0f, 0x8d, 0x00, 0x21,  # display enabled, full brightness
    0xa9, 0x53, 0x8d, 0x23, 0x01,  # WRAM mirror
    0xa9, 0x01, 0x8d, 0x16, 0x40,  # strobe controller
    0xa9, 0x00, 0x8d, 0x16, 0x40,
    0xad, 0x16, 0x40, 0x29, 0x01, 0x8d, 0x24, 0x01,  # save B
])


def build_rom():
    """The synthetic LoROM: backdrop red, the long forms and an open-bus
    read in the tail, the mirrored bank's JML."""
    rom = bytearray([0xea] * 0x8000)
    # Jump to the mirrored bank, set the backdrop red, update WRAM, then run
    # the tail.
    rom[0:4] = bytes([0x5c, 0x10, 0x80, 0x80])
    rom[0x10:0x10 + len(_program)] = _program
    rom[0x10 + len(_program):0x10 + len(_program) + len(_tail)] = _tail
    assert rom[0x7f] == _tail[0x7f - 0x5a] == 0xa9  # the fail block sits at $807F
    rom[0x7fd5] = 0x20
    rom[0x7ffc:0x7ffe] = bytes([0x00, 0x80])
    return bytes(rom)


def build_timing_rom():
    """A counting loop under HDMA: what the interpreter does per bus cycle
    (DRAM refresh, HDMA start, APU port and $4212 sampling) moves the count
    that recompiled code leaves in WRAM, so it has to match to the cycle."""
    rom = bytearray([0xea] * 0x8000)
    code = bytes([
        0x18, 0xfb, 0xe2, 0x30,        # native mode, 8-bit A/X/Y
        0xa9, 0x0f, 0x8d, 0x00, 0x21,  # display on
        0x9c, 0x00, 0x43,              # HDMA channel 0: one byte per line
        0x9c, 0x01, 0x43,              # to $2100
        0x9c, 0x02, 0x43,              # from $00:8100
        0xa9, 0x81, 0x8d, 0x03, 0x43,
        0x9c, 0x04, 0x43,
        0xa9, 0x01, 0x8d, 0x0c, 0x42,  # enable
        # loop at $801f
        0xc2, 0x20, 0xe6, 0x10,        # 16-bit INC $10
        0xe2, 0x20,
        0xad, 0x12, 0x42, 0x65, 0x12, 0x85, 0x12,  # sum $4212
        0xcd, 0x40, 0x21,              # CMP $2140: an APU port
        0x65, 0x13, 0x85, 0x13,
        0x80, 0xea,                    # BRA loop
    ])
    rom[0:len(code)] = code
    assert rom[0x1f:0x21] == bytes([0xc2, 0x20])
    rom[0x100:0x105] = bytes([0x20, 0x0f, 0x20, 0x07, 0x00])
    rom[0x7fd5] = 0x20
    rom[0x7ffc:0x7ffe] = bytes([0x00, 0x80])
    return bytes(rom)


def build_modes_rom():
    """XCE both ways, one routine decoded with 16- then 8-bit A at the same PC,
    JSL/RTL, PLB, and an indexed long read that crosses $80FFFF."""
    rom = bytearray([0xea] * 0x8000)
    code = bytes([
        0x78, 0x18, 0xfb, 0xc2, 0x30,        # SEI, native mode, REP #$30
        0x20, 0x80, 0x80, 0x8d, 0x10, 0x00,  # JSR $8080: LDA #$EA01
        0xe2, 0x20,                          # SEP #$20
        0x20, 0x80, 0x80, 0x8d, 0x12, 0x00,  # JSR $8080: LDA #$01, NOP
        0x22, 0x90, 0x80, 0x80, 0x8d, 0x13, 0x00,   # JSL $808090
        0xa9, 0x80, 0x48, 0xab,              # DBR = $80
        0xad, 0x00, 0x80, 0x8d, 0x14, 0x00,  # LDA $8000
        0xa9, 0x5a, 0x8d, 0x00, 0x00,        # a marker at $81:0000 (WRAM mirror)
        0xa2, 0x01, 0x00,                    # LDX #$0001
        0xbf, 0xff, 0xff, 0x80, 0x8d, 0x15, 0x00,   # LDA $80FFFF,X
        0x38, 0xfb, 0xa9, 0x33, 0x8d, 0x16, 0x00,   # emulation mode
        0x18, 0xfb, 0xe2, 0x30, 0x8d, 0x17, 0x00,   # native again
        0x80, 0xfe,                          # BRA self
    ])
    rom[0:len(code)] = code
    rom[0x80:0x84] = bytes([0xa9, 0x01, 0xea, 0x60])
    rom[0x90:0x93] = bytes([0xa9, 0x77, 0x6b])
    rom[0x7fd5] = 0x20
    rom[0x7ffc:0x7ffe] = bytes([0x00, 0x80])
    return bytes(rom)


def check_modes(cli, root):
    image = root / 'modes.sfc'
    image.write_bytes(build_modes_rom())
    seed = root / 'modes-seed'
    run(cli, '--system', 'snes', image, '--target', 'desktop', '--output-prefix', 'modes', '-o', seed, '--nes-interp')
    run('cmake', '-G', 'Ninja', '-S', seed / 'host', '-B', root / 'modes-seed-build')
    run('cmake', '--build', root / 'modes-seed-build')
    cov = root / 'modes.cov'
    run(root / 'modes-seed-build' / 'modes_host', '--frames', '2', '--interp', '--coverage', cov)
    project = root / 'modes-project'
    run(cli, '--system', 'snes', image, '--target', 'desktop', '--output-prefix', 'modes', '-o', project,
        '--meta-precise', '--coverage', cov)
    run('cmake', '-G', 'Ninja', '-S', project / 'host', '-B', root / 'modes-build')
    run('cmake', '--build', root / 'modes-build')
    host = root / 'modes-build' / 'modes_host'
    native = run(host, '--frames', '2')
    interp = run(host, '--frames', '2', '--interp')
    if native != interp:
        raise AssertionError(f'modes: native: {native}interpreter: {interp}')


def main():
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        image = root / 'fixture.sfc'
        image.write_bytes(build_rom())
        program_bytes = len(_program)
        # An interpreter-only project records the deepeel v1 coverage the
        # recompiled project reads directly (no static recompiler walk).
        seed_project = root / 'seed'
        run(sys.argv[1], '--system', 'snes', image, '--target', 'desktop',
            '--output-prefix', 'seed', '-o', seed_project, '--nes-interp')
        run('cmake', '-G', 'Ninja', '-S', seed_project / 'host', '-B', root / 'seed-build')
        run('cmake', '--build', root / 'seed-build')
        seed_host = root / 'seed-build' / 'seed_host'
        seed_cov = root / 'seed.cov'
        run(seed_host, '--frames', '2', '--interp', '--coverage', seed_cov)
        seed_text = seed_cov.read_text()
        if not seed_text.startswith('# deepeel snes coverage v1') or '~' not in seed_text or '@' not in seed_text:
            raise AssertionError('seed coverage is not deepeel v1 with tokens')
        project = root / 'project'
        report = run(sys.argv[1], '--system', 'snes', image, '--target', 'desktop',
                     '--output-prefix', 'synth', '-o', project, '--meta-precise', '--coverage', seed_cov)
        if 'instructions:' not in report:
            raise AssertionError(report)
        code = (project / 'src' / 'snes_gen.c').read_text()
        if '808010' not in code.lower():
            raise AssertionError('mirrored bank was not recompiled')
        run('cmake', '-G', 'Ninja', '-S', project / 'host', '-B', root / 'build')
        run('cmake', '--build', root / 'build')
        host = root / 'build' / 'synth_host'
        capture = root / 'screen.ppm'
        native = run(host, '--frames', '2', '--capture', capture)
        interp = run(host, '--frames', '2', '--interp')
        if native != interp or 'k=80' not in native:
            raise AssertionError(f'native: {native}interpreter: {interp}')
        header = b'P6\n256 224\n255\n'
        ppm = capture.read_bytes()
        if ppm != header + bytes([255, 0, 0]) * (256 * 224):
            raise AssertionError('unexpected backdrop capture')
        check_modes(sys.argv[1], root)
        script = root / 'input.txt'
        script.write_text('0 b\n')
        scripted = run(host, '--frames', '2', '--input', script)
        scripted_interp = run(host, '--frames', '2', '--input', script, '--interp')
        if scripted != scripted_interp or scripted == native:
            raise AssertionError(f'input native: {scripted}interpreter: {scripted_interp}')

        # The fast mode compiles what the precise mode leaves: the long forms and
        # the open-bus read must stay identical to the interpreter there too.
        fast_project = root / 'fast-project'
        run(sys.argv[1], '--system', 'snes', image, '--target', 'desktop',
            '--output-prefix', 'fast', '-o', fast_project, '--coverage', seed_cov)
        fast_code = (fast_project / 'src' / 'snes_gen.c').read_text()
        if 'rd24' not in fast_code.lower():
            raise AssertionError('the long forms were not recompiled in the fast mode')
        run('cmake', '-G', 'Ninja', '-S', fast_project / 'host', '-B', root / 'fast-build')
        run('cmake', '--build', root / 'fast-build')
        fast_host = root / 'fast-build' / 'fast_host'
        fast_native = run(fast_host, '--frames', '2', '--capture', root / 'fast.ppm')
        fast_interp = run(fast_host, '--frames', '2', '--interp')
        if fast_native != fast_interp:
            raise AssertionError(f'fast native: {fast_native}interpreter: {fast_interp}')
        if (root / 'fast.ppm').read_bytes() != header + bytes([255, 0, 0]) * (256 * 224):
            raise AssertionError('unexpected fast-mode backdrop capture')

        # The generated STP must leave the same bus and sleep state as the interpreter.
        stop_rom = bytearray(build_rom())
        stop_rom[0x10 + program_bytes + len(_tail) - 2] = 0xdb
        image_path = root / 'stop.sfc'
        image_path.write_bytes(stop_rom)
        stop_project = root / 'stop-project'
        run(sys.argv[1], '--system', 'snes', image_path, '--target', 'desktop',
            '--output-prefix', 'stop', '-o', stop_project, '--meta-precise', '--coverage', seed_cov)
        run('cmake', '-G', 'Ninja', '-S', stop_project / 'host', '-B', root / 'stop-build')
        run('cmake', '--build', root / 'stop-build')
        stop_host = root / 'stop-build' / 'stop_host'
        native = run(stop_host, '--frames', '2')
        interp = run(stop_host, '--frames', '2', '--interp')
        if native != interp:
            raise AssertionError(f'STP native: {native}interpreter: {interp}')

        # The coverage records the context each instruction ran under, from the
        # live registers: after PLB the tail runs with the data bank at $80.
        profile = root / 'coverage.txt'
        run(host, '--frames', '2', '--interp', '--coverage', profile)
        profile_text = profile.read_text()
        rows = [line for line in profile_text.splitlines() if line and not line.startswith('#')]
        if not profile_text.startswith('# deepeel snes coverage v1') or \
           not any('@80808e' in line and '~0100008080' in line for line in rows):
            raise AssertionError('coverage context of $80:808E missing or not v1')

        # The explorer plays the card in the generated host: same seed, same
        # profile, with the tail's addresses in it.
        explored = []
        for name in ('explore-a.txt', 'explore-b.txt'):
            run(host, '--explore', '600', '--random', '3', '--coverage', root / name)
            explored.append((root / name).read_text())
        if explored[0] != explored[1] or ' @80808e ' not in explored[0]:
            raise AssertionError('exploration is not reproducible or missed the program')

        # The ROM trace changes nothing in the run, and records every frame, the
        # instruction bytes and the data reads.
        trace = root / 'trace.rt'
        traced = run(host, '--frames', '2', '--rom-trace-out', trace)
        plain = run(host, '--frames', '2', '--interp')
        if traced != plain:
            raise AssertionError(f'traced: {traced}interpreter: {plain}')
        header, _, body = trace.read_bytes().partition(b'\n')
        frames, kinds, value, shift = 0, set(), 0, 0
        for byte in body:
            value |= (byte & 0x7f) << shift
            shift += 7
            if byte & 0x80:
                continue
            if value:
                kinds.add((value - 1) & 3)
            else:
                frames += 1
            value, shift = 0, 0
        if not header.startswith(b'm0boy.romtrace.v2 32768 ') or frames != 2 or not {0, 1} <= kinds:
            raise AssertionError(f'ROM trace: {header} {frames} frames, token types {kinds}')

        # The coverage file is the only extra source: a target the reset walk
        # never reaches is compiled only when its context is in the profile,
        # and a code budget cuts the instances beyond its limit.
        swept_rom = bytearray(build_rom())
        swept_rom[0x1000:0x1003] = bytes([0x20, 0x00, 0x91])      # JSR $9100
        swept_rom[0x1100:0x1103] = bytes([0xa9, 0x01, 0x60])      # LDA #1, RTS
        swept_image = root / 'swept.sfc'
        swept_image.write_bytes(swept_rom)
        extra_cov = root / 'extra.cov'
        # K=$80, DBR=$00, D=$0000, M/X/E = 0/0/0 (the reset context after SEP/REP).
        # ROM offset of $80:9100 on the 32 KiB LoROM is $1100.  The budget keeps
    # the hottest instances first, so this one must survive the cut.
        extra_cov.write_text('# deepeel snes coverage v1 (test): bank offset flags hits @address ~context\n'
                             '00 1100 23 100000 @809100 ~0000000080\n')
        swept_seed = root / 'swept-seed.cov'
        seed_host_swept = root / 'swept-seed-build' / 'seed_host'
        swept_seed_dir = root / 'swept-seed'
        run(sys.argv[1], '--system', 'snes', swept_image, '--target', 'desktop',
            '--output-prefix', 'seed', '-o', swept_seed_dir, '--nes-interp')
        run('cmake', '-G', 'Ninja', '-S', swept_seed_dir / 'host', '-B', root / 'swept-seed-build')
        run('cmake', '--build', root / 'swept-seed-build')
        run(seed_host_swept, '--frames', '2', '--interp', '--coverage', swept_seed)
        for name, extra in (('plain', []), ('profiled', ['--coverage', swept_seed, '--coverage', extra_cov]),
                            ('cut', ['--coverage', swept_seed, '--coverage', extra_cov, '--meta-code-budget', '240'])):
            out = root / f'{name}-project'
            report = run(sys.argv[1], '--system', 'snes', swept_image, '--target', 'desktop',
                         '--output-prefix', name, '-o', out, '--meta-precise', *extra)
            generated = (out / 'src' / 'snes_gen.c').read_text().lower()
            if ('0x809100' in generated) != (name != 'plain'):
                raise AssertionError(f'{name}: coverage target in the code: {report}')
            count = int(re.search(r'instructions:\s+(\d+) compiled', report).group(1))
            if name == 'profiled':
                full_count = count
            if name == 'cut' and count >= full_count:
                raise AssertionError(f'code budget: {report}')
            if name == 'profiled':
                run('cmake', '-G', 'Ninja', '-S', out / 'host', '-B', root / 'profiled-build')
                run('cmake', '--build', root / 'profiled-build')
                profiled_host = root / 'profiled-build' / 'profiled_host'
                native = run(profiled_host, '--frames', '2')
                plain = run(profiled_host, '--frames', '2', '--interp')
                if native != plain:
                    raise AssertionError(f'profiled native: {native}interpreter: {plain}')

        # COP and BRK in the native mode take the native vectors in the recompiled
        # code as in the interpreter.  The data bank goes back to 0 first: the
        # generator entered the program with it, so the recompiled region runs.
        soft_rom = bytearray(build_rom())
        idle = 0x10 + program_bytes + len(_tail) - 2
        soft_rom[idle:idle + 3] = bytes([0x4c, 0x00, 0x81])        # JMP $8100
        soft_rom[0x100:0x10a] = bytes([0xa9, 0x00, 0x48, 0xab,    # LDA #0, PHA, PLB
                                      0x02, 0x00, 0x00, 0x00,    # COP, BRK
                                      0x80, 0xfe])
        soft_rom[0x120:0x123] = bytes([0xe6, 0x30, 0x40])          # INC $30, RTI
        soft_rom[0x128:0x12b] = bytes([0xe6, 0x31, 0x40])          # INC $31, RTI
        soft_rom[0x7fe4:0x7fe8] = bytes([0x20, 0x81, 0x28, 0x81])  # native COP, BRK
        image_path = root / 'soft.sfc'
        image_path.write_bytes(soft_rom)
        soft_seed_dir = root / 'soft-seed'
        run(sys.argv[1], '--system', 'snes', image_path, '--target', 'desktop',
            '--output-prefix', 'seed', '-o', soft_seed_dir, '--nes-interp')
        run('cmake', '-G', 'Ninja', '-S', soft_seed_dir / 'host', '-B', root / 'soft-seed-build')
        run('cmake', '--build', root / 'soft-seed-build')
        soft_seed = root / 'soft-seed.cov'
        run(root / 'soft-seed-build' / 'seed_host', '--frames', '2', '--interp', '--coverage', soft_seed)
        soft_project = root / 'soft-project'
        run(sys.argv[1], '--system', 'snes', image_path, '--target', 'desktop',
            '--output-prefix', 'soft', '-o', soft_project, '--meta-precise', '--coverage', soft_seed)
        run('cmake', '-G', 'Ninja', '-S', soft_project / 'host', '-B', root / 'soft-build')
        run('cmake', '--build', root / 'soft-build')
        soft_host = root / 'soft-build' / 'soft_host'
        native = run(soft_host, '--frames', '2')
        interp = run(soft_host, '--frames', '2', '--interp')
        if native != interp or 'pc=8108' not in native:
            raise AssertionError(f'COP/BRK native: {native}interpreter: {interp}')

        # Recompiled code must see the interpreter's per-bus-cycle events (DRAM
        # refresh, HDMA, I/O sampling) at the same cycle.
        timing_image = root / 'timing.sfc'
        timing_image.write_bytes(build_timing_rom())
        timing_seed_dir = root / 'timing-seed'
        run(sys.argv[1], '--system', 'snes', timing_image, '--target', 'desktop',
            '--output-prefix', 'seed', '-o', timing_seed_dir, '--nes-interp')
        run('cmake', '-G', 'Ninja', '-S', timing_seed_dir / 'host', '-B', root / 'timing-seed-build')
        run('cmake', '--build', root / 'timing-seed-build')
        timing_seed = root / 'timing-seed.cov'
        run(root / 'timing-seed-build' / 'seed_host', '--frames', '30', '--interp', '--coverage', timing_seed)
        for timing_mode, timing_extra in (('precise', ['--meta-precise']), ('fast', [])):
            timing_project = root / f'timing-{timing_mode}'
            run(sys.argv[1], '--system', 'snes', timing_image, '--target', 'desktop',
                '--output-prefix', f'timing_{timing_mode}', '-o', timing_project,
                '--coverage', timing_seed, *timing_extra)
            if '801f' not in (timing_project / 'src' / 'snes_gen.c').read_text().lower():
                raise AssertionError(f'timing loop was not recompiled ({timing_mode})')
            timing_build = root / f'timing-{timing_mode}-build'
            run('cmake', '-G', 'Ninja', '-S', timing_project / 'host', '-B', timing_build)
            run('cmake', '--build', timing_build)
            timing_host = timing_build / f'timing_{timing_mode}_host'
            native = run(timing_host, '--frames', '30')
            interp = run(timing_host, '--frames', '30', '--interp')
            if native != interp:
                raise AssertionError(f'timing {timing_mode} native: {native}interpreter: {interp}')


if __name__ == '__main__':
    main()
