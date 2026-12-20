"""Restore locked files from public Gitea archives or local Git objects."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile


def download(name, revision, wanted):
    url = f'https://git.waozi.xyz/ziran/{name}/archive/{revision}.tar.gz'
    with tempfile.TemporaryFile() as archive:
        subprocess.run(['curl', '-fsSL', '--retry', '2', url], stdout=archive, check=True)
        archive.seek(0)
        with tarfile.open(fileobj=archive, mode='r|gz') as files:
            for entry in files:
                path = entry.name.partition('/')[2]
                if entry.isfile() and path in wanted:
                    yield path, files.extractfile(entry).read()


def local(repo, revision, wanted):
    for path in wanted:
        yield path, subprocess.check_output(['git', '-C', repo, 'show', f'{revision}:{path}'])


cache = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else None
for name, pin in json.loads(Path('dependencies.json').read_text()).items():
    spec = name == 'zx-spec'
    folder = Path('.deps/spec') if spec else Path('modules') / name
    wanted = pin['files']
    print(f"Restoring {name} at {pin['commit']}", flush=True)
    if cache:
        files = local(cache / ('spec/zx-spec' if spec else folder), pin['commit'], wanted)
    else:
        files = download(name, pin['commit'], wanted)
    restored = set()
    for path, data in files:
        if hashlib.sha256(data).hexdigest() != wanted[path]:
            sys.exit(f'Incorrect content for {name}/{path}')
        target = folder / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
        restored.add(path)
    if restored != wanted.keys():
        sys.exit(f'Missing files from {name}: {wanted.keys() - restored}')
