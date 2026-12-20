#!/usr/bin/env python3
"""Compare checked-loader acceptance and exact diagnostics to a saved archive."""
import argparse
import json
import os
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SPEC = Path(os.environ.get('ZX_SPEC_DIR', ROOT / '.deps/spec')).resolve()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('baseline_archive', nargs='?', type=Path)
    parser.add_argument('--baseline-reader', type=Path)
    parser.add_argument('--candidate-reader', type=Path, default=ROOT / 'build/reader')
    parser.add_argument('--all-modes', action='store_true',
                        help='Also compare cold load, binding discovery and cold decode')
    parser.add_argument('--image', type=Path, help='Also compare deterministic mutations of this saved image')
    args = parser.parse_args()
    if bool(args.baseline_archive) == bool(args.baseline_reader):
        parser.error('Choose baseline_archive or --baseline-reader')
    with tempfile.TemporaryDirectory(prefix='zx-diagnostics-') as scratch:
        work = Path(scratch)
        fixtures = work / 'fixtures'
        baseline = args.baseline_reader.resolve() if args.baseline_reader else work / 'baseline'
        if args.baseline_archive:
            subprocess.run(['cc', '-std=c11', '-D_DEFAULT_SOURCE', '-DZX_PORTABLE', '-Isrc',
                            '-I' + str(SPEC / 'src'), 'tests/reader.c', 'src/zx/context.c',
                            str(args.baseline_archive.resolve()), '-lm', '-o', str(baseline)],
                           cwd=ROOT, check=True)
        subprocess.run([sys.executable, 'tests/conformance.py', '--reader', 'build/zx01-check',
                        '--oracle', 'build/zx01-ssa-oracle', '--fixtures', str(fixtures)],
                       cwd=SPEC, check=True, stdout=subprocess.DEVNULL)
        cases = [fixtures / case['path'] for case in json.loads((fixtures / 'manifest.json').read_text())['files']]
        if args.image:
            data = args.image.read_bytes()
            rng = random.Random(4701)
            for index in range(64):
                bad = bytearray(data)
                at = rng.randrange(len(bad))
                bad[at] ^= 1 << rng.randrange(8)
                path = work / f'mutation-{index}.zx'
                path.write_bytes(bad)
                cases.append(path)
            for stop in (0, 4, 16, len(data) // 2, len(data) - 1):
                bad = bytearray(data[:stop])
                if len(bad) >= 12:
                    struct.pack_into('<I', bad, 8, len(bad))
                path = work / f'truncated-{stop}.zx'
                path.write_bytes(bad)
                cases.append(path)
        modes = [None, '--resident', '--resident-bindings', '--resident-decode'] if args.all_modes else [None]
        for image in cases:
            for mode in modes:
                extra = [mode] if mode else []
                old = subprocess.run([str(baseline), str(image), *extra], capture_output=True, timeout=30)
                new = subprocess.run([str(args.candidate_reader.resolve()), str(image), *extra], capture_output=True, timeout=30)
                assert (old.returncode, old.stdout, old.stderr) == (new.returncode, new.stdout, new.stderr), (image, mode)
        print(f'PASS {len(cases) * len(modes)} baseline/current acceptance and byte-identical diagnostics')


if __name__ == '__main__':
    main()
