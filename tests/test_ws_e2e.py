#!/usr/bin/env python3
"""WonderSwan / WonderSwan Color V30MZ recompiler end to end.

The synthetic cartridge (tests/ws_fixture.py) boots from its footer far
jump, exercises the V30MZ instruction groups, flags, stack, calls, software
interrupts, division faults, strings, I/O, a VBlank IRQ handler and a
waiting loop, and evolves the screen.  The generated native project's
desktop harness must print the same image/state fingerprints as the
interpreter project and its --interp oracle, with the same RAM dump; the
native path must really skip the waiting loop (far fewer host steps)."""
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from ws_fixture import fixture  # noqa: E402


def run(*args, **kw):
    result = subprocess.run([str(a) for a in args], text=True, capture_output=True, **kw)
    if result.returncode:
        raise RuntimeError(' '.join(map(str, args)) + '\n' + result.stdout + result.stderr)
    return result.stdout


def summary(out):
    m = re.search(r'frames=(\d+) pc=\S+ run_hash=([0-9a-f]+) state_hash=([0-9a-f]+) steps=(\d+)', out)
    assert m, out
    return int(m.group(1)), m.group(2), m.group(3), int(m.group(4))


def build_host(project, build):
    run('cmake', '-G', 'Ninja', '-S', project / 'host', '-B', build)
    run('cmake', '--build', build)
    exes = [p for p in build.iterdir() if p.is_file() and os.access(p, os.X_OK)]
    assert len(exes) == 1, exes
    return exes[0]


def exe_of(build):
    return next(p.name for p in build.iterdir() if p.is_file() and os.access(p, os.X_OK))


def one(cli, root, rom, starts, tag, color=False):
    # The interpreter project first: it records its own missed heads in
    # deepeel coverage v1 (flags 1|32 with the @ and ~ tokens).  m0recomp
    # then translates exactly those heads; no head comes from a fixture list
    # or from a static walk.
    interp_project = root / f'{tag}_interp'
    run(cli, '--system', 'ws', rom, '--target', 'desktop', '--interp',
        '--output-prefix', tag + 'i', '-o', interp_project)
    ihost = build_host(interp_project, root / f'{tag}_interp_build')
    cov = root / f'{tag}.cov'
    if cov.exists():
        cov.unlink()
    env = dict(os.environ, M0_COVERAGE=str(cov))
    run(ihost, '--frames', 10, env=env)
    assert cov.exists() and cov.read_text().startswith('# deepeel ws coverage v1'), cov

    project = root / f'{tag}_native'
    report = run(cli, '--system', 'ws', rom, '--target', 'desktop', '--coverage', cov,
                 '--output-prefix', tag, '-o', project)
    assert 'translated' in report and 'interpreter' in report, report
    translated = int(re.search(r'instructions:\s+(\d+) translated', report).group(1))
    assert translated > 300, report
    host = build_host(project, root / f'{tag}_native_build')

    # without a profile m0recomp runs no static analysis: the project is an
    # interpreter and must end on the same fingerprints
    plain_project = root / f'{tag}_plain'
    run(cli, '--system', 'ws', rom, '--target', 'desktop', '--output-prefix', tag + 'p', '-o', plain_project)
    phost = build_host(plain_project, root / f'{tag}_plain_build')

    shot_n, shot_i = root / f'{tag}_n.ppm', root / f'{tag}_i.ppm'
    ram_n, ram_i = root / f'{tag}_n.ram', root / f'{tag}_i.ram'
    out_n = run(host, '--frames', 10, '--ppm', shot_n, '--ram-dump', ram_n)
    out_i = run(ihost, '--frames', 10, '--ppm', shot_i, '--ram-dump', ram_i)
    fn = summary(out_n); fi = summary(out_i)
    assert fn[0] == fi[0] == 10, (out_n, out_i)
    assert fn[1] == fi[1] and fn[2] == fi[2], (out_n, out_i)
    assert shot_n.read_bytes() == shot_i.read_bytes(), 'picture differs'
    assert ram_n.read_bytes() == ram_i.read_bytes(), 'RAM differs'
    assert len({b for b in shot_n.read_bytes().partition(b'\n255\n')[2]}) > 1, 'blank screen'
    # the same native binary with --interp is the oracle
    out_ni = run(host, '--frames', 10, '--interp')
    assert summary(out_ni)[1:3] == fi[1:3], (out_ni, out_i)
    # no profile: same output; the handlers and the rest are interpreted as needed
    out_p = run(phost, '--frames', 10, '--ram-dump', root / f'{tag}_p.ram')
    assert summary(out_p)[1:3] == fi[1:3], (out_p, out_i)
    assert (root / f'{tag}_p.ram').read_bytes() == ram_i.read_bytes(), 'RAM differs (no profile)'
    # the wait loop is skipped: native needs far fewer host calls than the
    # instruction-per-call interpreter (the interpreter project's steps are
    # counted by the generated harness, so compare the ratio on the same code)
    assert fn[3] * 10 < fi[3], (fn[3], fi[3])

    # state round trip: 5 frames saved, then 5 more loaded = 10 straight
    state = root / f'{tag}.state'
    run(host, '--frames', 5, '--save-state', state)
    out_load = run(host, '--frames', 5, '--load-state', state)
    assert summary(out_load)[1:3] == fn[1:3], (out_load, out_n)
    return fn[1], fn[2]


