#!/usr/bin/env python3
"""Round trips and broken bytes of value trees, with ASan and UBSan."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SPEC = Path(os.environ.get('ZX_SPEC_DIR', ROOT / '.deps/spec')).resolve()


def main():
    with tempfile.TemporaryDirectory(prefix='zx-value-tree-') as scratch:
        work = Path(scratch)
        flags = [os.environ.get('CC', 'cc'), '-std=c11', '-DZX_PORTABLE', '-D_DEFAULT_SOURCE',
                 '-Isrc', '-I' + str(SPEC / 'src'), '-O1', '-g',
                 '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
        subprocess.run([*flags, '-c', 'src/zx/value.c', '-o', str(work / 'value.o')],
                       cwd=ROOT, check=True)
        subprocess.run([*flags, 'tests/value_tree.c', str(work / 'value.o'), 'src/zx/context.c',
                        'build/libzx.a', '-lm', '-o', str(work / 'test')], cwd=ROOT, check=True)
        subprocess.run([str(work / 'test')], cwd=ROOT, check=True, timeout=600,
                       env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))


if __name__ == '__main__':
    main()
