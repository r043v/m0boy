#!/usr/bin/env python3
"""WonderSwan recompiler against its interpreter on random V30MZ code.

Each cartridge is a loop of random flag producers and consumers (ALU, INC/DEC,
shifts and rotates whose count may be zero, decimal adjusts, conditional skips,
LAHF/PUSHF stores, near calls, return addresses changed on the stack), with the
VBlank interrupt on.  The interpreter records the coverage; the recompiled
project, built from the whole coverage and from a thinned one (entries missing,
holes in the regions), must end on the same state and RAM.

The port counts no clock, so it is compared on cartridges that stop: the same
random code runs once, then waits for the third frame through a loop no wait is
recognised in (a call in its body: the port's fuel is what lets time pass),
fills a block with REP STOSW and copies it with REP MOVSB, and halts in a jump
to itself.  The work RAM must match outside the stack and the frame counter.
No ROM data."""
import os
import random
import re
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from ws_fixture import Asm  # noqa: E402


def run(*args, **kw):
    result = subprocess.run([str(a) for a in args], text=True, capture_output=True, **kw)
    if result.returncode:
        raise RuntimeError(' '.join(map(str, args)) + '\n' + result.stdout + result.stderr)
    return result.stdout


ALL_PRODUCERS, ALL_CONSUMERS = tuple(range(11)), tuple(range(5))
ALL_FLOW = ('consume', 'call', 'ret', 'far', 'bank', 'smc', 'wrap')
# segments that alias the code segment F000: the same bytes reached with another CS and IP
ALIASES = (0xF000, 0xEFF0, 0xEF00)


