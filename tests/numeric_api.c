#include "zx/runtime.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static double numeric(ZxRuntime *runtime, unsigned id, double x, double y,
                      size_t count) {
  ZxValue arguments[] = {zx_number(x), zx_number(y)};
  ZxValue result = zx_call(runtime, zx_builtin(runtime, id), arguments, count);
  assert(result.type == ZX_NUMBER);
  return result.number;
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
