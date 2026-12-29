#include "../src/zx/value.c"
#include <assert.h>
#include <stdio.h>

int main(void) {
  uint16_t units[33], dest[35];
  char encoded[100], out[102];
  ZxHeap h = {.text = units};
  for (unsigned shift = 0; shift < 1920; shift++) {
    for (unsigned n = 0; n <= 33; n++) {
      h.length = n;
      for (unsigned i = 0; i < n; i++) {
        unsigned c = 128 + (shift + i * 317) % 1920;
        units[i] = c;
        encoded[2 * i] = (char)(0xc0 | (c >> 6));
        encoded[2 * i + 1] = (char)(0x80 | (c & 63));
      }
      memset(dest, 0x55, sizeof dest);
      memset(out, '!', sizeof out);
      assert(decode_utf8(encoded, n * 2, NULL) == n);
      assert(decode_utf8(encoded, n * 2, dest + 1) == n);
      assert(dest[0] == 0x5555 && dest[n + 1] == 0x5555 &&
             !memcmp(dest + 1, units, n * 2));
      assert(zx_encode_utf8(&h, out + 1) == n * 2);
      assert(out[0] == '!' && !out[n * 2 + 1] && out[n * 2 + 2] == '!' &&
             !memcmp(out + 1, encoded, n * 2));
    }
  }
#if defined(ZX_TEXT_SSE2) && defined(__x86_64__)
  for (unsigned lane = 0; lane < 8; lane++) {
    for (unsigned x = 0; x <= 65535; x++) {
      memset(encoded, 0, 16);
      for (int i = 0; i < 8; i++) {
        encoded[2 * i] = (char)0xc2;
        encoded[2 * i + 1] = (char)0x80;
        units[i] = 128;
      }
      encoded[2 * lane] = (char)x;
      encoded[2 * lane + 1] = (char)(x >> 8);
      units[lane] = x;
      int valid =
          (x & 255) >= 194 && (x & 255) <= 223 && (x >> 8) >= 128 && (x >> 8) <= 191;
      assert(decode_pairs(encoded, dest) == valid);
      assert(encode_pairs(units, out) == (x >= 128 && x < 2048));
    }
  }
#endif
  puts("UTF pairs ok");
}
