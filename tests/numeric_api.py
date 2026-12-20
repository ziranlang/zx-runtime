"""Exercise the public numeric call ABI using the current built archive."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SPEC = Path(os.environ.get('ZX_SPEC_DIR', ROOT / '.deps/spec')).resolve()

with tempfile.TemporaryDirectory(prefix='zx-numeric-api-') as directory:
    executable = Path(directory) / 'numeric-api'
    subprocess.run(shlex.split(os.environ.get('CC', 'cc')) + [
        '-std=c11', '-DZX_PORTABLE', '-I', str(ROOT / 'src'),
        '-I', str(SPEC / 'src'),
        str(ROOT / 'tests/numeric_api.c'), str(ROOT / 'src/zx/context.c'),
        str(ROOT / 'build/libzx.a'), '-lm', '-o', str(executable)
    ], check=True)
    subprocess.run([str(executable)], check=True)
    for case, expected in [('text', 'requires numbers'),
                           ('reduction', 'requires numbers'),
                           ('random-extra', 'invalid arity'),
                           ('random-unavailable', 'random source is unavailable'),
                           ('missing', 'invalid arity'),
                           ('extra', 'invalid arity'),
                           ('binary', 'invalid arity')]:
        result = subprocess.run([str(executable), case], capture_output=True, text=True)
        assert result.returncode != 0 and expected in result.stderr, (
            case, result.returncode, result.stdout, result.stderr)
    print('PASS nonnumeric and invalid-arity rejection at the runtime boundary')
