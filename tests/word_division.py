"""Exercise hot unsigned constant division and the signed and dynamic paths."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(os.environ.get('ZIRAN_ROOT', Path(__file__).resolve().parents[2])).resolve()
DIVISORS = (1, 2, 3, 32, 256, 65536, 1 << 31, 0xffffffff)


def run(tmp, body):
    source, image = Path(tmp) / 'divide.c', Path(tmp) / 'divide.zx'
    source.write_text('''#include <stdio.h>
int main(void) {
  unsigned sum = 0;
  for (unsigned i = 0; i < 4096; i++) {
    unsigned x = 0xffffffffu - i * 2654435761u;
    int y = -(int)i;
''' + body + '''
  }
  printf("%u\\n", sum);
  return 0;
}
''')
    subprocess.run([ROOT / 'build/ziran-compile', 'encode', source, '-o', image],
                   check=True, cwd=ROOT, timeout=30)
    return subprocess.run([ROOT / 'build/zx-core', image], capture_output=True, timeout=10)


def main():
    with tempfile.TemporaryDirectory(prefix='zx-divide-') as tmp:
        body = ''.join(f'    sum += (x / {d}u) ^ (x % {d}u);\n' for d in DIVISORS)
        result = run(tmp, body + '    sum += (unsigned)(y / 32 + y % 32);')
        expected = 0
        for i in range(4096):
            x = (0xffffffff - i * 2654435761) & 0xffffffff
            expected += sum((x // d) ^ (x % d) for d in DIVISORS) - i // 32 - i % 32
        assert result.returncode == 0 and not result.stderr, result
        assert result.stdout == f'{expected & 0xffffffff}\n'.encode(), result
        for op in ('/', '%'):
            result = run(tmp, f'    sum += x {op} (4095u - i);')
            assert result.returncode and b'division by zero' in result.stderr, result


if __name__ == '__main__':
    main()
