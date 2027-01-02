"""Check partial vectors, unaligned byte sums, masks, and mixed register reuse."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(os.environ.get('ZIRAN_ROOT', Path(__file__).resolve().parents[2])).resolve()


def check(tmp, length, mask, start=0):
    source, image = Path(tmp) / 'ranges.c', Path(tmp) / 'ranges.zx'
    source.write_text(f'''#include <stdio.h>
static unsigned char bytes[{length + 1}];
static unsigned words[{length}];
int main(void) {{
  unsigned sum = 0xfffffff0u, total = 0x80000000u;
  double scaled = 0;
  unsigned char *p = bytes + 1;
  for (unsigned i = 0; i < {length}; i++) p[i] = 255u - i * 37u;
  for (unsigned i = 0; i < 4096; i++) {{
    for (unsigned j = {start}; j < {length}; j++) sum = (sum + p[j]) & {mask}u;
    for (unsigned j = {start}; j < {length}; j++) words[j] = (i + j) & {mask}u;
    for (unsigned j = {start}; j < {length}; j++) total = (total + words[j]) & {mask}u;
  }}
  for (unsigned i = 0; i < 10000; i++) scaled += (double)(i % 64u) * 0.125;
  printf("%u %u %u\\n", sum, total, (unsigned)(scaled * 8.0));
  return 0;
}}
''')
    subprocess.run([ROOT / 'build/ziran-compile', 'encode', source, '-o', image],
                   check=True, cwd=ROOT, timeout=30)
    result = subprocess.run([ROOT / 'build/zx-core', image], capture_output=True, timeout=10)
    byte_sum, total = 0xfffffff0, 0x80000000
    for i in range(4096):
        for j in range(start, length):
            byte_sum = (byte_sum + ((255 - j * 37) & 255)) & mask
            total = (total + ((i + j) & mask)) & mask
    scaled = sum(i % 64 for i in range(10000))
    assert result.returncode == 0 and not result.stderr, result
    assert result.stdout == f'{byte_sum} {total} {scaled}\n'.encode(), (length, mask, result)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='zx-ranges-') as tmp:
        for n in (1, 8, 9, 16, 17, 18, 33, 258):
            check(tmp, n, 65535)
        check(tmp, 42, 0xffffffff, 3)
        check(tmp, 19, 255, 19)
        check(tmp, 41, 65535, 40)
        check(tmp, 41, 0xf0f7)
