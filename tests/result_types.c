/* Reused decode scratch must not contaminate later scalar/type decisions. */
#include "zx/image.h"
#include "zx/runtime.h"
#include <assert.h>
#include <stdlib.h>

int main(int argc, char **argv) {
  assert(argc == 2);
  FILE *file = fopen(argv[1], "rb");
  assert(file && !fseek(file, 0, SEEK_END));
  long size = ftell(file);
  assert(size > 0 && !fseek(file, 0, SEEK_SET));
  unsigned char *bytes = malloc((size_t)size);
  assert(bytes && fread(bytes, 1, (size_t)size, file) == (size_t)size && !fclose(file));
  for (int mode = 0; mode < 8; ++mode) {
    ZxRuntime r = {0};
    if (mode & 1) {
      zx_load_resident(&r, bytes, (size_t)size, NULL);
    } else {
      zx_load(&r, bytes, (size_t)size);
    }
    assert(r.program.function_count == 65);
    if (mode & 1) {
      for (uint32_t i = 1; i < r.program.function_count; ++i) {
        assert(!r.program.functions[i].decoded && !r.program.functions[i].types);
      }
    }
    zx_initialize(&r);
    for (uint32_t i = 1; i < r.program.function_count; ++i) {
      ZxValue result = zx_call(&r, zx_closure(&r, i, NULL, 0), NULL, 0);
      const ZxFunction *function = &r.program.functions[i];
      if (i & 1) {
        assert(result.type == ZX_NUMBER && result.number == 43);
        assert(function->types && function->types[0] == ZX01_I32);
        for (uint32_t j = 0; j < function->length; ++j) {
          assert(function->types[j + 1] == (j + 1 == function->length ? 0 : ZX01_I32));
        }
      } else {
        assert(result.type == ZX_NULL && !function->types);
      }
    }
    zx_dispose(&r);
    zx_dispose(&r);
  }
  free(bytes);
  puts("PASS growing/shrinking scalar and dynamic functions; eager/resident type "
       "metadata and execution");
  return 0;
}
