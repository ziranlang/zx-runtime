/* The internal bit-cast selector must never become a wire conversion mode. */
#include "zx/image.h"
#include "zx/runtime.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(uint32_t op, uint32_t mode, uint32_t from, uint32_t to, int valid) {
  /* A void initializer and a separate function converting a zero constant.
     Keep the operation out of the initializer to exercise first-call decode. */
  static const uint32_t prefix[] = {
      0, 1, 0,   0,       /* header */
      1, 1, 'm', 0,       /* text and blobs */
      1, 0, 0,   0, 0,    /* () -> void, no imports */
      1, 0, 0,   0, 0, 0, /* module */
      2, 0, 0,   0, 0, 1, 0, 1, ZX01_RETURN, 0, 0, 0, 0, 1, 0, 3,
  };
  size_t n = sizeof prefix / sizeof *prefix;
  uint32_t words[sizeof prefix / sizeof *prefix + 12] = {0};
  memcpy(words, prefix, sizeof prefix);
  uint32_t width = from == ZX01_I64 || from == ZX01_F64 ? 2 : 1;
  words[n++] = zx_instruction_header(ZX01_CONST, from, width);
  n += width;
  words[n++] = zx_instruction_header(op, to, op == ZX01_BITS ? 1 : 2);
  if (op == ZX01_CONVERT) {
    words[n++] = mode;
  }
  words[n++] = 0;
  words[n++] = ZX01_RETURN;
  words[n++] = 0; /* resources */
  words[n++] = 0; /* root */
  words[n++] = UINT32_MAX;
  words[n++] = UINT32_MAX;
  words[n++] = 0; /* locations */
  words[2] = 4 * n;
  unsigned char bytes[sizeof words];
  memcpy(bytes, ZX_IMAGE_MAGIC, 4);
  for (size_t i = 4; i < 4 * n; i++) {
    bytes[i] = (unsigned char)(words[i / 4] >> (8 * (i % 4)));
  }

  ZxRuntime eager = {0}, resident = {0};
  char message[256];
  int loaded = zx_protected_load(&eager, bytes, 4 * n, message, sizeof message);
  if (!loaded) {
    assert(strstr(message, "invalid conversion"));
  }
  zx_dispose(&eager);

  zx_load_resident(&resident, bytes, 4 * n, NULL);
  zx_initialize(&resident);
  assert(resident.program.functions[1].body);
  ZxValue fn = zx_closure(&resident, 1, NULL, 0), result;
  int called = zx_protected_call(&resident, fn, NULL, 0, &result);
  if (loaded != valid || called != valid) {
    fprintf(stderr, "op %u mode %u (%u -> %u): expected %d, eager %d, resident %d\n",
            op, mode, from, to, valid, loaded, called);
    exit(1);
  }
  if (!called) {
    char *error = zx_to_utf8(&resident, result);
    assert(strstr(error, "invalid conversion"));
    free(error);
  }
  zx_dispose(&resident);
}

int main(void) {
  const uint32_t conversions[][2] = {
      {ZX01_I64, ZX01_I32}, {ZX01_I32, ZX01_I64}, {ZX01_I32, ZX01_I64},
      {ZX01_I32, ZX01_F32}, {ZX01_I64, ZX01_F64}, {ZX01_F32, ZX01_I32},
      {ZX01_F64, ZX01_I64}, {ZX01_F32, ZX01_F64}, {ZX01_F64, ZX01_F32},
  };
  for (uint32_t mode = 0; mode < 9; mode++) {
    check(ZX01_CONVERT, mode, conversions[mode][0], conversions[mode][1], 1);
  }
  const uint32_t casts[][2] = {{ZX01_I32, ZX01_F32},
                               {ZX01_F32, ZX01_I32},
                               {ZX01_I64, ZX01_F64},
                               {ZX01_F64, ZX01_I64}};
  for (size_t i = 0; i < 4; i++) {
    check(ZX01_BITS, 0, casts[i][0], casts[i][1], 1);
    check(ZX01_CONVERT, 9, casts[i][0], casts[i][1], 0);
  }
  puts("PASS eager and resident conversions 0-8, bits and rejected convert 9");
  return 0;
}
