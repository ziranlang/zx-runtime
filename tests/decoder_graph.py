"""Check scalar bodies, their calls and CFG scratch reuse on current wire bytes."""
import argparse
from itertools import product
import os
from pathlib import Path
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
SPEC = Path(os.environ.get('ZX_SPEC_DIR', ROOT / '.deps/spec')).resolve()
sys.path.insert(0, str(SPEC / 'tests'))
from ssa_fixtures import block, envelope, function_record, op
from intrinsic_fixtures import fixtures as intrinsic_fixtures


def words(*values):
    return struct.pack('<' + 'I' * len(values), *values)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--archive', type=Path, default=ROOT / 'build/libzx.a')
    parser.add_argument('--build-dir', type=Path, default=ROOT / 'build')
    args = parser.parse_args()
    output = args.build_dir.resolve(strict=True)
    body = words(1, 2) + b'm\0\0\0' + words(0, 3, 0, 0, 0, 0, 4, 0, 1, 4, 4, 0)
    body += words(0, 1, 0, 0, 0, 0, 0, 2058 + 108 + 1 + 6 + 2 + 5)
    body += function_record(0, 0, [block([], op(82))])
    for i in range(1, 2048):
        body += function_record(1, 0, [block([], op(37, 4, i + 1), op(82, 0, 0))])
    body += function_record(1, 0, [block([], op(5, 8), op(1, 4, 43), op(82, 0, 1))])
    for target in (2050, 2049, 2052):
        body += function_record(1, 0, [block([], op(37, 4, target), op(82, 0, 0))])
    body += function_record(1, 0, [block([], op(5, 8), op(37, 4, 2051), op(82, 0, 1))])
    # Later block dominates an earlier serialized use, requiring declaration
    # indexing, dominance validation, shared re-emission and scratch clearing.
    for count in (3, 1, 97):
        blocks = [block([], op(1, 4, 43), op(82, 0, 0))]
        if count > 1:
            blocks = [block([], op(80, 0, 2, 0)),
                      block([], op(12, 4, 1, 2), op(82, 0, 0)),
                      block([], op(1, 4, 43), op(1, 4, 0), op(80, 0, 3 if count > 3 else 1, 0))]
            blocks += [block([], op(80, 0, j + 1 if j + 1 < count else 1, 0))
                       for j in range(3, count)]
        body += function_record(1, 0, blocks)
    # A shared definition triggers replay. BOX/proven UNBOX alias a local
    # scratch slot across many dead results; its lifetime must be extended.
    operations = [op(1, 4, 7), op(1, 4, 43), op(6, 8, 1)]
    operations += [op(1, 4, i) for i in range(64)]
    operations += [op(7, 4, 2), op(80, 0, 2, 1, 67)]
    body += function_record(1, 0, [
        block([], op(80, 0, 1, 0)), block([], *operations),
        block([4], op(12, 4, 68, 0), op(82, 0, 69))])
    # Adjacent live regions overlap, but nonadjacent definitions can share
    # homes. Keeping one permanent slot per definition would need 96 slots.
    # Cross several bitmap words to exercise sparse reuse.
    # Overlapping backward spans and a gap between them. The false entry
    # condition keeps execution finite. Each repeated operand uses one home.
    blocks = [block([], op(1, 1, 0), op(80, 0, 1, 0))]
    previous, next_id = None, 1
    for b in range(1, 97):
        operations = []
        if previous is not None:
            operations.append(op(12, 4, previous, previous))
            next_id += 1
        operations.append(op(1, 4, 43))
        previous = next_id
        next_id += 1
        target = 1 if b < 33 else 65 if b >= 65 else None
        edge = op(81, 0, 0, target, 0, b + 1, 0) if target else op(80, 0, b + 1, 0)
        blocks.append(block([], *operations, edge))
    blocks.append(block([], op(82, 0, previous)))
    body += function_record(1, 0, blocks)
    # Every three-slot parallel transfer, including duplicate sources,
    # identities, overlapping shifts and cycles. Use three separate octal
    # digits so each result records the exact order of the transferred slots.
    for edge in product(range(3), repeat=3):
        body += function_record(1, 0, [
            block([], op(80, 0, 1, 0)),
            block([], op(1, 4, 1), op(1, 4, 8), op(1, 4, 64), op(80, 0, 2, 3, *edge)),
            block([4, 4, 4], op(12, 4, 3, 3), op(12, 4, 6, 4), op(12, 4, 7, 7),
                  op(12, 4, 8, 5), op(82, 0, 9))])
    # Serialize the destination first to exercise the same transfers with
    # fixed parameter slots, including cycles that require a scratch slot.
    for edge in product(range(3), repeat=3):
        body += function_record(1, 0, [
            block([], op(80, 0, 2, 0)),
            block([4, 4, 4], op(12, 4, 0, 0), op(12, 4, 3, 1), op(12, 4, 4, 4),
                  op(12, 4, 5, 2), op(82, 0, 6)),
            block([], op(1, 4, 1), op(1, 4, 8), op(1, 4, 64),
                  op(80, 0, 1, 3, *(7 + i for i in edge)))])
    # Move between disjoint live regions through a scope exit. A shared
    # target parameter is read in the following block. A local one can
    # instead keep its incoming register if no shared value needs it.
    for shared in (True, False):
        for edge in product(range(3), repeat=3):
            blocks = [block([], op(80, 0, 1, 0)),
                      block([], op(1, 4, 1), op(1, 4, 8), op(1, 4, 64), op(80, 0, 2, 0)),
                      block([], op(87, 0, 3, 3, *edge))]
            if shared:
                blocks.append(block([4, 4, 4], op(80, 0, 4, 0)))
            blocks.append(block([] if shared else [4, 4, 4], op(12, 4, 3, 3),
                                op(12, 4, 6, 4), op(12, 4, 7, 7), op(12, 4, 8, 5),
                                op(82, 0, 9)))
            body += function_record(1, 0, blocks)
    # Repeated calls cross the step threshold. Keep the stride and scaled
    # offset live after unsigned wraparound, then read the stored result back.
    body += function_record(1, 0, [block([], op(1, 4, 16), op(65, 4, 8, 0),
        op(1, 4, 51), op(1, 4, 0xfffffffe), op(1, 4, 8), op(14, 4, 3, 4),
        op(12, 4, 2, 5), op(12, 4, 6, 4), op(12, 4, 7, 5), op(48, 0, 2, 1, 8),
        # Store the first slot's address in the second slot. The second load
        # consumes the first load's result on both cold and planned paths.
        op(1, 4, 4), op(12, 4, 1, 9), op(48, 0, 2, 10, 1),
        op(47, 4, 4, 10), op(47, 4, 4, 11), op(65, 0, 9, 0), op(82, 0, 12))])
    # Test both successors of loaded equality, inequality and unsigned bounds.
    # For the bound, load both operands so the comparison uses registers.
    for predicate in (0, 1, 6):
        for value in (27, 0xffffffff):
            ops = [op(1, 4, 16), op(65, 4, 8, 0), op(1, 4, value),
                   op(48, 0, 2, 1, 2), op(1, 4, 4), op(12, 4, 1, 3),
                   op(1, 4, 28), op(48, 0, 2, 4, 5), op(47, 4, 4, 1),
                   op(47, 4, 4, 4) if predicate == 6 else op(1, 4, 27),
                   op(27, 1, predicate, 6, 7), op(81, 0, 8, 1, 0, 2, 0)]
            body += function_record(1, 0, [block([], *ops),
                block([], op(65, 0, 9, 0), op(1, 4, 31), op(82, 0, 9)),
                block([], op(65, 0, 9, 0), op(1, 4, 37), op(82, 0, 10))])
    # A negated condition branches immediately, then branches again in a
    # successor. Both uses must observe the same value, on either path.
    for predicate in (0, 1):
        body += function_record(1, 0, [
            block([], op(80, 0, 1, 0)),
            block([], op(1, 4, 7), op(27, 1, predicate, 0, 0), op(29, 1, 1),
                  op(81, 0, 2, 2, 0, 3, 0)),
            block([], op(81, 0, 2, 4, 0, 6, 0)),
            block([], op(81, 0, 2, 6, 0, 5, 0)),
            block([], op(1, 4, 31), op(82, 0, 3)),
            block([], op(1, 4, 37), op(82, 0, 4)),
            block([], op(1, 4, 0), op(82, 0, 5))])
    # A boxed parameter takes over a previously occupied home at scope exit.
    # The release of the previous value must not erase the incoming argument.
    body += function_record(1, 0, [
        block([], op(80, 0, 1, 0)),
        block([], op(1, 4, 43), op(27, 1, 0, 0, 0), op(6, 8, 1), op(80, 0, 2, 0)),
        block([], op(87, 0, 3, 1, 2)),
        block([8], op(80, 0, 4, 0)),
        block([], op(7, 1, 3), op(81, 0, 4, 5, 0, 6, 0)),
        block([], op(1, 4, 43), op(82, 0, 5)),
        block([], op(1, 4, 0), op(82, 0, 6))])
    # A longer predecessor leaves a text reference in slot one. The next
    # block writes a scalar in slot zero, then releases both but not the
    # scalar-only tail above them.
    body += function_record(1, 0, [
        block([], op(80, 0, 1, 0)),
        block([], op(1, 4, 10), op(2, 9, 0), op(1, 4, 11), op(80, 0, 2, 0)),
        block([], op(1, 4, 12), op(87, 0, 3, 0)),
        block([], op(1, 4, 43), op(82, 0, 4))])
    # A backward transfer swaps two text parameters using a third slot.
    body += function_record(1, 0, [
        block([], op(80, 0, 2, 0)),
        block([9, 9], op(1, 4, 43), op(82, 0, 2)),
        block([], op(2, 9, 0), op(2, 9, 0), op(87, 0, 1, 2, 4, 3))])
    # Resolve a boxed value's type before its defining block is decoded.
    # Replay must retain the shared slot while unboxing the forward use.
    body += function_record(1, 0, [
        block([], op(80, 0, 2, 0)),
        block([], op(7, 4, 2), op(82, 0, 0)),
        block([], op(1, 4, 43), op(6, 8, 1), op(80, 0, 1, 0))])
    # Keep an argument and an entry value live while a shared definition
    # crosses a scope exit and a scratch slot is reused in the last block.
    body += function_record(2, 0, [
        block([4], op(1, 4, 5), op(80, 0, 1, 0)),
        block([], op(1, 4, 20), op(1, 4, 99), op(87, 0, 2, 0)),
        block([], op(12, 4, 0, 1), op(12, 4, 4, 2), op(82, 0, 5))])
    body += words(0, 0, 0xffffffff, 0xffffffff, 0)
    image = output / 'decoder-graph.zx'
    image.write_bytes(envelope(1, body))
    rejection = output / 'decoder-rejection.zx'
    rejection.write_bytes(next(data for name, valid, data in intrinsic_fixtures()
                               if name == 'rev1-guard-14' and not valid))
    try:
        flags = [os.environ.get('CC', 'cc'), '-std=c11', '-DZX_PORTABLE',
                 '-D_DEFAULT_SOURCE', '-Isrc', '-I' + str(SPEC / 'src'), '-O1']
        objects = []
        if args.sanitize:
            flags += ['-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-g']
            for name in ('load', 'protect', 'execute'):
                target = str(output / (name + '-sanitize.o'))
                objects.append(target)
                subprocess.run([*flags, '-c', 'src/zx/' + name + '.c', '-o', target],
                               cwd=ROOT, check=True)
        count = []
        if sys.platform.startswith('linux') and not args.sanitize:
            count = ['-DCOUNT_DECODE_ALLOCATIONS', '-pthread',
                     '-Wl,--wrap=calloc,--wrap=malloc,--wrap=realloc']
        subprocess.run([*flags, *count, 'tests/decoder_graph.c', *objects,
                        'src/zx/context.c', str(args.archive.resolve()),
                        '-lm', '-o', str(output / 'decoder-graph')], cwd=ROOT, check=True)
        subprocess.run([str(output / 'decoder-graph'), str(image), str(rejection)],
                       cwd=ROOT, check=True, timeout=60)
        reader = output / 'decoder-rejection'
        subprocess.run([*flags, 'tests/reader.c', *objects, 'src/zx/context.c',
                        str(args.archive.resolve()), '-lm', '-o', str(reader)],
                       cwd=ROOT, check=True)
        result = subprocess.run([str(reader), str(rejection), '--resident-decode'],
                                capture_output=True, timeout=30)
        assert result.returncode == 1 and result.stderr.endswith(
            b'(ZX01 unknown or retired guard selector at byte 199)\n'), result.stderr
        print('PASS existing rejection diagnostic unchanged; decoder scratch released')
    finally:
        image.unlink()
        rejection.unlink()


if __name__ == '__main__':
    main()