def cartridge(seed, producers=ALL_PRODUCERS, consumers=ALL_CONSUMERS, flow=ALL_FLOW, finite=False):
    """The restrictions reduce a failing cartridge to the guilty instruction group."""
    rnd = random.Random(seed)
    a = Asm()
    labels = [0]

    def fresh():
        labels[0] += 1
        return f'l{labels[0]}'

    def word(v):
        return a.w(v & 0xffff)

    def reg():                      # AX, BX or DX: CX counts the loop, SP/BP/SI/DI stay put
        return rnd.choice((0, 2, 3))

    def modrm(to, frm):
        return 0xC0 | frm << 3 | to

    def producer():
        kind = rnd.choice(producers)
        if kind == 0:               # ADD OR ADC SBB AND SUB XOR CMP r/m, r (8 and 16 bit)
            a.e(rnd.randrange(8) << 3 | rnd.randrange(2), modrm(reg(), reg()))
        elif kind == 1:             # the same with an immediate
            a.e(0x81, 0xC0 | rnd.randrange(8) << 3 | reg(), word(rnd.getrandbits(16)))
        elif kind == 2:             # INC/DEC keep CF
            a.e(rnd.choice((0x40, 0x42, 0x43, 0x48, 0x4A, 0x4B)))
        elif kind == 3:             # shifts and rotates by CL, which may be zero
            a.e(0x51)               # push cx
            a.e(0xB1, rnd.choice((0, 0, 1, 2, 7, 8, 16, 32)))
            a.e(rnd.choice((0xD2, 0xD3)), 0xC0 | rnd.choice((0, 1, 2, 3, 4, 5, 7)) << 3 | rnd.choice((0, 2)))
            a.e(0x59)               # pop cx
        elif kind == 4:             # by one, and by an immediate that may be zero
            if rnd.randrange(2):
                a.e(rnd.choice((0xD0, 0xD1)), 0xC0 | rnd.choice((0, 1, 2, 3, 4, 5, 7)) << 3 | reg())
            else:
                a.e(rnd.choice((0xC0, 0xC1)), 0xC0 | rnd.choice((0, 1, 2, 3, 4, 5, 7)) << 3 | reg(),
                    rnd.choice((0, 0, 1, 3, 32)))
        elif kind == 5:             # memory operand
            a.e(rnd.choice((0x01, 0x09, 0x11, 0x19, 0x29, 0x31)), 0x06 | reg() << 3,
                word(0x3100 + 2 * rnd.randrange(16)))
        elif kind == 6:             # DAA DAS AAA AAS, CMC CLC STC
            a.e(rnd.choice((0x27, 0x2F, 0x37, 0x3F, 0xF5, 0xF8, 0xF9)))
        elif kind == 7:             # NEG, MUL, TEST
            a.e(0xF7, 0xC0 | rnd.choice((3, 4, 5)) << 3 | 3)
        elif kind == 8:
            a.e(rnd.choice((0xA9, 0x3D, 0x05, 0x2D)), word(rnd.getrandbits(16)))
        elif kind == 9:             # segment prefixes on a memory operand (all segments are zero but CS)
            a.e(rnd.choice((0x26, 0x36, 0x3E)), rnd.choice((0x01, 0x09, 0x11, 0x29, 0x31)), 0x06 | reg() << 3,
                word(0x3100 + 2 * rnd.randrange(16)))
        else:                       # a REP long enough for the VBlank interrupt to cut it, sometimes with a CS source
            a.e(0x51, 0x56, 0x57)                                   # push cx si di
            a.e(0xBF, word(0x2000 + 2 * rnd.randrange(64)), 0xB9, word(rnd.choice((0, 1, 7, 300, 1500))))
            pick = rnd.randrange(3)
            if pick == 0:
                a.e(0xF3, rnd.choice((0xAA, 0xAB)))                 # rep stos
            elif pick == 1:                                         # repe/repne cmps, scas, rep lods
                a.e(0x50, 0xBE, word(2 * rnd.randrange(64)))        # push ax ; mov si
                a.e(0xB9, word(rnd.choice((0, 1, 2, 9, 40))))
                if rnd.randrange(2):
                    a.e(0x2E)
                a.e(rnd.choice((0xF2, 0xF3)), rnd.choice((0xA6, 0xA7, 0xAC, 0xAD, 0xAE, 0xAF)))
                a.e(0x9C, 0x8F, 0x06, word(0x3240 + 2 * rnd.randrange(16)))  # the flags
                a.e(0x89, 0x0E, word(0x3260), 0x89, 0x36, word(0x3262))      # cx, si
                a.e(0x89, 0x3E, word(0x3264), 0xA3, word(0x3266), 0x58)      # di, ax ; pop ax
            else:
                a.e(0xBE, word(2 * rnd.randrange(64)))
                if rnd.randrange(2):
                    a.e(0x2E)                                       # from the code itself
                a.e(0xF3, rnd.choice((0xA4, 0xA5)))                 # rep movs
            a.e(0x5F, 0x5E, 0x59)

    def consumer():
        kind = rnd.choice(consumers)
        if kind == 0:               # store the flags
            a.e(0x9C)
            a.e(0x8F, 0x06, word(0x3200 + 2 * rnd.randrange(32)))
        elif kind == 1:             # LAHF, then fold AH into BX
            a.e(0x9F)
            a.e(0x31, 0xC3)
        elif kind == 2:             # conditional skip over a producer
            skip = fresh()
            a.rel8(0x70 + rnd.randrange(16), skip)
            producer()
            a.label(skip)
        elif kind == 3:             # SALC
            a.e(0xD6)
        else:                       # ADC/SBB read the carry
            a.e(rnd.choice((0x11, 0x19)), modrm(reg(), reg()))

    a.e(0xFA)
    a.e(0x31, 0xC0)
    a.e(0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0)
    a.e(0xBC, word(0x1F00))
    a.e(0xFC)
    a.imm_label16(0xC7, 0x06, 0xFE * 4, 'irq')
    a.e(0xC7, 0x06, word(0xFE * 4 + 2), word(0xF000))
    a.e(0xB0, 0xF8, 0xE6, 0xB0)
    a.e(0xB0, 0x40, 0xE6, 0xB2)
    a.e(0xFB)
    subs = [f'sub{i}' for i in range(4)]
    far_subs = [f'far{i}' for i in range(2)]
    far_calls = []                  # (position of the offset word, segment), patched once labels are known
    if 'smc' in flow:           # a routine in RAM: MOV AX, imm; XOR BX, AX; MOV [3510], AX; RETF
        for at, value in enumerate((0x01B8, 0x3100, 0xA3C3, 0x3510, 0x00CB)):
            a.e(0xC7, 0x06, word(0x3700 + 2 * at), word(value))     # mov word [at], value
        a.e(0x9A, word(0x3700), word(0))                            # every seed runs it once
    if 'wrap' in flow:          # every tail once: two routines and one instruction across the end of the segment
        for bank in range(3):
            a.e(0xB0, bank, 0xE6, 0xC2, 0x9A, word(0xFFFC), word(0x2000))
    a.label('main')
    a.e(0xB9, word(rnd.randrange(3, 40)))       # mov cx, n
    a.label('loop')
    for _ in range(rnd.randrange(8, 30)):
        roll = rnd.random()
        if roll < 0.55:
            producer()
        elif roll < 0.76:
            consumer() if 'consume' in flow else producer()
        elif roll < 0.87 and 'call' in flow:
            if 'far' in flow and rnd.random() < 0.35:       # CALL FAR through an alias of the code segment
                seg = rnd.choice(ALIASES)
                a.starts.append(len(a.b))
                a.b += b'\x9A'
                far_calls.append((len(a.b), seg))
                a.fix.append((len(a.b), 'w', rnd.choice(far_subs), None))
                a.b += b'\x00\x00' + bytes((seg & 0xFF, seg >> 8))
            else:
                a.rel16(0xE8, rnd.choice(subs))
        elif roll < 0.905 and 'smc' in flow:    # only the immediate of the RAM routine changes, then it is called
            a.e(0xC7, 0x06, word(0x3701), word(rnd.randrange(1, 0x10000)))
            a.e(0x9A, word(0x3700), word(0))
        elif roll < 0.92 and 'wrap' in flow:    # IP passes FFFF: in the middle of a routine, or of an instruction
            bank = rnd.randrange(3)
            a.e(0x50, 0xB0, bank, 0xE6, 0xC2, 0x58)
            a.e(0x9A, word(0xFFFC), word(0x2000))
        elif roll < 0.95 and 'bank' in flow:    # the same far address under another ROM bank of the 2000 window
            a.e(0x50, 0xB0, rnd.randrange(3), 0xE6, 0xC2, 0x58)        # push ax; out C2h, n; pop ax
            a.e(0x9A, word(0), word(0x2000))
        elif 'ret' in flow:                     # a RET that is not a return: PUSH target, RET [n]
            target = fresh()
            drop = rnd.choice((0, 0, 2))
            if drop:
                a.e(0x50)                       # push ax, dropped by RET 2
            a.starts.append(len(a.b))
            a.b += b'\x68'
            a.fix.append((len(a.b) , 'w', target, None))
            a.b += b'\x00\x00'
            if drop:
                a.e(0xC2, word(drop))
            else:
                a.e(0xC3)
            a.label(target)
    a.e(0x49)                                   # dec cx
    done = fresh()
    a.rel8(0x74, done)
    a.rel16(0xE9, 'loop')
    a.label(done)
    if finite:
        a.label('wait')                         # a call in the body: no wait is recognised
        a.rel16(0xE8, 'idle')
        a.e(0x83, 0x3E, word(0x3600), 3)        # cmp word [3600], 3
        a.rel8(0x72, 'wait')                    # jb
        a.e(0xB8, word(0xA55A), 0xBF, word(0x3300), 0xB9, word(64), 0xF3, 0xAB)     # rep stosw
        a.e(0xBE, word(0x3300), 0xBF, word(0x3400), 0xB9, word(127), 0xF3, 0xA4)    # rep movsb
        a.e(0xBE, word(0x3300), 0xBF, word(0x3400), 0xB9, word(127), 0xF3, 0xA6)    # repe cmpsb
        a.e(0x9C, 0x8F, 0x06, word(0x3270), 0x89, 0x0E, word(0x3272))               # flags, cx
        # Single transfers must preserve CX, including zero, and wrap SI.
        a.e(0xBE, word(0), 0xBF, word(0x3500), 0xFD, 0x2E, 0xA4, 0xAB, 0xFC)
        a.e(0xB9, word(3), 0x2E, 0xA5, 0xAA)
        a.e(0x89, 0x0E, word(0x3274), 0x89, 0x36, word(0x3276), 0x89, 0x3E, word(0x3278))
        a.label('end')
        a.rel16(0xE9, 'end')
        a.label('idle')
        a.e(0xC3)
    else:
        a.rel16(0xE9, 'main')
    for name in subs:
        a.label(name)
        for _ in range(rnd.randrange(1, 6)):
            producer() if rnd.random() < 0.6 else consumer()
        if rnd.random() < 0.3:
            a.rel16(0xE8, 'leaf')
        a.e(0xC3)
    for name in far_subs:
        a.label(name)
        for _ in range(rnd.randrange(1, 4)):
            producer() if rnd.random() < 0.6 else consumer()
        a.rel16(0xE8, 'leaf')       # a near call under the aliased CS
        a.e(0xCB)                   # retf
    a.label('leaf')
    producer()
    a.e(0xC3)
    a.label('irq')
    a.e(0x50)
    a.e(0xFF, 0x06, word(0x3600))
    a.e(0xB0, 0x40, 0xE6, 0xB6)
    a.e(0x58)
    a.e(0xCF)
    a.resolve()
    for at, seg in far_calls:
        off = (a.b[at] | a.b[at + 1] << 8) + (0xF000 - seg) * 16
        a.b[at:at + 2] = bytes((off & 0xFF, off >> 8 & 0xFF))
    rom = bytearray(b'\xFF' * 0x40000)
    assert len(a.b) < 0xFFF0
    rom[0x30000:0x30000 + len(a.b)] = a.b
    for bank in range(3):           # NOP; ADD AX, k; XOR BX, k; INC word [3500 + 2 * bank]; RETF
        k = 0x1111 * (bank + 1) + rnd.randrange(16)
        body = bytes((0x90, 0x05, k & 0xFF, k >> 8, 0x81, 0xF3, k >> 8, k & 0xFF,
                      0xFF, 0x06, 2 * bank, 0x35, 0xCB))
        rom[bank * 0x10000:bank * 0x10000 + len(body)] = body
        # FFFC: ADD AX, k, then at FFFF INC BX (banks 0, 1) or MOV BL, the NOP at 0000 (bank 2)
        rom[bank * 0x10000 + 0xFFFC:bank * 0x10000 + 0x10000] = bytes((0x05, bank + 1, 0x01, 0xB3 if bank == 2 else 0x43))
    tail = bytearray(b'\xFF' * 16)
    tail[0] = 0xEA
    tail[1:5] = b'\x00\x00\x00\xF0'
    tail[7] = 0
    tail[13] = 0
    rom[0x3FFF0:] = tail
    return bytes(rom)


