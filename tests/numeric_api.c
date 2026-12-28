#include "zx/runtime.h"
#include "zx/numeric_views.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static int entropy(void *host, unsigned char *bytes, size_t size) {
  assert(size == sizeof(uint64_t));
  memcpy(bytes, host, size);
  return 1;
}

static double numeric(ZxRuntime *runtime, unsigned id, double x, double y,
                      size_t count) {
  ZxValue arguments[] = {zx_number(x), zx_number(y)};
  ZxValue result = zx_call(runtime, zx_builtin(runtime, id), arguments, count);
  assert(result.type == ZX_NUMBER);
  return result.number;
}

static void buffer_storage(ZxRuntime *r) {
  ZxValue samples = zx_numeric_array(r, ZX_TA_F32, NULL, 0);
  ZxValue fixed = zx_view_storage(samples);
  assert(!zx_buffer_fixed_private(samples));
  assert(zx_buffer_fixed_private(fixed));
  zx_buffer_detach(fixed);
  assert(!zx_buffer_attached(fixed) && zx_buffer_fixed_private(fixed));

  ZxValue key = zx_utf8(r, "maxByteLength"), limit = zx_number(8);
  ZxValue args[] = {zx_number(ZX_TA_BUFFER), zx_number(ZX_TA_NEW), limit,
                    zx_object(r, &key, &limit, 1)};
  ZxValue make = zx_builtin(r, ZX_BUILTIN_NUMERIC_ARRAY);
  ZxValue resizable = zx_call(r, make, args, 4);
  assert(!zx_buffer_fixed_private(resizable));
  zx_buffer_detach(resizable);
  assert(!zx_buffer_fixed_private(resizable));
  args[0] = zx_number(ZX_TA_SHARED_BUFFER);
  assert(!zx_buffer_fixed_private(zx_call(r, make, args, 3)));
  assert(!zx_buffer_fixed_private(zx_linear_buffer(r, zx_void(), 8, 1)));
  assert(zx_buffer_fixed_private(zx_linear_buffer(r, zx_void(), 8, 0)));
}

int main(int argc, char **argv) {
  ZxRuntime runtime = {0};
  if (argc == 2) {
    ZxValue argument = zx_utf8(&runtime, "-2");
    if (!strcmp(argv[1], "text")) {
      zx_call(&runtime, zx_builtin(&runtime, 8), &argument, 1);
    } else if (!strcmp(argv[1], "reduction")) {
      ZxValue items[] = {zx_number(NAN), zx_number(2), argument};
      zx_call(&runtime, zx_builtin(&runtime, 10), items, 3);
    } else if (!strcmp(argv[1], "random-extra")) {
      numeric(&runtime, ZX_BUILTIN_RANDOM, 1, 0, 1);
    } else if (!strcmp(argv[1], "random-unavailable")) {
      numeric(&runtime, ZX_BUILTIN_RANDOM, 0, 0, 0);
    } else if (!strcmp(argv[1], "missing")) {
      numeric(&runtime, 8, 0, 0, 0);
    } else if (!strcmp(argv[1], "extra")) {
      numeric(&runtime, 8, 2, 3, 2);
    } else if (!strcmp(argv[1], "binary")) {
      numeric(&runtime, ZX_BUILTIN_POW, 2, 0, 1);
    } else {
      return 2;
    }
    return 3;
  }
  buffer_storage(&runtime);
  unsigned unary = 0, binary = 0;
  for (unsigned id = 0; id < ZX_BUILTIN_COUNT; id++) {
    unsigned inputs = zx_fixed_numeric_arity(id);
    if (inputs) {
      assert(inputs == zx_builtin_arity(id));
      assert(inputs == 1 || inputs == 2);
      unary += inputs == 1;
      binary += inputs == 2;
      numeric(&runtime, id, 1, 1, inputs);
    }
  }
  assert(unary == 29 && binary == 3);
  assert(!zx_fixed_numeric_arity(10) && !zx_fixed_numeric_arity(11));
  assert(!zx_fixed_numeric_arity(ZX_BUILTIN_HYPOT));
  assert(!zx_fixed_numeric_arity(ZX_BUILTIN_RANDOM));
  assert(!zx_fixed_numeric_arity(UINT32_MAX));
  uint64_t bits = 0;
  runtime.host = &bits;
  runtime.random_bytes = entropy;
  assert(numeric(&runtime, ZX_BUILTIN_RANDOM, 0, 0, 0) == 0);
  bits = UINT64_C(1) << 63;
  assert(numeric(&runtime, ZX_BUILTIN_RANDOM, 0, 0, 0) == 0.5);
  bits = UINT64_MAX;
  assert(numeric(&runtime, ZX_BUILTIN_RANDOM, 0, 0, 0) == 1 - 0x1p-53);
  assert(numeric(&runtime, 8, -43, 0, 1) == 43);
  assert(numeric(&runtime, ZX_BUILTIN_POW, 2, 8, 2) == 256);
  /* libm's numeric operation stays separate from ECMAScript pow policy. */
  assert(numeric(&runtime, ZX_BUILTIN_POW, -1, INFINITY, 2) == 1);
  assert(numeric(&runtime, 10, 0, 0, 0) == INFINITY);
  assert(numeric(&runtime, 11, 0, 0, 0) == -INFINITY);
  assert(signbit(numeric(&runtime, 10, 0, -0.0, 2)));
  assert(!signbit(numeric(&runtime, 11, -0.0, 0, 2)));
  assert(numeric(&runtime, ZX_BUILTIN_HYPOT, INFINITY, NAN, 2) == INFINITY);
  assert(numeric(&runtime, ZX_BUILTIN_CLZ32, 0, 0, 1) == 32);
  assert(numeric(&runtime, ZX_BUILTIN_IMUL, 4294967295.0, 5, 2) == -5);
  ZxValue items[] = {zx_number(3), zx_number(4), zx_number(-12)};
  assert(zx_call(&runtime, zx_builtin(&runtime, 10), items, 3).number == -12);
  assert(zx_call(&runtime, zx_builtin(&runtime, 11), items, 3).number == 4);
  assert(zx_call(&runtime, zx_builtin(&runtime, ZX_BUILTIN_HYPOT), items, 3).number ==
         13);
  assert(numeric(&runtime, ZX_BUILTIN_SIN, 0, 0, 1) == 0);
  assert(numeric(&runtime, ZX_BUILTIN_COS, 0, 0, 1) == 1);
  assert(numeric(&runtime, ZX_BUILTIN_TAN, 0, 0, 1) == 0);
  assert(numeric(&runtime, ZX_BUILTIN_ACOSH, 1, 0, 1) == 0);
  zx_dispose(&runtime);
  puts("PASS typed numeric API, raw pow and signed reduction identities");
  return 0;
}
