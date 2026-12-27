#!/usr/bin/env python3
"""The port emitter and the entries of a profile: a block that falls into an entry stays in one region with it, a jump
to an entry may stay apart (regions are not merged by a jump across an address a run reported as unanswered)."""
import pathlib
import re
import subprocess
import sys
import tempfile

BASE = 0x06004000
NOP, RTS, BRA_OVER = 0x0009, 0x000B, 0xA002   # BRA_OVER: to the instruction 4 words after it


def profile(words, entry):
    lines = ['# deepeel saturn coverage v1']
    code = words + [NOP] * 8
    for k in range(len(words)):
        pc = BASE + 2 * k
        data = ''.join('%04x' % w for w in code[k:k + 8])
        lines.append('%x %x 21 1 @%x ~%s ~%s' % (pc >> 14, pc & 0x3FFF, pc, data[:16], data[16:]))
    if entry is not None:
        pc = BASE + 2 * entry
        lines.append('%x %x 2 1 @%x' % (pc >> 14, pc & 0x3FFF, pc))
    return '\n'.join(lines) + '\n'


def regions(emitter, directory, words, entry):
    rows = directory / 'rows.cov'
    rows.write_text(profile(words, entry))
    out = directory / 'port'
    out.mkdir(exist_ok=True)
    run = subprocess.run([emitter, str(out), str(rows)], capture_output=True, text=True, check=True)
    return int(re.search(r'regions (\d+)', run.stderr.split('images', 1)[1]).group(1))


def main():
    emitter = sys.argv[1]
    straight = [NOP, NOP, NOP, NOP, RTS, NOP]
    jumping = [BRA_OVER, NOP, NOP, NOP, NOP, RTS, NOP]
    with tempfile.TemporaryDirectory() as name:
        d = pathlib.Path(name)
        cases = [('fall through, no entry', straight, None, 1),
                 ('fall through into an entry', straight, 2, 1),
                 ('jump, no entry', [BRA_OVER, NOP, NOP, NOP, RTS, NOP], None, 1),
                 ('jump across an entry', [BRA_OVER, NOP, NOP, NOP, RTS, NOP], 4, 2)]
        failed = 0
        for label, words, entry, wanted in cases:
            got = regions(emitter, d, words, entry)
            if got != wanted:
                print('%s: %d regions, %d expected' % (label, got, wanted))
                failed = 1
    sys.exit(failed)


if __name__ == '__main__':
    main()
