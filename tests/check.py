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
        if result.returncode != (0 if case['valid'] else 1):
            sys.exit(f"{case['case']}: exit {result.returncode}, {result.stderr[-512:]!r}")
        static = subprocess.run([*command[:2], '--static'], capture_output=True, timeout=15)
        if static.returncode != result.returncode:
            sys.exit(f"{case['case']}: static load exit {static.returncode}, {static.stderr[-512:]!r}")
    if not executed:
        sys.exit('Missing reference vector')
    print(f'PASS {len(cases)} matching loader decisions and reference execution')

    # Resource indices precede the resource count. Both zero and the largest
    # possible index must fail against an empty table, even in a cold body.
    sys.path.insert(0, str(SPEC / 'tests'))
    from ssa_fixtures import block, image, op
    path = root / 'missing-resource.zx'
    for index in (0, 0xffffffff):
        path.write_bytes(image([block([], op(40, 10, index), op(1, 4, 42), op(82, 0, 1))]))
        for mode in ([], ['--static'], ['--indexed-decode']):
            result = subprocess.run([BUILD / 'reader', path, *mode], capture_output=True, timeout=15)
            if result.returncode != 1 or b'invalid resource index' not in result.stderr:
                sys.exit(f'resource {index} {mode}: {result.returncode}, {result.stderr[-512:]!r}')
    print('PASS resource bounds in eager, static and indexed bodies')