def summary(out):
    m = re.search(r'run_hash=([0-9a-f]+) state_hash=([0-9a-f]+) steps=(\d+)', out)
    assert m, out
    return m.group(1), m.group(2)


def build_host(cli, root, rom, name, extra):
    project, build = root / name, root / (name + '_build')
    run(cli, '--system', 'ws', rom, '--target', 'desktop', '--output-prefix', 'rnd', '-o', project, *extra)
    # a correctness test: no LTO and one shared decoder, which change nothing but the build time
    run('cmake', '-G', 'Ninja', '-S', project / 'host', '-B', build, '-DM0BOY_LTO=OFF',
        '-DCMAKE_C_FLAGS=-DWS_WIDE_DECODE=0')
    run('cmake', '--build', build)
    exes = [p for p in build.iterdir() if p.is_file() and os.access(p, os.X_OK)]
    assert len(exes) == 1, exes
    return exes[0]


def thinned(cov, out, seed):
    """Drop a third of the coverage heads (each with its '# rom' line)."""
    rnd = random.Random(seed)
    lines = cov.read_text().splitlines()
    kept, keep = [lines[0]], True
    for line in lines[1:]:
        if not line.startswith('#'):
            keep = rnd.random() > 0.33
        if keep:
            kept.append(line)
    out.write_text('\n'.join(kept) + '\n')


