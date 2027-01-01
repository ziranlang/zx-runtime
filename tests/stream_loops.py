"""Check hot stream calls and repeated EOF with the SDK's headless runner."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(os.environ.get('ZIRAN_ROOT', Path(__file__).resolve().parents[2])).resolve()
PROGRAM = r'''#include <stdio.h>
static void transfer(void) {
  int byte;
  while ((byte = getchar()) != EOF) {
    putchar(byte);
  }
}
int main(void) {
  transfer();
  putchar('!');
  fflush(stdout);
  clearerr(stdin);
  transfer();
  return 0;
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix='zx-stream-') as tmp:
        source, image = Path(tmp) / 'loop.c', Path(tmp) / 'loop.zx'
        source.write_text(PROGRAM)
        subprocess.run([ROOT / 'build/ziran-compile', 'encode', source, '-o', image],
                       check=True, cwd=ROOT, timeout=30)
        for length in (0, 15, 16, 17, 4095, 4096, 4097, 65537):
            first = (bytes(range(256)) * 257)[:length]
            result = subprocess.run([ROOT / 'build/zx-core', image], input=first,
                                    capture_output=True, timeout=10)
            assert (result.returncode, result.stdout, result.stderr) == (0, first + b'!', b''), length


if __name__ == '__main__':
    main()
