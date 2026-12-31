"""Check signed C exit statuses through a built SDK's saved-image runner."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(os.environ.get('ZIRAN_ROOT', Path(__file__).resolve().parents[2])).resolve()


def main():
    env = dict(os.environ, ZIRAN_ROOT=str(ROOT))
    with tempfile.TemporaryDirectory(prefix='zx-exit-') as tmp:
        src, image = Path(tmp) / 'exit.c', Path(tmp) / 'exit.zx'
        for code in (-2147483648, -2147483647, -128, -1, 0, 255, 2147483647):
            for terminate in ('return status;', '_Exit(status);', 'exit(status);'):
                src.write_text('#include <stdlib.h>\nint main(void) { '
                               f'volatile int status = {code}; {terminate} }}\n')
                subprocess.run([ROOT / 'build/ziran-compile', 'build', src, '--target', 'zx',
                                '-o', image], check=True, env=env, cwd=ROOT, timeout=30,
                               stdout=subprocess.DEVNULL)
                src.unlink()
                result = subprocess.run([ROOT / 'build/ziran-run', image], cwd=ROOT, env=env,
                                        timeout=30, capture_output=True)
                assert (result.returncode, result.stdout, result.stderr) == (
                    code & 255, b'', b''), (code, terminate, result)
                image.unlink()
    print('C return, _Exit and exit preserve all seven signed status boundaries')


if __name__ == '__main__':
    main()
