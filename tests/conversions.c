/* The internal bit-cast selector must never become a wire conversion mode. */
#include "zx/image.h"
#include "zx/runtime.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void put(unsigned char *bytes, size_t *at, uint32_t value) {
  for (unsigned i = 0; i < 4; i++) {
    bytes[(*at)++] = (unsigned char)(value >> (8 * i));
  }
}

static void check(uint32_t op, uint32_t mode, uint32_t from, uint32_t to, int valid) {
  /* A void initializer and a separate function converting a zero constant.
     Keep the operation out of the initializer to exercise first-call decode. */
  unsigned char bytes[256] = {0};
  uint32_t prefix[] = {0, 1, 0, ZX01_FEATURES, 1};
  size_t at = 0;
  for (size_t i = 0; i < sizeof prefix / sizeof *prefix; i++) {
    put(bytes, &at, prefix[i]);
  }
  uint16_t name = 'm';
  at += zx01_encode_text(bytes + at, sizeof bytes - at, &name, 1);
  uint32_t tables[] = {0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 2};
  for (size_t i = 0; i < sizeof tables / sizeof *tables; i++) {
    put(bytes, &at, tables[i]);
  }
  for (int body = 0; body < 2; body++) {
    size_t start = at;
    put(bytes, &at, 0);
    for (int field = 0; field < 4; field++) {
      put(bytes, &at, 0);
    }
    put(bytes, &at, 1);
    at += zx01_encode_block(bytes + at, sizeof bytes - at, NULL, 0, body ? 3 : 1);
    if (body) {
      uint32_t zero[2] = {0}, args[2] = {mode, 0};
      uint32_t width = from == ZX01_I64 || from == ZX01_F64 ? 2 : 1;
      at += zx01_encode_instruction(bytes + at, sizeof bytes - at, ZX01_CONST, from,
                                    zero, width, 0);
      at += zx01_encode_instruction(bytes + at, sizeof bytes - at, op, to, args,
                                    op == ZX01_BITS ? 1 : 2, 1);
    }
    at += zx01_encode_instruction(bytes + at, sizeof bytes - at, ZX01_RETURN, ZX01_VOID,
                                  NULL, 0, body ? 2 : 0);
    while (at & 3) {
      bytes[at++] = 0;
    }
    size_t header = start;
    put(bytes, &header, (uint32_t)(at - start - 4));
  }
  uint32_t tail[] = {0, 0, UINT32_MAX, UINT32_MAX, 0};
  for (size_t i = 0; i < sizeof tail / sizeof *tail; i++) {
    put(bytes, &at, tail[i]);
  }
  size_t size_word = 8;
  put(bytes, &size_word, (uint32_t)at);
  memcpy(bytes, ZX_IMAGE_MAGIC, 4);

  ZxRuntime eager = {0}, resident = {0};
  char message[256];
  int loaded = zx_protected_load(&eager, bytes, at, message, sizeof message);
  if (!loaded) {
    assert(strstr(message, "invalid conversion"));
  }
  zx_dispose(&eager);

  ZxRuntime peer = {0};
  assert(zx_protected_load_borrowed(&peer, bytes, at, message, sizeof message) ==
         valid);
  if (!valid) {
    assert(strstr(message, "invalid conversion"));
  } else {
    assert(zx_protected_load_borrowed(&resident, bytes, at, message, sizeof message));
    assert(peer.program.mapped == bytes && resident.program.mapped == bytes);
    assert(peer.program.functions != resident.program.functions);
    zx_initialize(&peer);
    zx_lazy_function(&peer, 1);
    assert(!peer.program.functions[1].body && resident.program.functions[1].body);
  }
  zx_dispose(&peer);
  if (!valid) {
    zx_load_resident(&resident, bytes, at, NULL);
  }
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
  check(ZX01_CONVERT, 10, ZX01_F64, ZX01_I32, 1);
  check(ZX01_CONVERT, 10, ZX01_F32, ZX01_I32, 1);
  check(ZX01_CONVERT, 10, ZX01_F64, ZX01_I64, 0);
  check(ZX01_CONVERT, 10, ZX01_I64, ZX01_I32, 0);
  check(ZX01_CONVERT, 11, ZX01_F64, ZX01_I32, 0);
  puts("PASS eager and resident conversions 0-8 and 10, bits and rejected convert 9");
  return 0;
}
