"""Check scalar call propagation and CFG scratch reuse on current wire bytes."""
import argparse
import os
from pathlib import Path
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
SPEC = Path(os.environ.get('ZX_SPEC_DIR', ROOT / '.deps/spec')).resolve()
sys.path.insert(0, str(SPEC / 'tests'))
from ssa_fixtures import block, envelope, function_record, op


def words(*values):
    return struct.pack('<' + 'I' * len(values), *values)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    body = words(1, 2) + b'm\0\0\0' + words(0, 2, 0, 0, 0, 0, 4, 0)
    body += words(0, 1, 0, 0, 0, 0, 0, 2056)
    body += function_record(0, 0, [block([], op(82))])
    for i in range(1, 2048):
        body += function_record(1, 0, [block([], op(37, 4, i + 1), op(82, 0, 0))])
    body += function_record(1, 0, [block([], op(5, 8), op(1, 4, 43), op(82, 0, 1))])
    for target in (2050, 2049, 2052):
        body += function_record(1, 0, [block([], op(37, 4, target), op(82, 0, 0))])
    body += function_record(1, 0, [block([], op(5, 8), op(37, 4, 2051), op(82, 0, 1))])
    # Later block dominates an earlier serialized use, requiring declaration
    # indexing, dominance validation, shared re-emission and scratch clearing.
    for count in (3, 1, 9):
        blocks = [block([], op(1, 4, 43), op(82, 0, 0))]
        if count > 1:
            blocks = [block([], op(80, 0, 2, 0)),
                      block([], op(12, 4, 1, 2), op(82, 0, 0)),
                      block([], op(1, 4, 43), op(1, 4, 0), op(80, 0, 3 if count > 3 else 1, 0))]
            blocks += [block([], op(80, 0, j + 1 if j + 1 < count else 1, 0))
                       for j in range(3, count)]
        body += function_record(1, 0, blocks)
    body += words(0, 0, 0xffffffff, 0xffffffff, 0)
    image = ROOT / 'build/decoder-graph.zx'
    image.write_bytes(envelope(1, body))
    try:
        flags = [os.environ.get('CC', 'cc'), '-std=c11', '-DZX_PORTABLE',
                 '-D_DEFAULT_SOURCE', '-Isrc', '-I' + str(SPEC / 'src'), '-O1']
        objects = []
        if args.sanitize:
            flags += ['-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-g']
            objects = ['build/load-sanitize.o']
            subprocess.run([*flags, '-c', 'src/zx/load.c', '-o', *objects], cwd=ROOT, check=True)
        subprocess.run([*flags, 'tests/decoder_graph.c', *objects,
                        'src/zx/context.c', 'build/libzx.a',
                        '-lm', '-o', 'build/decoder-graph'], cwd=ROOT, check=True)
        subprocess.run(['build/decoder-graph', str(image)], cwd=ROOT, check=True)
    finally:
        image.unlink()


if __name__ == '__main__':
    main()