def one(cli, root, seed, frames):
    rom = root / f's{seed}.ws'
    rom.write_bytes(cartridge(seed))
    oracle = build_host(cli, root, rom, f's{seed}_interp', ('--interp',))
    cov = root / f's{seed}.cov'
    cov.unlink(missing_ok=True)
    run(oracle, '--frames', frames, env=dict(os.environ, M0_COVERAGE=str(cov)))
    want = summary(run(oracle, '--frames', frames, '--ram-dump', root / 'want.ram'))
    thin = root / f's{seed}.thin.cov'
    thinned(cov, thin, seed)
    for tag, profile, extra in (('full', cov, ()), ('thin', thin, ())):
        host = build_host(cli, root, rom, f's{seed}_{tag}', ('--coverage', profile, *extra))
        got = summary(run(host, '--frames', frames, '--ram-dump', root / 'got.ram'))
        assert got == want, f'seed {seed} {tag}: native {got}, interpreter {want}'
        assert (root / 'got.ram').read_bytes() == (root / 'want.ram').read_bytes(), f'seed {seed} {tag}: RAM'
    ram = (root / 'want.ram').read_bytes()
    assert any(ram[0x3510:0x3512]), f'seed {seed}: the routine written in RAM never ran'
    ran = int(any(ram[0x3500:0x3506]))
    port(cli, root, seed, frames)
    return ran


