#!/usr/bin/env python3
"""A synthetic SH-2 program and its deepeel Saturn coverage v1 profile for saturn_code_test.

usage: saturn_code_fixture.py HEADER ROWS [SEED]

HEADER is the C header the test includes (the program, its vector table and
the covered addresses), ROWS the profile the emitter reads at build time.  The
program holds every instruction class: most words are uniform random opcodes,
the others are branches whose target stays inside the program.  A few
addresses are left out of the profile: a recompiled run stops there.  The
vector table points into the program, so traps and interrupts come back.
"""
import random
import sys

BASE = 0x06020000          # high work RAM, away from the HLE services
WORDS = 768
VECTOR_BASE = BASE - 0x1000
VECTORS = 256
UNCOVERED = 12             # addresses without a row


def program(rnd):
    words = []
    end = BASE + 2 * WORDS
    for i in range(WORDS):
        pc = BASE + 2 * i
        kind = rnd.random()
        if kind < 0.80:
            words.append(rnd.getrandbits(16))
            continue
        # a conditional or unconditional branch inside the program: BT, BF, BT/S, BF/S, BRA, BSR
        high = rnd.choice([0x89, 0x8b, 0x8d, 0x8f, 0x0a, 0x0b])
        for _ in range(64):
            low = rnd.getrandbits(8)
            if BASE <= pc + 4 + 2 * (low - 256 if low > 127 else low) < end:
                break
        words.append(high << 8 | low)
    return words


def main():
    if len(sys.argv) < 3 or len(sys.argv) > 4:
        sys.stderr.write(__doc__)
        return 1
    rnd = random.Random(int(sys.argv[3]) if len(sys.argv) == 4 else 20261222)
    words = program(rnd)
    code = b''.join(w.to_bytes(2, 'big') for w in words) + bytes(16)
    covered = sorted(rnd.sample(range(WORDS), WORDS - UNCOVERED))
    vectors = [BASE + 2 * rnd.choice(covered) for _ in range(VECTORS)]

    with open(sys.argv[1], 'w') as h:
        h.write('/* Written by tests/saturn_code_fixture.py: a synthetic SH-2 program for saturn_code_test. */\n')
        h.write('#define FIXTURE_BASE 0x%08xu\n#define FIXTURE_WORDS %du\n' % (BASE, WORDS))
        h.write('#define FIXTURE_VECTOR_BASE 0x%08xu\n#define FIXTURE_VECTORS %du\n' % (VECTOR_BASE, VECTORS))
        h.write('static const uint8_t fixture_code[FIXTURE_WORDS * 2 + 16] = {\n')
        for i in range(0, len(code), 16):
            h.write('    ' + ','.join('0x%02x' % b for b in code[i:i + 16]) + ',\n')
        h.write('};\n')
        h.write('static const uint32_t fixture_vectors[FIXTURE_VECTORS] = {\n')
        for i in range(0, VECTORS, 8):
            h.write('    ' + ','.join('0x%08xu' % v for v in vectors[i:i + 8]) + ',\n')
        h.write('};\n')
        h.write('#define FIXTURE_COVERED %du\nstatic const uint16_t fixture_covered[FIXTURE_COVERED] = {\n' % len(covered))
        for i in range(0, len(covered), 12):
            h.write('    ' + ','.join(str(i) for i in covered[i:i + 12]) + ',\n')
        h.write('};\n')

    def row(pc, hits, raw, flags=0x21):
        hi = int.from_bytes(raw[:8], 'big')
        lo = int.from_bytes(raw[8:16], 'big')
        return '%02x %04x %x %d @%08x ~%016x ~%016x\n' % (
            pc >> 14, pc & 0x3fff, flags, hits, pc, hi, lo)
    with open(sys.argv[2], 'w') as r:
        r.write('# deepeel saturn coverage v1: bank offset flags hits @address ~context\n')
        # what the player also notes: entries, sound rows and DSP programs in the same v1 file
        r.write('%02x %04x 2 1 @%08x\n' % (0x06020000 >> 14, 0x06020000 & 0x3fff, 0x06020000))
        r.write(row(0x00001000, 1, bytes(16), 0x21 | 0x40))
        dsp = bytes([0x00, 0xa8] * 32).ljust(0x400, b'\0')
        line = '00 0000 88 1 @00000000'
        for w in range(128):
            line += ' ~%016x' % int.from_bytes(dsp[8 * w:8 * w + 8], 'big')
        r.write(line + '\n')
        for i in covered:
            r.write(row(BASE + 2 * i, rnd.randrange(1, 1 << 24), code[2 * i:2 * i + 16]))
    return 0


if __name__ == '__main__':
    sys.exit(main())
