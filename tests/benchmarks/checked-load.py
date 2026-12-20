#!/usr/bin/env python3
"""Benchmark eager checked decode; never initializes or executes the image."""
import argparse
import csv
import hashlib
import json
from pathlib import Path
import shutil
import statistics
import subprocess
import zipfile

ROOT = Path(__file__).resolve().parents[2]


def run(*command, **kwargs):
    return subprocess.run([str(item) for item in command], cwd=ROOT, check=True,
                          text=True, **kwargs)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path, help='Saved .zx image or APK containing assets/app.zx')
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--iterations', type=int, default=31)
    parser.add_argument('--profile', action='store_true', help='gprof the checked loader translation unit')
    parser.add_argument('--loader-cc', help='Recompile only load.c with this compiler')
    parser.add_argument('--loader-revision', help='Use load.c/read01.h from this Git revision')
    parser.add_argument('--count-reallocations', action='store_true', help='Count allocations separately from timings')
    args = parser.parse_args()
    work = args.output.resolve()
    work.mkdir(parents=True, exist_ok=True)
    if args.image.suffix == '.apk':
        with zipfile.ZipFile(args.image) as apk:
            image = apk.read('assets/app.zx')
    else:
        image = args.image.read_bytes()
    source = work / 'input.zx'
    source.write_bytes(image)
    archive = work / 'libzx.a'
    shutil.copyfile(ROOT / 'build/libzx.a', archive)
    flags = ['-std=c11', '-DZX_PORTABLE', '-D_DEFAULT_SOURCE', '-Isrc', '-I.deps/spec/src', '-O2']
    if args.profile or args.loader_cc or args.loader_revision:
        loader = ROOT / 'src/zx/load.c'
        if args.loader_revision:
            for name in ('load.c', 'read01.h'):
                content = run('git', 'show', f'{args.loader_revision}:src/zx/{name}',
                              capture_output=True).stdout
                (work / name).write_text(content)
            loader = work / 'load.c'
        run(args.loader_cc or 'cc', *flags, '-Isrc/zx',
            *(['-pg', '-g'] if args.profile else []), '-c', loader, '-o', work / 'load.c.o')
        run('ar', 'r', archive, work / 'load.c.o')
    executable = work / 'checked-load'
    run('cc', *flags, *(['-pg'] if args.profile else []), 'tests/benchmarks/checked-load.c',
        *(['-DZX_LOAD_COUNT_REALLOCATIONS', '-Wl,--wrap=realloc', '-Wl,--wrap=calloc']
          if args.count_reallocations else []),
        'src/zx/context.c', archive, '-lm', '-o', executable)
    result = subprocess.run([str(executable), str(source), str(args.iterations)],
                            cwd=work, text=True, capture_output=True, check=True)
    (work / 'samples.csv').write_text(result.stdout)
    samples = list(csv.DictReader(result.stdout.splitlines()))
    # Keep first load separately; steady samples omit allocator/filesystem warmup.
    report = dict(image_sha256=hashlib.sha256(image).hexdigest(), image_bytes=len(image),
                  iterations=args.iterations, functions=int(samples[0]['functions']),
                  first_load_wall_ms=float(samples[0]['load_wall_ms']))
    steady = samples[1:] or samples
    for key in ('load_wall_ms', 'load_cpu_ms', 'dispose_wall_ms'):
        values = [float(sample[key]) for sample in steady]
        report[key] = dict(median=statistics.median(values), minimum=min(values), maximum=max(values))
    (work / 'summary.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))
    if result.stderr:
        (work / 'counts.txt').write_text(result.stderr)
        print(result.stderr.strip())
    if args.profile:
        profile = run('gprof', '-b', executable, work / 'gmon.out', capture_output=True).stdout
        (work / 'gprof.txt').write_text(profile)
        print(profile[:8000])


if __name__ == '__main__':
    main()