def outside_stack(path):
    ram = bytearray(path.read_bytes())
    ram[0x1C00:0x1F00] = bytes(0x300)           # what interrupts leave below SP
    ram[0x3600:0x3602] = bytes(2)               # frames gone by
    return bytes(ram)


def port(cli, root, seed, frames):
    rom = root / f'p{seed}.ws'
    rom.write_bytes(cartridge(seed, finite=True))
    oracle = build_host(cli, root, rom, f'p{seed}_interp', ('--interp',))
    cov = root / f'p{seed}.cov'
    cov.unlink(missing_ok=True)
    run(oracle, '--frames', frames, env=dict(os.environ, M0_COVERAGE=str(cov)))
    run(oracle, '--frames', frames, '--ram-dump', root / 'want.ram')
    assert (root / 'want.ram').read_bytes()[0x3400:0x3404] == b'\x5a\xa5\x5a\xa5', f'seed {seed}: never reached the end'
    host = build_host(cli, root, rom, f'p{seed}_port', ('--coverage', cov, '--ws-port'))
    code = (root / f'p{seed}_port' / 'src' / 'ws_gen.c').read_text()
    assert 'while (cx_) { ws_gen_wr16' in code and 'while (cx_) { ws_gen_wr8' in code, 'block copies not shunted'
    for width in (8, 16):
        assert code.count(f'\n      ws_gen_wr{width}(ws, ws_gen_addr(es_, di_), ') >= 2, 'single transfers not translated'
    assert 'const int any_ = cx_ != 0' in code, 'compare strings not translated'
    run(host, '--frames', frames, '--ram-dump', root / 'got.ram')
    assert outside_stack(root / 'got.ram') == outside_stack(root / 'want.ram'), f'seed {seed} port: RAM'


def main():
    cli = sys.argv[1]
    root = Path(sys.argv[2] if len(sys.argv) > 2 else tempfile.mkdtemp(prefix='ws_random_'))
    root.mkdir(parents=True, exist_ok=True)
    seeds = int(sys.argv[3]) if len(sys.argv) > 3 else 6
    banked = sum(one(cli, root, seed, 12) for seed in range(seeds))
    ran = {line for path in root.glob('s*.cov') if 'thin' not in path.name
           for line in path.read_text().splitlines() if line.startswith('# rom ')}
    assert '# rom 2ffff' in ran, 'no instruction straddled the end of a segment'
    assert banked >= seeds // 2, f'only {banked} cartridges ran code of the switched window'

    print(f'ws random ok: {seeds} cartridges, native and port = interpreter')


if __name__ == '__main__':
    main()
