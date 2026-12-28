/* Build with the NDK clang driver, -Os -Isrc -I.deps/spec/src
   -ffunction-sections -fdata-sections -Wl,--gc-sections. Run on ARM Android.
   Include the implementation to exercise its private decoded step format. */
#include "../../src/zx/execute.c"
#include <assert.h>
#include <time.h>

static ZxStep *reference(ZxStep *s, ZxValue *regs) {
  for (;;) {
    double x, y;
    switch (s->op) {
#define X(name, expr)                                                                  \
  case STEP_F64_##name:                                                                \
    x = regs[s->b].number;                                                             \
    y = regs[s->d].number;                                                             \
    regs[s->a] = (ZxValue){ZX_NUMBER, .number = expr};                                 \
    break;                                                                             \
  case STEP_F64_##name##_K:                                                            \
    x = regs[s->b].number;                                                             \
    y = s->number;                                                                     \
    regs[s->d] = (ZxValue){ZX_NUMBER, .number = y};                                    \
    regs[s->a] = (ZxValue){ZX_NUMBER, .number = expr};                                 \
    break;
      ZX_FLOAT_STEPS(X)
#undef X
    default:
      return s;
    }
    ++s;
  }
}

static void compare(const ZxValue *a, const ZxValue *b, size_t n) {
  for (size_t i = 0; i < n; i++) {
    assert(a[i].type == b[i].type);
    assert(a[i].word == b[i].word);
  }
}

static void arithmetic(void) {
  const double values[] = {
      0., -0., 1., -2.25, 0x1p-1074, 0x1.fffffffffffffp1023, INFINITY, -INFINITY, NAN};
  for (unsigned op = STEP_F64_ADD; op <= STEP_F64_DIV_K; ++op) {
    for (unsigned a = 0; a < 3; ++a) {
      for (size_t i = 0; i < sizeof values / sizeof *values; ++i) {
        for (size_t j = 0; j < sizeof values / sizeof *values; ++j) {
          ZxStep steps[] = {{.op = op, .a = a, .b = 0, .d = 1, .number = values[j]},
                            {.op = STEP_RETURN}};
          ZxValue regs[3] = {{ZX_NUMBER, .number = values[i]},
                             {ZX_NUMBER, .number = values[j]}};
          if ((op - STEP_F64_ADD) & 1) {
            regs[1] = (ZxValue){0};
          }
          ZxValue expected[3];
          memcpy(expected, regs, sizeof regs);
          assert(reference(steps, expected) == steps + 1);
          assert(zx_arm_float_steps(steps, regs) == steps + 1);
          compare(regs, expected, 3);
        }
      }
    }
  }
}

static void frames(void) {
  ZxValue slots[132], expected[132];
  for (unsigned n = 0; n <= 129; n++) {
    memset(slots, 0x55, sizeof slots);
    memcpy(expected, slots, sizeof slots);
    memset(expected + 1, 0, n * sizeof *expected);
    zx_clear_values(slots + 1, n);
    assert(!memcmp(expected, slots, sizeof slots));
  }
  uint32_t from[] = {1, 0, 1, 2, 0};
  ZxValue args[] = {{ZX_VOID, .word = 0},
                    {ZX_NUMBER, .word = UINT64_C(0x7ff8000000001234)},
                    {ZX_NUMBER, .number = -0.}};
  for (unsigned start = 0; start <= 1; start++) {
    for (unsigned n = start; n <= 5; n++) {
      for (unsigned i = start; i < n; i++) {
        expected[i] = args[from[i]];
      }
      zx_step_arguments(slots, args, from, start, n);
      compare(slots, expected, 132);
    }
  }
}

static void bench(const char *name, ZxStep *(*run)(ZxStep *, ZxValue *)) {
  ZxStep steps[129] = {0};
  ZxValue regs[3] = {{ZX_NUMBER, .number = 1.25}, {ZX_NUMBER, .number = 2}};
  for (unsigned i = 0; i < 128; i++) {
    steps[i] =
        (ZxStep){.op = STEP_F64_ADD + (i % 8), .a = 2, .b = 0, .d = 1, .number = 2.};
  }
  clock_t start = clock();
  for (int i = 0; i < 50000; i++) {
    ZxStep *next = run(steps, regs);
    assert(next == steps + 128);
    __asm__ volatile("" ::: "memory");
  }
  assert(regs[2].number == 0.625);
  printf("%s %.2f ns/step\n", name,
         (double)(clock() - start) * 1e9 / CLOCKS_PER_SEC / 6400000);
}

int main(void) {
  arithmetic();
  frames();
  for (int i = 0; i < 3; i++) {
    bench("C", reference);
    bench("ARM", zx_arm_float_steps);
  }
}
