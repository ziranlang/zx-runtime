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
SPEC = Path(os.environ.get('ZX_SPEC_DIR', ROOT / '.deps/spec')).resolve()
sys.path.insert(0, str(SPEC / 'tests'))
from ssa_fixtures import block, envelope, function_record, op


def words(*values):
    return struct.pack('<' + 'I' * len(values), *values)


def text(units):
    wide = any(unit > 127 for unit in units)
    payload = struct.pack('<' + ('H' if wide else 'B') * len(units), *units)
    return words(len(units) * 2 + wide) + payload + bytes(-len(payload) % 4)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize', action='store_true', help='Instrument loader and harness with ASan/UBSan')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='zx-result-types-') as scratch:
        work = Path(scratch)
        # One module, void initializer, and scalar/dynamic signatures.
        texts = [[109], [], [0, 65, 127], [128, 255, 256, 65535],
                 [0xd800], [0xdc00], [0xd83d, 0xde00, 65, 0]]
        records = [text(units) for units in texts]
        body = words(len(texts)) + b''.join(records) + words(0, 3, 0, 0, 0, 0, 4, 0, 0, 8, 0)
        body += words(0, 1, 0, 0, 0, 0, 0, 65)
        body += function_record(0, 0, [block([], op(82))])
        cold_start = 16 + len(body)
        for i in range(64):
            size = (257, 1, 17, 513, 3, 65, 2, 33)[i % 8]
            dynamic = i % 2
            value = op(5, 8) if dynamic else op(1, 4, 43)
            operations = [value] * size
            if dynamic:
                operations.append(op(41, 8, 24, 8))  # Cold builtin binding, unused value.
            body += function_record(2 if dynamic else 1, 0,
                                    [block([], *operations, op(82, 0, size - 1))])
        body += words(0, 0, 0xffffffff, 0xffffffff, 0)
        image = work / 'alternating.zx'
        image.write_bytes(envelope(1, body))
        flags = [os.environ.get('CC', 'cc'), '-std=c11', '-DZX_PORTABLE', '-D_DEFAULT_SOURCE',
                 '-Isrc', '-I' + str(SPEC / 'src'), '-O1']
        objects = []
        if args.sanitize:
            flags += ['-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-g']
            objects = [str(work / 'load.o')]
            subprocess.run([*flags, '-c', 'src/zx/load.c', '-o', *objects], cwd=ROOT, check=True)
        command = [*flags, 'tests/result_types.c', *objects,
                   'src/zx/context.c', 'build/libzx.a', '-lm', '-o', str(work / 'test')]
        subprocess.run(command, cwd=ROOT, check=True)
        subprocess.run([str(work / 'test'), str(image)], cwd=ROOT, check=True)
        data = bytearray(image.read_bytes())
        empty = 20 + len(records[0])
        ascii_at = empty + len(records[1])
        wide_at = ascii_at + len(records[2])
        # Noncanonical width, forbidden ASCII high bit, nonzero padding and
        # impossible unit counts must reject before any cold function runs.
        changes = [(empty, words(1)), (ascii_at + 4, b'\x80'),
                   (ascii_at + 7, b'\x01'), (wide_at, words(8)),
                   (wide_at + 4, bytes(8)), (wide_at, words(0xffffffff))]
        for at, replacement in changes:
            bad = bytearray(data)
            bad[at:at + len(replacement)] = replacement
            image.write_bytes(bad)
            for mode in ([], ['--resident'], ['--resident-bindings'], ['--resident-decode']):
                result = subprocess.run([str(ROOT / 'build/reader'), str(image), *mode],
                                        capture_output=True, text=True)
                assert result.returncode == 1 and 'text encoding' in result.stderr, result.stderr
        for features in (0, 1, 3, 5, 6):
            bad = bytearray(data)
            bad[12:16] = words(features)
            image.write_bytes(bad)
            for mode in ([], ['--resident'], ['--resident-bindings'], ['--resident-decode']):
                result = subprocess.run([str(ROOT / 'build/reader'), str(image), *mode],
                                        capture_output=True, text=True)
                assert result.returncode == 1 and 'unsupported features' in result.stderr, result.stderr
        prefix = cold_start + 24
        cold_end = cold_start + 4 + struct.unpack_from('<I', data, cold_start)[0]
        changes = [(prefix, b'\x80\x00'), (prefix, b'\xff\xff\xff\xff\x10'),
                   (prefix + 1, b'\x80\x00'), (prefix + 1, b'\xff\xff\xff\xff\x10'),
                   (cold_end - 1, b'\x01')]
        for at, replacement in changes:
            bad = bytearray(data)
            bad[at:at + len(replacement)] = replacement
            image.write_bytes(bad)
            for mode in ([], ['--resident'], ['--resident-bindings'], ['--resident-decode']):
                result = subprocess.run([str(ROOT / 'build/reader'), str(image), *mode],
                                        capture_output=True, text=True)
                expected = 0 if mode == ['--resident'] else 1
                assert result.returncode == expected, (mode, result.stderr)
                if expected:
                    assert 'invalid block' in result.stderr, result.stderr
        print('PASS exact ASCII/UTF-16 units and eager/cold malformed-text rejection')
        print('PASS malformed compact block decisions and cold error timing')


if __name__ == '__main__':
    main()
