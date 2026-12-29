/* Direct and indexed reads of unaligned float and halfword data. */
#include "zx/heap.h"
#include "zx/ops01.h"
#include "zx/memory.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define I(op, ...)                                                                     \
  (ZxInstruction) {                                                                    \
    op, sizeof((uint32_t[]){__VA_ARGS__}) / 4, (uint32_t[]) {                          \
      __VA_ARGS__                                                                      \
    }                                                                                  \
  }

static void measure(unsigned kind, int indexed) {
  enum { READS = 128, CALLS = 50000 };

  ZxInstruction code[3 * READS + 3];
  unsigned n = 0;
  code[n++] = I(ZX_OP_ARGUMENT, 0, 0);
  code[n++] = I(ZX_OP_ARGUMENT, 1, 1);
  ZxInstruction plus = I(ZX_OP_I32, 2, ZX01_ADD, 0, 0, 1);
  ZxInstruction line = I(ZX_OP_LINE, 37);
  ZxInstruction load = I(ZX_OP_TYPED_LOAD, 2, kind, indexed ? 2 : 0);
  for (unsigned i = 0; i < READS; i++) {
    if (indexed) {
      code[n++] = plus;
    }
    code[n++] = line;
    code[n++] = load;
  }
  code[n++] = I(ZX_OP_RETURN, 2);
  ZxRuntime r = {0};
  unsigned char params[] = {ZX_NUMBER, ZX_NUMBER};
  ZxFunction f = {.arity = 2,
                  .locals = 2,
                  .registers = 3,
                  .parameters = params,
                  .length = n,
                  .code = code};
  ZxModule module = {0};
  ZxValue name = zx_string(&r, u"read", 4);
  r.program = (ZxProgram){.strings = &name,
                          .string_count = 1,
                          .modules = &module,
                          .module_count = 1,
                          .functions = &f,
                          .function_count = 1};
  ZxValue fn = zx_direct_closure(&r, 0), result;
  uint32_t at = zx_memory_alloc(&r.memory, 8) + 1;
  unsigned width = kind == ZX_LOAD_F32 ? 4 : 2;
  float value = -1.375f;
  uint16_t half = 0x8001;
  double expected = kind == ZX_LOAD_F32   ? value
                    : kind == ZX_LOAD_S16 ? 4294934529.
                                          : 32769.;
  memcpy(r.memory.base + at, kind == ZX_LOAD_F32 ? (void *)&value : (void *)&half,
         width);
  ZxValue args[] = {zx_number(at + indexed), zx_number(UINT32_MAX)};
  for (int i = 0; i < 32; i++) {
    result = zx_call_values(&r, fn, args, 2);
    assert(result.type == ZX_NUMBER && result.number == expected);
  }
  assert(r.steps->sites[0].tidied);
  printf("kind %u indexed %d ns/read", kind, indexed);
  for (int sample = 0; sample < 5; sample++) {
    clock_t start = clock();
    for (int i = 0; i < CALLS; i++) {
      result = zx_call_values(&r, fn, args, 2);
      assert(result.number == expected);
    }
    printf(" %.3f", 1e9 * (clock() - start) / CLOCKS_PER_SEC / CALLS / READS);
  }
  puts("");
  args[0] = zx_number(r.memory.size - width + 1 + indexed);
  assert(!zx_protected_call(&r, fn, args, 2, &result) && r.trapped);
  char *message = zx_to_utf8(&r, result);
  assert(!strncmp(message, "read:37:", 8));
  free(message);
  r.program = (ZxProgram){0};
  zx_dispose(&r);
}

int main(void) {
  for (int i = 0; i < 2; i++) {
    measure(ZX_LOAD_F32, i);
    measure(ZX_LOAD_U16, i);
    measure(ZX_LOAD_S16, i);
  }
  return 0;
}
