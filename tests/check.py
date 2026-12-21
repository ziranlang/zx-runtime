"""Compare the portable loader with the pinned ZX01 specification corpus."""
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

SPEC = Path(os.environ.get('ZX_SPEC_DIR', '.deps/spec')).resolve()
with tempfile.TemporaryDirectory() as directory:
    subprocess.run([sys.executable, 'tests/conformance.py',
                    '--reader', 'build/zx01-check', '--oracle', 'build/zx01-ssa-oracle',
                    '--fixtures', directory], cwd=SPEC, check=True)
    root = Path(directory)
    cases = json.loads((root / 'manifest.json').read_text())['files']
    executed = False
    for case in cases:
        command = ['build/reader', root / case['path']]
        if case['case'] == 'reference-vector':
            command.append('--run')
            executed = True
        result = subprocess.run(command, capture_output=True, timeout=15)
        if result.returncode != (0 if case['valid'] else 1):
            sys.exit(f"{case['case']}: exit {result.returncode}, {result.stderr[-512:]!r}")
    if not executed:
        sys.exit('Missing reference vector')
    print(f'PASS {len(cases)} matching loader decisions and reference execution')

    scan = root / 'scan'
    subprocess.run(shlex.split(os.environ.get('CC', 'cc')) + [
        '-std=c11', '-DZX_PORTABLE', '-Isrc', '-I', str(SPEC / 'src'),
        'tests/scan.c', 'src/zx/context.c', 'build/libzx.a', '-lm', '-o', str(scan)
    ], check=True)
    subprocess.run([str(scan)], check=True)
