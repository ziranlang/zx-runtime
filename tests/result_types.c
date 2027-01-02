/* Reused decode scratch must not contaminate later scalar/type decisions. */
#include "zx/image.h"
#include "zx/opcodes.h"
#include "zx/runtime.h"
#include <assert.h>
#include <stdlib.h>

static void binding(void *host, const ZxRuntime *runtime, uint32_t op, uint32_t id) {
  (void)runtime;
  assert(op == ZX_OP_BUILTIN && id == 8);
  (*(uint32_t *)host)++;
}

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
    uint32_t bindings_seen = 0;
    ZxImageBindings bindings = {&bindings_seen, binding};
    if (mode & 1) {
      zx_load_resident(&r, bytes, (size_t)size, &bindings);
    } else {
      zx_load_image(&r, bytes, (size_t)size, NULL, &bindings);
    }
    /* All 32 dynamic functions request the same builtin. */
    assert(bindings_seen == 1);
    assert(r.program.function_count == 65);
    static const uint16_t units[][4] = {
        {109},    {0},      {0, 65, 127},           {128, 255, 256, 65535},
        {0xd800}, {0xdc00}, {0xd83d, 0xde00, 65, 0}};
    static const uint32_t lengths[] = {1, 0, 3, 4, 1, 1, 4};
    assert(r.program.string_count == 7);
    for (uint32_t i = 0; i < 7; i++) {
      const ZxHeap *text = r.program.strings[i].heap;
      assert(text->length == lengths[i]);
      for (uint32_t j = 0; j < lengths[i]; j++) {
        assert(text->text[j] == units[i][j]);
      }
    }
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
