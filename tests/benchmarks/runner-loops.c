/* Exercise the private loops with the same buffers across revisions. */
#include "../../src/zx/value.c"
#include <assert.h>
#include <time.h>
#include <stdio.h>

enum { N = 16384, REPS = 2048 };

static unsigned char data[N * 8 + 1], output[N * 8 + 1];
static uint16_t units[N];
static char encoded[N * 3 + 1];
static ZxValue roots[N];
static volatile double sink;
#define MEASURE(label, body)                                                           \
  do {                                                                                 \
    clock_t start = clock();                                                           \
    for (int pass = 0; pass < REPS; pass++) {                                          \
      __asm__ volatile("" ::: "memory");                                               \
      body;                                                                            \
    }                                                                                  \
    printf("%s %.3f ns/item\n", label,                                                 \
           1e9 * (clock() - start) / CLOCKS_PER_SEC / REPS / N);                       \
  } while (0)

int main(void) {
  NumericView v = {.span.data = data + 1, .length = N, .width = 1, .kind = ZX_TA_U8};
  NumericView other = v;
  other.span.data = output + 1;
  for (size_t i = 0; i < N; i++) {
    units[i] = 128 + i % 1920;
    roots[i] = zx_number(i);
    data[i + 1] = i % 251;
  }
#ifdef ZX_LINUX_TEXT_SSE2
  if (__builtin_cpu_supports("avx512f")) {
    for (size_t n = 0; n <= 97; n++) {
      assert(scalar_prefix(roots, n) == n / 16 * 16);
      for (size_t i = 0; i < n; i++) {
        for (int tag = -2; tag <= ZX_CELL; tag++) {
          roots[i].type = tag;
          size_t stop = tag < 0 || tag >= ZX_STRING ? i : n;
          assert(scalar_prefix(roots, n) == stop / 16 * 16);
        }
        roots[i] = zx_number(i);
      }
    }
  }
#endif
  ZxHeap h = {.text = units, .length = N};
  assert(zx_encode_utf8(&h, encoded) == 2 * N);
  MEASURE("search", sink = view_search(&v, 253, 0, 1, 0));
  MEASURE("reverse", view_reverse(&v, &other));
  MEASURE("UTF-8 decode", sink = decode_utf8(encoded, 2 * N, units));
  MEASURE("UTF-8 encode", sink = zx_encode_utf8(&h, encoded));
  ZxHeap *head = NULL;
  MEASURE("trace numeric roots", mark_values(&head, roots, N));
  assert(!head);
  return 0;
}
