"""A recorded launch must still check every function body before it runs.

The launch digest store records an image after its first launch, which checks
the headers and only the bodies that run. Every corpus image whose headers
pass but whose bodies fail must fail by name both on a first launch and on a
later, recorded one (a trusted resident load), whatever the record says.
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

SPEC = Path(os.environ.get('ZX_SPEC_DIR', '.deps/spec')).resolve()
BUILD = Path(os.environ.get('BUILD_DIR', 'build')).resolve()
SPEC_BUILD = Path(os.environ.get('ZX_SPEC_BUILD_DIR', SPEC / 'build')).resolve()


def run(image, mode):
    return subprocess.run([str(BUILD / 'reader'), image, mode], capture_output=True,
                          text=True, timeout=15)


with tempfile.TemporaryDirectory() as directory:
    subprocess.run([sys.executable, 'tests/conformance.py',
                    '--reader', str(SPEC_BUILD / 'zx01-check'),
                    '--oracle', str(SPEC_BUILD / 'zx01-ssa-oracle'),
                    '--fixtures', directory], cwd=SPEC, check=True,
                   stdout=subprocess.DEVNULL)
    root = Path(directory)
    cases = json.loads((root / 'manifest.json').read_text())['files']
    bodies = 0
    for case in cases:
        if case['valid']:
            continue
        image = root / case['path']
        if run(image, '--resident').returncode != 0:
            continue  # Rejected by the header pass already.
        bodies += 1
        for mode in ('--resident-decode', '--resident-trusted-decode', '--indexed-decode', '--borrowed'):
            result = run(image, mode)
            if result.returncode != 1 or 'ZX01 ' not in result.stderr:
                sys.exit(f"{case['case']} {mode}: exit {result.returncode}, "
                         f"{result.stderr[-512:]!r}")
    if not bodies:
        sys.exit('The corpus has no image with valid headers and a damaged body')
    print(f'PASS {bodies} damaged-body images fail by name on first, recorded and borrowed loads')
