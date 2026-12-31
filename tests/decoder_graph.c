/* Exercise propagation without executing recursive cycles or a deep call stack. */
#include "zx/image.h"
#include "zx/opcodes.h"
#include "zx/runtime.h"
#include "zx/heap.h"
#include <assert.h>
#include <stdlib.h>

#ifdef COUNT_DECODE_ALLOCATIONS
#include <pthread.h>

/* Count real allocator calls only during the first decode of each function. */
static _Thread_local unsigned allocations;
static _Thread_local pthread_barrier_t *begin_decode;
void *__real_calloc(size_t, size_t);
void *__real_malloc(size_t);
void *__real_realloc(void *, size_t);

void *__wrap_calloc(size_t n, size_t width) {
  allocations++;
  return __real_calloc(n, width);
}

void *__wrap_malloc(size_t size) {
  allocations++;
  return __real_malloc(size);
}

void *__wrap_realloc(void *p, size_t size) {
  allocations++;
  if (begin_decode) {
    /* Both readers must reach code allocation before either can finish. */
    pthread_barrier_t *barrier = begin_decode;
    begin_decode = NULL;
    int status = pthread_barrier_wait(barrier);
    assert(!status || status == PTHREAD_BARRIER_SERIAL_THREAD);
  }
  return __real_realloc(p, size);
}

typedef struct {
  ZxRuntime *r;
  pthread_barrier_t *barrier;
  uint32_t first;
} Decoder;

static void *decode_parallel(void *data) {
  Decoder *d = data;
  begin_decode = d->barrier;
  for (uint32_t i = d->first; i < 2048; i += 2) {
    zx_ready_function(d->r, i);
    const ZxFunction *f = &d->r->program.functions[i];
    assert(f->decoded && f->types && f->length == 2);
    assert(f->code[0].op == ZX_OP_DIRECT && f->code[0].args[1] == i + 1);
  }
  assert(!begin_decode);
  return NULL;
}

static void check_parallel(const unsigned char *bytes, size_t size) {
  ZxRuntime r = {0};
  zx_load_resident(&r, bytes, size, NULL);
  pthread_barrier_t barrier;
  pthread_t threads[2];
  Decoder readers[] = {{&r, &barrier, 1}, {&r, &barrier, 2}};
  assert(!pthread_barrier_init(&barrier, NULL, 2));
  for (unsigned i = 0; i < 2; ++i) {
    assert(!pthread_create(&threads[i], NULL, decode_parallel, &readers[i]));
  }
  for (unsigned i = 0; i < 2; ++i) {
    assert(!pthread_join(threads[i], NULL));
  }
  assert(!pthread_barrier_destroy(&barrier));
  zx_dispose(&r);
  puts("PASS concurrent first calls on the same image");
}
#endif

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
#ifdef COUNT_DECODE_ALLOCATIONS
  check_parallel(bytes, (size_t)size);
#endif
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
#ifdef COUNT_DECODE_ALLOCATIONS
        allocations = 0;
#endif
        zx_ready_function(&r, i);
#ifdef COUNT_DECODE_ALLOCATIONS
        /* The first call warms the scratch buffers. Each identical body then
           needs only its code, packed instructions and scalar signature. */
        if (i > 1 && i < 2048) {
          if (i == 2 && mode == 1) {
            fprintf(stderr, "allocator calls per forward body: %u\n", allocations);
          }
          assert(allocations <= 3);
        }
#endif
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
