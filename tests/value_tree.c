/* Value trees: a plain value keeps its bytes through a round trip, and broken bytes
 * give an error or a value but never touch memory outside their buffer. */
#include "zx/runtime.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  const unsigned char *bytes;
  size_t size;
  ZxValue value;
} Read;

static uint32_t seed = 1;

static uint32_t draw(uint32_t limit) {
  seed ^= seed << 13;
  seed ^= seed >> 17;
  seed ^= seed << 5;
  return seed % limit;
}

static ZxValue text(ZxRuntime *r) {
  static const char *const words[] = {"",
                                      "a",
                                      "id",
                                      "__proto__",
                                      "7",
                                      "name",
                                      "l\303\255nea",
                                      "10",
                                      "\360\237\230\200"};
  if (draw(4)) {
    return zx_utf8(r, words[draw(9)]);
  }
  char bytes[80];
  size_t size = draw(80);
  for (size_t i = 0; i < size; i++) {
    bytes[i] = (char)(32 + draw(95));
  }
  return zx_utf8_bytes(r, bytes, size);
}

static ZxValue plain(ZxRuntime *r, int depth) {
  static const double numbers[] = {0,
                                   -0.0,
                                   1,
                                   -1,
                                   268435455,
                                   268435456,
                                   -268435456,
                                   -268435457,
                                   0.1,
                                   5e-324,
                                   1.7976931348623157e308};
  switch (draw(depth < 6 ? 9 : 6)) {
  case 0:
    return zx_void();
  case 1:
    return (ZxValue){.type = ZX_NULL};
  case 2:
    return zx_boolean((int)draw(2));
  case 3:
    return zx_number(numbers[draw(11)]);
  case 4:
    return zx_number((double)draw(100000));
  case 5:
    return text(r);
  case 6:
  case 7: {
    ZxValue record = zx_object(r, NULL, NULL, 0);
    for (uint32_t i = draw(24); i; i--) {
      zx_set(r, record, zx_text(r, zx_number(draw(40))), plain(r, depth + 2));
    }
    return record;
  }
  default: {
    ZxValue items[8];
    size_t count = draw(9);
    for (size_t i = 0; i < count; i++) {
      items[i] = plain(r, depth + 1);
    }
    return zx_array(r, items, count);
  }
  }
}

static unsigned char *exact(ZxRuntime *r, ZxValue value, size_t *size) {
  int32_t needed = zx_tree_write(r, value, NULL, 0);
  assert(needed >= 4 && needed % 4 == 0);
  unsigned char *bytes = malloc((size_t)needed);
  assert(bytes && zx_tree_write(r, value, bytes, (size_t)needed) == needed);
  /* Every smaller room gives the same size and stays inside its buffer. */
  size_t less = draw((uint32_t)needed);
  unsigned char *small = malloc(less ? less : 1);
  assert(small && zx_tree_write(r, value, small, less) == needed);
  free(small);
  *size = (size_t)needed;
  return bytes;
}

static ZxRuntime runtime;

static void read_tree(void *state) {
  Read *read = state;
  read->value = zx_tree_read(&runtime, read->bytes, read->size);
}

int main(void) {
  ZxRuntime *r = &runtime;
  unsigned refused = 0, accepted = 0;
  for (int round = 0; round < 4000; round++) {
    size_t size, again;
    unsigned char *bytes = exact(r, plain(r, 0), &size);
    Read read = {bytes, size, zx_void()};
    assert(zx_protected_image_decode(r, read_tree, &read));
    unsigned char *second = exact(r, read.value, &again);
    assert(again == size && !memcmp(bytes, second, size));
    free(second);
    for (int i = 0; i < 40; i++) {
      size_t length = draw(4) ? size : draw((uint32_t)size + 1);
      unsigned char *broken = malloc(length ? length : 1);
      assert(broken);
      memcpy(broken, bytes, length);
      for (uint32_t change = draw(3) + 1; length && change; change--) {
        size_t at = draw((uint32_t)length);
        broken[at] =
            (unsigned char)(draw(2) ? draw(256) : broken[at] ^ (1u << draw(8)));
      }
      read = (Read){broken, length, zx_void()};
      if (zx_protected_image_decode(r, read_tree, &read)) {
        accepted++;
        int32_t needed = zx_tree_write(r, read.value, NULL, 0);
        assert(needed >= 4 || needed == -1);
      } else {
        refused++;
      }
      free(broken);
    }
    free(bytes);
    if (round % 64 == 63) {
      zx_collect(r);
    }
  }
  assert(refused > 1000 && accepted > 1000);
  printf("PASS value trees: 4000 round trips, %u broken trees refused, %u read\n",
         refused, accepted);
  return 0;
}
