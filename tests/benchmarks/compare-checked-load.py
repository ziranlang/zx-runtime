#!/usr/bin/env python3
"""Alternate two checked-load executables over identical saved images."""
import argparse
import csv
import hashlib
import json
from pathlib import Path
import statistics
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('baseline', type=Path)
    parser.add_argument('candidate', type=Path)
    parser.add_argument('images', nargs='+', type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--rounds', type=int, default=8)
    parser.add_argument('--iterations', type=int, default=31)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    report = []
    for number, image in enumerate(args.images):
        samples = dict(baseline=[], candidate=[])
        for trial in range(args.rounds):
            order = ('baseline', 'candidate') if trial % 2 == 0 else ('candidate', 'baseline')
            for name in order:
                result = subprocess.run([str(getattr(args, name).resolve()), str(image.resolve()),
                                         str(args.iterations)], text=True, capture_output=True,
                                        timeout=180, check=True)
                (args.output / f'{number}-{trial}-{name}.csv').write_text(result.stdout)
                samples[name].extend(list(csv.DictReader(result.stdout.splitlines()))[1:])
        record = dict(image=str(image), sha256=hashlib.sha256(image.read_bytes()).hexdigest(),
                      rounds=args.rounds, samples_per_version=len(samples['baseline']))
        for field in ('load_wall_ms', 'load_cpu_ms', 'dispose_wall_ms'):
            medians = {name: statistics.median(float(row[field]) for row in rows)
                       for name, rows in samples.items()}
            record[field] = dict(**medians, reduction_percent=
                                 100 * (1 - medians['candidate'] / medians['baseline']))
        report.append(record)
        print(json.dumps(record), flush=True)
    (args.output / 'summary.json').write_text(json.dumps(report, indent=2) + '\n')


if __name__ == '__main__':
    main()
