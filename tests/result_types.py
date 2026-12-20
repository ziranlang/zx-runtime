#!/usr/bin/env python3
"""Exercise result-type scratch reuse with alternating function sizes/types."""
import argparse
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / '.deps/spec/tests'))
from ssa_fixtures import block, envelope, function_record, op


def words(*values):
    return struct.pack('<' + 'I' * len(values), *values)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize', action='store_true', help='Instrument loader and harness with ASan/UBSan')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='zx-result-types-') as scratch:
        work = Path(scratch)
        # One module, void initializer, and scalar/dynamic signatures.
        body = words(1, 1) + b'm\0\0\0' + words(0, 3, 0, 0, 0, 0, 4, 0, 0, 8, 0)
        body += words(0, 1, 0, 0, 0, 0, 0, 65)
        body += function_record(0, 0, [block([], op(82))])
        for i in range(64):
            size = (257, 1, 17, 513, 3, 65, 2, 33)[i % 8]
            dynamic = i % 2
            value = op(5, 8) if dynamic else op(1, 4, 43)
            body += function_record(2 if dynamic else 1, 0,
                                    [block([], *([value] * size), op(82, 0, size - 1))])
        body += words(0, 0, 0xffffffff, 0xffffffff, 0)
        image = work / 'alternating.zx'
        image.write_bytes(envelope(1, body))
        flags = [os.environ.get('CC', 'cc'), '-std=c11', '-DZX_PORTABLE', '-D_DEFAULT_SOURCE',
                 '-Isrc', '-I.deps/spec/src', '-O1']
        objects = []
        if args.sanitize:
            flags += ['-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-g']
            objects = [str(work / 'load.o')]
            subprocess.run([*flags, '-c', 'src/zx/load.c', '-o', *objects], cwd=ROOT, check=True)
        command = [*flags, 'tests/result_types.c', *objects,
                   'src/zx/context.c', 'build/libzx.a', '-lm', '-o', str(work / 'test')]
        subprocess.run(command, cwd=ROOT, check=True)
        subprocess.run([str(work / 'test'), str(image)], cwd=ROOT, check=True)


if __name__ == '__main__':
    main()
