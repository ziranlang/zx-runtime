"""Restore locked files from public repositories or local Git objects."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tarfile
import tempfile
from urllib.parse import quote


def download(name, revision, wanted):
    # Gitea asks for a browser cookie on source archives. The mirror has the same commits.
    url = f'https://github.com/ziranlang/{name}/archive/{revision}.tar.gz'
    with tempfile.TemporaryFile() as archive:
        subprocess.run(['curl', '-fsSL', '--retry', '2', url], stdout=archive, check=True)
        archive.seek(0)
        with tarfile.open(fileobj=archive, mode='r|gz') as files:
            for entry in files:
                path = entry.name.partition('/')[2]
                if entry.isfile() and path in wanted:
                    yield path, files.extractfile(entry).read()


def selected(name, revision, wanted):
    """Fetch sparse dependencies without transferring unrelated repository assets."""
    base = f'https://git.waozi.xyz/ziran/{name}/raw/commit/{revision}/'
    with tempfile.TemporaryDirectory() as work:
        paths = list(wanted)
        for start in range(0, len(paths), 64):
            batch = paths[start:start + 64]
            command = ['curl', '-fsSL', '--retry', '2', '--parallel', '--parallel-max', '3',
                       '--connect-timeout', '20', '--max-time', '120']
            for i, path in enumerate(batch):
                command.extend(['-o', str(i), base + quote(path)])
            subprocess.run(command, cwd=work, check=True)
            for i, path in enumerate(batch):
                source = Path(work) / str(i)
                yield path, source.read_bytes()
                source.unlink()


def local(repo, revision, wanted):
    for path in wanted:
        yield path, subprocess.check_output(['git', '-C', repo, 'show', f'{revision}:{path}'])


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('cache', nargs='?', type=Path, help='read Git objects from this SDK')
parser.add_argument('--manifest', type=Path, default=Path('dependencies.json'))
parser.add_argument('--verify-only', action='store_true', help='check inputs without installing them')
args = parser.parse_args()
cache = args.cache.resolve() if args.cache else None
for name, pin in json.loads(args.manifest.read_text()).items():
    spec = name == 'zx-spec'
    folder = Path('.deps/spec') if spec else Path('modules') / name
    wanted = pin['files']
    print(f"Restoring {name} at {pin['commit']}", flush=True)
    if cache:
        files = local(cache / ('spec/zx-spec' if spec else folder), pin['commit'], wanted)
    elif pin.get('sparse'):
        files = selected(name, pin['commit'], wanted)
    else:
        files = download(name, pin['commit'], wanted)
    restored = set()
    for path, data in files:
        if hashlib.sha256(data).hexdigest() != wanted[path]:
            raise SystemExit(f'Incorrect content for {name}/{path}')
        if not args.verify_only:
            target = folder / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(data)
        restored.add(path)
    if restored != wanted.keys():
        raise SystemExit(f'Missing files from {name}: {wanted.keys() - restored}')
