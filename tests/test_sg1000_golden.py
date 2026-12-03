"""Reference for the SG-1000 emitter: the sources generated for the synthetic cartridge must stay byte-identical.

The firmware is built from these sources, so a refactor of the emitters (plan F3) must keep this digest.
Update the golden file on purpose only: test_sg1000_golden.py --update.  No ROM is involved.
"""
import argparse
import hashlib
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_sg1000_e2e import fixture  # noqa: E402

GOLDEN = Path(__file__).resolve().parent / 'golden' / 'sg1000_synthetic.sha256'
TARGETS = ('desktop', 'meta', 'pokitto')


def digest(tree):
    h = hashlib.sha256()
    for path in sorted(p for p in tree.rglob('*') if p.is_file() and 'build' not in p.relative_to(tree).parts):
        h.update(str(path.relative_to(tree)).encode() + b'\0')
        h.update(path.read_bytes())
    return h.hexdigest()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--recompiler', required=True)
    parser.add_argument('--host', required=True)
    parser.add_argument('--update', action='store_true')
    args = parser.parse_args()
    lines = []
    with tempfile.TemporaryDirectory(prefix='m0_sg1000_gold_') as temporary:
        root = Path(temporary)
        rom = root / 'synthetic.sg'
        rom.write_bytes(fixture())
        coverage = root / 'synthetic.cov'
        result = subprocess.run([args.host, str(rom), '--frames', '24', '--pause-frame', '8', '--coverage', str(coverage)], capture_output=True, text=True)
        if result.returncode:
            raise SystemExit(result.stdout + result.stderr)
        for target in TARGETS:
            for mode in ('precise', 'default'):
                out = root / (target + '-' + mode)
                cmd = [args.recompiler, str(rom), '--target', target, '--coverage', str(coverage),
                       '--output-prefix', 'synthetic', '-o', str(out)]
                if mode == 'precise':
                    cmd.insert(-2, '--meta-precise')
                result = subprocess.run(cmd, capture_output=True, text=True)
                if result.returncode:
                    raise SystemExit(result.stdout + result.stderr)
                lines.append('%s-%s %s' % (target, mode, digest(out)))
    text = '\n'.join(lines) + '\n'
    if args.update:
        GOLDEN.write_text(text)
        print('updated', GOLDEN)
    else:
        assert GOLDEN.exists(), 'no golden file: run with --update once on a known-good build'
        assert GOLDEN.read_text() == text, 'generated SG-1000 sources changed:\n' + text
        print('sg1000 generated sources match the reference')


if __name__ == '__main__':
    main()
