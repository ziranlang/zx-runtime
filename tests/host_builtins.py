"""A host can put its own function in the place of a builtin, also for code that is hot."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(os.environ.get('ZIRAN_ROOT', Path(__file__).resolve().parents[2])).resolve()
PROGRAM = '''let last = 0;
function later(): boolean {
  const now = performance.now();
  const on = now >= last;
  last = now;
  return on;
}
export function main() {
  let count = 0;
  for (let i = 0; i < 5000; i++) if (later()) count++;
  console.log(count, typeof setTimeout);
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix='zx-host-') as tmp:
        source, image = Path(tmp) / 'clock.ts', Path(tmp) / 'clock.zx'
        source.write_text(PROGRAM)
        subprocess.run([ROOT / 'build/ziran-compile', 'encode', source, '-o', image],
                       check=True, cwd=ROOT, timeout=30)
        result = subprocess.run([ROOT / 'build/ziran-run', image], capture_output=True,
                                text=True, timeout=20)
        assert (result.returncode, result.stdout) == (0, '5000 function\n'), result


if __name__ == '__main__':
    main()
