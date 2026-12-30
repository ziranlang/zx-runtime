/* Exercise propagation without executing recursive cycles or a deep call stack. */
#include "zx/image.h"
#include "zx/opcodes.h"
#include "zx/runtime.h"
#include "zx/heap.h"
#include <assert.h>
#include <stdlib.h>

static void check_rejection(const char *path) {
  FILE *file = fopen(path, "rb");
  assert(file && !fseek(file, 0, SEEK_END));
  long size = ftell(file);
  assert(size > 0 && !fseek(file, 0, SEEK_SET));
  unsigned char *bytes = malloc((size_t)size);
  assert(bytes && fread(bytes, 1, (size_t)size, file) == (size_t)size && !fclose(file));
  ZxRuntime r = {0};
  zx_load_resident(&r, bytes, (size_t)size, NULL);
  zx_steps_replace(&r, 1, zx_interpret);
  for (unsigned attempt = 0; attempt < 8; attempt++) {
    assert(!zx_protected_lazy_decode(&r, 1));
    const ZxFunction *f = &r.program.functions[1];
    assert(!f->decoded && !f->code && !f->length && !f->registers);
    assert(f->locals == f->arity);
  }
  zx_initialize(&r);
  assert(r.program.functions[0].decoded);
  zx_dispose(&r);
  free(bytes);
}

int main(int argc, char **argv) {
  assert(argc == 3);
  check_rejection(argv[2]);
  FILE *file = fopen(argv[1], "rb");
  assert(file && !fseek(file, 0, SEEK_END));
  long size = ftell(file);
  assert(size > 0 && !fseek(file, 0, SEEK_SET));
  unsigned char *bytes = malloc((size_t)size);
  assert(bytes && fread(bytes, 1, (size_t)size, file) == (size_t)size && !fclose(file));
  for (int mode = 0; mode < 8; mode++) {
    ZxRuntime r = {0};
    if (mode & 1) {
      zx_load_resident(&r, bytes, (size_t)size, NULL);
    } else {
      zx_load(&r, bytes, (size_t)size);
    }
    assert(r.program.function_count == 2058 + 108 + 1 + 6 + 2 + 5);
    for (uint32_t i = 1; i < r.program.function_count; i++) {
      if (mode & 1) {
        assert(!r.program.functions[i].decoded);
        zx_steps_replace(&r, i, zx_interpret);
        assert(r.program.functions[i].body && !r.program.functions[i].decoded);
        zx_ready_function(&r, i);
        assert(r.program.functions[i].decoded &&
               r.program.functions[i].native == zx_interpret);
      }
      const ZxFunction *f = &r.program.functions[i];
      /* Forward chain to a dynamic body, a scalar cycle, a cycle with a
       * dynamic escape, and alternating block counts with shared SSA. Only a
       * dynamic value of its own costs a function its types, not a call. */
      int dynamic =
          i == 2048 || i == 2052 || i == 2056 ||
          (i >= r.program.function_count - 5 && i < r.program.function_count - 1);
      assert((f->types != NULL) == !dynamic);
      /* Stale text, a parallel-copy snapshot and scalar-only scratch. */
      uint32_t tail = r.program.function_count - i;
      if (tail == 4 || tail == 3 || tail == 1) {
        unsigned clears = 0;
        for (uint32_t pc = 0; pc < f->length; ++pc) {
          if (f->code[pc].op == ZX_OP_CLEAR) {
            assert(f->code[pc].args[1] == (tail == 4 ? 2u : tail == 3 ? 1u : 0u));
            clears++;
          }
        }
        assert(clears == 1);
      }
      /* Shared constants go straight to their persistent registers, even
         when the consuming block precedes its producer in the image. */
      /* Passing all three values in order needs no moves at either end. */
      if (i == 2053 || i == 2055 || i == 2057 || i == 2058 + 54 + 5 ||
          i == 2058 + 81 + 5) {
        for (uint32_t pc = 0; pc < f->length; pc++) {
          assert(f->code[pc].op != ZX_OP_MOVE);
        }
      }
      if (i >= 2056 && i < 2058 + 54) {
        assert(f->registers <= 8);
      }
    }
    zx_initialize(&r);
    for (uint32_t i = 2053; i < r.program.function_count; i++) {
      if (i == r.program.function_count - 1) {
        const ZxFunction *f = &r.program.functions[i];
        assert(f->code[0].op == ZX_OP_I32_ARGUMENT && f->code[0].args[0] == 0);
        for (unsigned n = 0; n < 32; n++) {
          ZxValue arg = zx_number(n);
          ZxValue sum = zx_call(&r, zx_closure(&r, i, NULL, 0), &arg, 1);
          assert(sum.type == ZX_NUMBER && sum.number == n + 25);
        }
        continue;
      }
      ZxValue result = zx_call(&r, zx_closure(&r, i, NULL, 0), NULL, 0);
      unsigned expected = i == 2056 ? 50 : 43;
      if (i >= 2058 + 108) {
        static const unsigned answers[] = {27, 31, 37, 37, 31, 31, 37,
                                           37, 31, 43, 43, 43, 43};
        expected = answers[i - (2058 + 108)];
        uint32_t top = r.memory.stack;
        for (int repeat = 0; repeat < 16; repeat++) {
          assert(result.type == ZX_NUMBER && result.number == expected);
          result = zx_call(&r, zx_closure(&r, i, NULL, 0), NULL, 0);
          assert(r.memory.stack == top);
        }
      } else if (i >= 2058) {
        unsigned edge = (i - 2058) % 27;
        expected = (4u << (3 * (edge / 9))) + (2u << (3 * (edge / 3 % 3))) +
                   (1u << (3 * (edge % 3)));
        for (int repeat = 0; repeat < 16; repeat++) {
          assert(result.type == ZX_NUMBER && result.number == expected);
          result = zx_call(&r, zx_closure(&r, i, NULL, 0), NULL, 0);
        }
      }
      assert(result.type == ZX_NUMBER && result.number == expected);
    }
    zx_dispose(&r);
  }
  free(bytes);
  puts("PASS scalar chains/cycles, CFG scratch/alias/home reuse, eager/cold and "
       "repeated loads; repeated checked-reader rejection cleanup");
}
