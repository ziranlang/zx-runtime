/* Build with NDK clang -Os -Isrc -I.deps/spec/src -ffunction-sections
   -fdata-sections -Wl,--gc-sections -lm. Add -U__ARM_NEON for the C baseline. */
#include "../../src/zx/value.c"
#include <assert.h>
#include <stdio.h>
#include <time.h>

static void check(void) {
  char bytes[96], out[112];
  uint16_t units[96];
  for (size_t i = 0; i < sizeof bytes; i++) {
    bytes[i] = (char)((i * 29) & 127);
  }
  for (size_t n = 0; n <= 65; n++) {
    for (size_t offset = 1; offset <= 16; offset++) {
      uint16_t *text = units + offset;
      memset(units, 0xcc, sizeof units);
      copy_ascii_prefix(bytes + offset, n, text);
      assert(text[-1] == 0xcccc && text[n] == 0xcccc);
      for (size_t j = 0; j < n; j++) {
        assert(text[j] == (unsigned char)bytes[offset + j]);
      }
      ZxHeap h = {.text = text, .length = n};
      memset(out, '!', sizeof out);
      assert(zx_encode_utf8(&h, out + offset) == n);
      assert(!memcmp(out + offset, bytes + offset, n));
      assert(out[offset - 1] == '!' && !out[offset + n] && out[offset + n + 1] == '!');
    }
  }

  // Alternate short ASCII runs and multibyte units through several blocks.
  for (size_t i = 0; i < 64; i += 2) {
    units[i] = 'x';
    units[i + 1] = 0x80;
    memcpy(bytes + 3 * (i / 2), "x\xc2\x80", 3);
  }
  ZxHeap mixed = {.text = units, .length = 64};
  memset(out, '!', sizeof out);
  assert(zx_encode_utf8(&mixed, out) == sizeof bytes);
  assert(!memcmp(out, bytes, sizeof bytes) && !out[96] && out[97] == '!');

  static const struct {
    uint16_t first, second;
    const char *utf8;
  } tests[] = {{128, 'a',
                "\xc2\x80"
                "a"},
               {0x20ac, 'a',
                "\xe2\x82\xac"
                "a"},
               {0xd83d, 0xde00, "\xf0\x9f\x98\x80"},
               {0xdc00, 'a',
                "\xef\xbf\xbd"
                "a"},
               {0xd800, 'a',
                "\xef\xbf\xbd"
                "a"},
               {0xffff, 'a',
                "\xef\xbf\xbf"
                "a"}};

  for (size_t k = 0; k < sizeof tests / sizeof *tests; k++) {
    for (size_t i = 0; i <= 62; i++) {
      for (size_t j = 0; j < 64; j++) {
        units[j] = 'a';
      }
      units[i] = tests[k].first;
      units[i + 1] = tests[k].second;
      ZxHeap h = {.text = units, .length = 64};
      size_t count = strlen(tests[k].utf8);
      memset(bytes, 'a', sizeof bytes);
      memcpy(bytes + i, tests[k].utf8, count);
      memset(out, '!', sizeof out);
#ifdef ZX_ANDROID_TEXT_NEON
      assert(!pack_ascii(units + i / 16 * 16, out));
      for (size_t j = 0; j < 16; j++) {
        assert(out[j] == '!');
      }
#endif
      assert(zx_encode_utf8(&h, out) == 62 + count);
      assert(!memcmp(bytes, out, 62 + count) && !out[62 + count] &&
             out[63 + count] == '!');
    }
  }
}

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
  return t.tv_sec * 1e9 + t.tv_nsec;
}

int main(void) {
  check();
  uint16_t text[4096];
  char bytes[4097];
  memset(bytes, 'x', sizeof bytes);
  /* Let the phone leave its idle frequency before timing tiny strings. */
  for (int round = 0; round < 2; round++) {
    for (size_t n = 1; n <= 4096; n *= 2) {
      ZxHeap h = {.text = text, .length = n};
      size_t reps = 4194304 / n;
      double start = now();
      for (size_t i = 0; i < reps; i++) {
        copy_ascii_prefix(bytes, n, text);
        __asm__ volatile("" : : "r"(text) : "memory");
      }
      double middle = now();
      for (size_t i = 0; i < reps; i++) {
        zx_encode_utf8(&h, bytes);
        __asm__ volatile("" : : "r"(bytes) : "memory");
      }
      double end = now();
      if (round) {
        printf("%zu units: widen %.2f, encode %.2f ns/unit\n", n,
               (middle - start) / (n * reps), (end - middle) / (n * reps));
      }
    }
  }
  return 0;
}
