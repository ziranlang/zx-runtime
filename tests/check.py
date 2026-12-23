"""Compare the portable loader with the pinned ZX01 specification corpus."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

SPEC = Path(os.environ.get('ZX_SPEC_DIR', '.deps/spec')).resolve()
BUILD = Path(os.environ.get('BUILD_DIR', 'build')).resolve()
SPEC_BUILD = Path(os.environ.get('ZX_SPEC_BUILD_DIR', SPEC / 'build')).resolve()
UNREAD = b'(ZX01 unsupported features at byte 12)\n'


def features(image):
    return int.from_bytes(image.read_bytes()[12:16], 'little')


with tempfile.TemporaryDirectory() as directory:
    subprocess.run([sys.executable, 'tests/conformance.py',
                    '--reader', str(SPEC_BUILD / 'zx01-check'),
                    '--oracle', str(SPEC_BUILD / 'zx01-ssa-oracle'),
                    '--fixtures', directory], cwd=SPEC, check=True)
    root = Path(directory)
    cases = json.loads((root / 'manifest.json').read_text())['files']
    executed = False
    for case in cases:
        command = [str(BUILD / 'reader'), root / case['path']]
        if case['case'] == 'reference-vector':
            command.append('--run')
            executed = True
        result = subprocess.run(command, capture_output=True, timeout=15)
        # Tables of lazy members and parents: this runner refuses them by name.
        unread = case['valid'] and features(root / case['path']) & 0b11000
        if unread and not result.stderr.endswith(UNREAD):
            sys.exit(f"{case['case']}: exit {result.returncode}, {result.stderr[-512:]!r}")
        if result.returncode != (0 if case['valid'] and not unread else 1):
            sys.exit(f"{case['case']}: exit {result.returncode}, {result.stderr[-512:]!r}")
    if not executed:
        sys.exit('Missing reference vector')
    print(f'PASS {len(cases)} matching loader decisions and reference execution')