def main():
    cli = sys.argv[1]
    root = Path(sys.argv[2] if len(sys.argv) > 2 else tempfile.mkdtemp(prefix='ws_e2e_'))
    root.mkdir(parents=True, exist_ok=True)
    mono = root / 'fixture.ws'
    rom, starts, _ = fixture(color=False)
    mono.write_bytes(rom)
    color = root / 'fixture_color.wsc'
    crom, cstarts, _ = fixture(color=True)
    color.write_bytes(crom)

    # the checkout harness is the interpreter reference (mono default)
    checkout = Path(cli).resolve().parent / 'ws_host'
    if checkout.exists():
        run(checkout, mono, root / 'ref.pgm', 10, '--ram-dump', root / 'ref.ram')
        # generated projects boot identically to the PC window (color model and
        # BizHawk start IO); the architecture is exercised above either way.
    run_mono, hash_mono = one(cli, root, mono, starts, 'mono')
    run_color, hash_color = one(cli, root, color, cstarts, 'color', color=True)
    # with a VBlank handler that changes the sound: the interrupt lands inside
    # the wait loop, whose skip must not trust the condition read before it
    for tag, is_color in (('avmono', False), ('avcolor', True)):
        rom_av, av_starts, _ = fixture(color=is_color, av=True, pad=tag == 'avmono')
        cart = root / (tag + ('.wsc' if is_color else '.ws'))
        cart.write_bytes(rom_av)
        one(cli, root, cart, av_starts, tag, color=is_color)
    # a main loop asleep in HLT, woken by two interrupt sources
    for tag, is_color in (('halt', False), ('haltcolor', True)):
        cart = root / (tag + ('.wsc' if is_color else '.ws'))
        cart.write_bytes(fixture(color=is_color, halt=True)[0])
        one(cli, root, cart, None, tag, color=is_color)
    # the optional port mode: constant ports are direct register accesses and the
    # region goes on after a quiet one; no clock is counted, so the machine
    # state differs (line phase) while the picture matches, and the work RAM of
    # the cartridge that ends in a wait.  The
    # sound is compared by ear in deepeel's ws_recomp_proof.  It uses the
    # interpreter coverage recorded by one()
    for tag, is_color, digest in (('mono', False, (run_mono, hash_mono)), ('avmono', False, None),
                                  ('avcolor', True, None)):
        cart = root / (('fixture' if tag == 'mono' else tag) + ('.wsc' if is_color else '.ws'))
        port_project = root / f'{tag}_port'
        out_report = run(cli, '--system', 'ws', cart, '--target', 'desktop', '--coverage', root / f'{tag}.cov',
                         '--ws-port', '--output-prefix', 'port', '-o', port_project)
        assert 'port regions' in out_report and 'waits skipped' in out_report, out_report
        assert (port_project / 'ws_waits.txt').exists()
        port_gen = (port_project / 'src' / 'ws_gen.c').read_text()
        assert 'ws_gen_port_out_const' in port_gen and 'ws_gen_port_in_const' in port_gen, \
            'constant ports not resolved to native calls'
        phost = build_host(port_project, root / f'{tag}_port_build')
        out_port = run(phost, '--frames', 10, '--ppm', root / f'{tag}_port.ppm', '--ram-dump', root / f'{tag}_port.ram')
        out_ref = run(phost, '--frames', 10, '--interp')
        assert summary(out_port)[1] == summary(out_ref)[1], (out_port, out_ref)
        if digest:
            assert summary(out_port)[1] == digest[0], (out_port, digest)
        assert (root / f'{tag}_port.ppm').read_bytes() == (root / f'{tag}_n.ppm').read_bytes(), 'port picture differs'
        if tag == 'avmono':
            keys, schedule = root / 'keys', root / 'schedule'
            keys.write_text('04\n20\n' * 5)
            args = [phost, '--input', keys, '--legacy-cygne']
            run(*args, '--interp', '--frames', 10, '--pad-record', schedule, '--pad-reads', root / 'reads')
            expected = (root / 'reads').read_bytes()
            assert len(set(expected)) >= 3, expected
            run(*args, '--frames', 20, '--pad-replay', schedule, '--pad-reads', root / 'replay')
            assert (root / 'replay').read_bytes() == expected
            lines = schedule.read_text().splitlines()
            marker, frame, pc, mask, active = lines[0].split()
            assert (marker, frame, mask, active) == ('I', '0', 'c0', '80'), lines[0]
            # Pre-marker schedules must still work.
            schedule.write_text('\n'.join(lines[1:]) + '\n')
            run(*args, '--frames', 20, '--pad-replay', schedule)
            for bad in (f'I 0 {pc} {mask} 40', f'I 0 {pc} 0 0', f'I 0 0 {mask} 0'):
                schedule.write_text(bad + '\nE 0 0\n')
                result = subprocess.run([*args, '--pad-replay', schedule], capture_output=True)
                assert result.returncode == 2 and b'pad IRQ:' in result.stderr, result
            for broken in (lines[:-1], [lines[0], lines[1][:-2] + '10', *lines[2:]]):
                schedule.write_text('\n'.join(broken) + '\n')
                assert subprocess.run([*args, '--pad-replay', schedule], capture_output=True).returncode == 2
        if tag == 'mono':
            keys, schedule = root / 'mono.keys', root / 'mono.schedule'
            keys.write_text('04\n' * 10)
            args = [phost, '--input', keys, '--legacy-cygne']
            run(*args, '--interp', '--frames', 10, '--pad-record', schedule)
            marker, frame, pc, mask, active = schedule.read_text().splitlines()[0].split()
            assert (marker, frame, mask, active) == ('I', '0', '40', '0')
            # Isolate the first interrupt boundary with and without VBlank.
            for target, pending in ((0, 0), (1, 0x40)):
                schedule.write_text(f'I {target} {pc} {mask} {pending:x}\nE 0 0\n')
                run(*args, '--frames', 20, '--pad-replay', schedule)
        if tag != 'mono':
            continue  # their main loop runs free: the laps done by frame 10 depend on the clocks
        # below SP (1F00) lie the frames of interrupts taken at other instructions
        live = [bytearray((root / f'{tag}_{side}.ram').read_bytes()) for side in ('port', 'n')]
        for ram in live:
            ram[0x1E00:0x1F00] = bytes(0x100)
        assert live[0] == live[1], 'port RAM differs'
    # the port sleeping in HLT: same picture and counters as the faithful
    # build, and a state saved during the sleep resumes the same run
    for tag, is_color in (('halt', False), ('haltcolor', True)):
        cart = root / (tag + ('.wsc' if is_color else '.ws'))
        project = root / f'{tag}_port'
        run(cli, '--system', 'ws', cart, '--target', 'desktop', '--coverage', root / f'{tag}.cov',
            '--ws-port', '--output-prefix', 'port', '-o', project)
        phost = build_host(project, root / f'{tag}_port_build')
        straight = run(phost, '--frames', 20, '--ppm', root / f'{tag}_port.ppm', '--ram-dump', root / f'{tag}_port.ram')
        run(root / f'{tag}_native_build' / exe_of(root / f'{tag}_native_build'), '--frames', 20,
            '--ppm', root / f'{tag}_f.ppm', '--ram-dump', root / f'{tag}_f.ram')
        assert (root / f'{tag}_port.ppm').read_bytes() == (root / f'{tag}_f.ppm').read_bytes(), (tag, 'port picture differs')
        counters = [(root / f'{tag}_{side}.ram').read_bytes()[0x3700:0x3704] for side in ('port', 'f')]
        # words: wakes from HLT, timer IRQs. The port spends no cycles on the
        # initialisation, which may shift the first wake; none is lost after it
        (wakes, timers), (ref_wakes, ref_timers) = (struct.unpack('<2H', c) for c in counters)
        assert wakes > 15 and timers > 5 and timers == ref_timers and abs(wakes - ref_wakes) <= 1, (tag, counters)
        state = root / f'{tag}_port.state'
        run(phost, '--frames', 10, '--save-state', state)
        resumed = run(phost, '--frames', 10, '--load-state', state)
        assert summary(resumed)[1:3] == summary(straight)[1:3], (tag, resumed, straight)
        # Reuse the generated runtime and native entries with a RAM-only CPU probe.
        if not is_color:
            shutil.copyfile(Path(__file__).with_name('ws_port_wait.c'), project / 'host' / 'ws_gen_host.c')
            run('cmake', '--build', root / f'{tag}_port_build')
            run(phost, timeout=10)
    # optional SDL2 PC window, head first
    have_sdl2 = shutil.which('pkg-config') is None or \
        subprocess.run(['pkg-config', '--exists', 'sdl2']).returncode == 0
    if have_sdl2:
        pc_project = root / 'pc'
        run(cli, '--system', 'ws', mono, '--target', 'pc', '--interp',
            '--output-prefix', 'synth', '-o', pc_project)
        run('cmake', '-G', 'Ninja', '-S', pc_project, '-B', root / 'pc_build')
        run('cmake', '--build', root / 'pc_build')
        window = next(p for p in (root / 'pc_build').iterdir()
                      if p.is_file() and os.access(p, os.X_OK))
        env = dict(os.environ, SDL_VIDEODRIVER='dummy', SDL_AUDIODRIVER='dummy')
        out = run(window, '--frames', 10, '--ppm', root / 'pc.ppm', env=env)
        assert f'state_hash={hash_mono}' in out, (out, hash_mono)
        # --video vulkan: the same picture from the compute compositor, or the SDL renderer without a Vulkan device
        gpu = run(window, '--video', 'vulkan', '--frames', 10, '--ppm', root / 'pc_vk.ppm', env=env)
        assert gpu.splitlines()[-1] == out.splitlines()[-1], (gpu, out)
        assert (root / 'pc_vk.ppm').read_bytes() == (root / 'pc.ppm').read_bytes(), 'Vulkan picture differs'
    print(f'ws e2e ok: mono={hash_mono} color={hash_color}' +
          (' pc-window ok' if have_sdl2 else ' (SDL2 absent: window skipped)'))


if __name__ == '__main__':
    main()
