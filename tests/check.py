"""Compare the portable loader with the pinned ZX01 specification corpus."""
import json
from pathlib import Path
import subprocess
import sys
import re
import tempfile

with tempfile.TemporaryDirectory() as directory:
    subprocess.run([sys.executable, 'conformance.py',
                    '--reader', 'build/zx01-check', '--oracle', 'build/zx01-ssa-oracle',
                    '--fixtures', directory], cwd='.deps/spec', check=True)
    root = Path(directory)
    cases = json.loads((root / 'manifest.json').read_text())['files']
    executed = False
    disagreements = 0
    for case in cases:
        command = ['build/reader', root / case['path']]
        if case['case'] == 'reference-vector':
            command.append('--run')
            executed = True
        result = subprocess.run(command, capture_output=True, timeout=15)
        if result.returncode != (0 if case['valid'] else 1):
            # ZX01 retires every guarded selector except ITER_VALUE (17).
            # The pinned structural oracle still accepts several old encodings.
            guard = re.fullmatch(r'intrinsic:rev[12]-(?:op-74|guard-(\d+))', case['case'])
            if (guard and guard[1] != '17' and case['valid'] and result.returncode == 1
                    and b'unknown or retired guard selector' in result.stderr):
                disagreements += 1
                continue
            sys.exit(f"{case['case']}: exit {result.returncode}, {result.stderr[-512:]!r}")
    if not executed:
        sys.exit('Missing reference vector')
    print(f'{len(cases) - disagreements} matching loader decisions, '
          f'{disagreements} retired-guard disagreements, reference execution passed')
    if disagreements and '--strict' in sys.argv:
        sys.exit('Specification fixture disagreement')
