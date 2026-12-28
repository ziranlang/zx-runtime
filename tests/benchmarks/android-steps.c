/* Build with the NDK clang driver, -Os -Isrc -I.deps/spec/src
   -ffunction-sections -fdata-sections -Wl,--gc-sections. Run on ARM Android.
   Include the implementation to exercise its private decoded step format. */
#include "../../src/zx/execute.c"
#include <assert.h>
#include <setjmp.h>
#include <time.h>

static ZxStep *reference(ZxStep *s, ZxValue *regs) {
  for (;;) {
    double x, y;
    switch (s->op) {
#define SCALAR(family, name, expr)                                                     \
  case STEP_##family##_##name:                                                         \
    x = regs[s->b].number;                                                             \
    y = regs[s->d].number;                                                             \
    regs[s->a] = (ZxValue){ZX_NUMBER, .number = expr};                                 \
    break;                                                                             \
  case STEP_##family##_##name##_K:                                                     \
    x = regs[s->b].number;                                                             \
    y = s->number;                                                                     \
    regs[s->d] = (ZxValue){ZX_NUMBER, .number = y};                                    \
    regs[s->a] = (ZxValue){ZX_NUMBER, .number = expr};                                 \
    break;
#define X(name, expr) SCALAR(F64, name, expr)
      ZX_FLOAT_STEPS(X)
#undef X
#define X(name, expr) SCALAR(I32, name, expr)
      ZX_I32_STEPS(X)
#undef X
#undef SCALAR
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

static void words(void) {
  const uint32_t values[] = {0,  1,   2,   31,         32,         33,
                             63, 255, 256, 0x7fffffff, 0x80000000, UINT32_MAX};
  for (unsigned op = STEP_I32_ADD; op <= STEP_I32_ASHR_K; ++op) {
    for (size_t i = 0; i < sizeof values / sizeof *values; ++i) {
      for (size_t j = 0; j < sizeof values / sizeof *values; ++j) {
        double x = values[i], y = values[j], expected = 0;
        switch (op) {
#define X(name, expr)                                                                  \
  case STEP_I32_##name:                                                                \
  case STEP_I32_##name##_K:                                                            \
    expected = expr;                                                                   \
    break;
          ZX_I32_STEPS(X)
#undef X
        }
        for (unsigned a = 0; a < 3; ++a) {
          ZxStep steps[] = {{.op = op, .a = a, .b = 0, .d = 1, .number = y},
                            {.op = STEP_BRANCH, .c = 0},
                            {.op = STEP_RETURN}};
          ZxValue regs[3] = {{ZX_NUMBER, .number = x}, {ZX_NUMBER, .number = y}};
          if ((op - STEP_I32_ADD) & 1) {
            regs[1] = (ZxValue){0};
          }
          ZxStep *stop = zx_arm_word_steps(steps, regs);
          assert(stop == steps + 1);
          assert(regs[a].type == ZX_NUMBER && regs[a].number == expected);
          if (a != 1) {
            assert(regs[1].type == ZX_NUMBER && regs[1].number == y);
          }
          assert(zx_step_branch((int)values[j], stop, steps) ==
                 (j ? steps + 2 : steps));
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
  uint32_t from[128];
  for (unsigned i = 0; i < 128; i++) {
    from[i] = (i * i + i / 3) % 3;
  }
  ZxValue args[] = {{ZX_VOID, .word = 0},
                    {ZX_NUMBER, .word = UINT64_C(0x7ff8000000001234)},
                    {ZX_NUMBER, .number = -0.}};
  for (unsigned start = 0; start <= 1; start++) {
    for (unsigned n = 0; n <= 128; n++) {
      memset(slots, 0x55, sizeof slots);
      memcpy(expected, slots, sizeof slots);
      for (unsigned i = start; i < n; i++) {
        expected[i] = args[from[i]];
      }
      zx_step_arguments(slots, args, from, start, n);
      compare(slots, expected, 132);
    }
  }
}

static void bench_args(unsigned n, int paired) {
  uint32_t from[] = {2, 7, 6, 0, 5, 1, 2, 3, 4};
  ZxValue regs[8] = {0}, out[9];
  clock_t start = clock();
  for (unsigned run = 0; run < 500000; run++) {
    if (paired) {
      zx_step_arguments(out, regs, from, 0, n);
    } else {
      for (unsigned i = 0; i < n; i++) {
        zx_move_register(out + i, regs + from[i]);
      }
    }
    __asm__ volatile("" : : "r"(out) : "memory");
  }
  printf("%u args %s %.2f ns/call\n", n, paired ? "paired" : "single",
         (double)(clock() - start) * 1e9 / CLOCKS_PER_SEC / 500000);
}

static void bench(int word, const char *name, ZxStep *(*run)(ZxStep *, ZxValue *)) {
  ZxStep steps[129] = {0};
  ZxValue regs[3] = {{ZX_NUMBER, .number = 1.25}, {ZX_NUMBER, .number = 2}};
  for (unsigned i = 0; i < 128; i++) {
    steps[i] = (ZxStep){.op = word ? STEP_I32_ADD + (i % 18) : STEP_F64_ADD + (i % 8),
                        .a = 2,
                        .b = 0,
                        .d = 1,
                        .number = 2.};
  }
  if (word) {
    regs[0].number = UINT32_MAX;
  }
  clock_t start = clock();
  for (int i = 0; i < 50000; i++) {
    ZxStep *next = run(steps, regs);
    assert(next == steps + 128);
    __asm__ volatile("" ::: "memory");
  }
  assert(regs[2].number == (word ? 1 : 0.625));
  printf("%s %.2f ns/step\n", name,
         (double)(clock() - start) * 1e9 / CLOCKS_PER_SEC / 6400000);
}

/* Exercise sparse entries and out-of-range indices with the same branch
   sequence as the interpreter, independent of the image loader's validation. */
static jmp_buf invalid;

_Noreturn void zx_error(const char *message, ...) {
  assert(!strcmp(message, "unknown instruction"));
  longjmp(invalid, 1);
}

static unsigned dispatch(unsigned opcode) {
  static const int32_t offsets[] = {
#define ZX_INSTRUCTION(name, number, ...) [number] = &&op_handler_##name - &&bad_opcode,
#include "../../src/zx/instructions.def"
#undef ZX_INSTRUCTION
  };
  if (setjmp(invalid)) {
    return 0;
  }
  ZX_DISPATCH(opcode);
#define ZX_INSTRUCTION(name, number, ...)                                              \
  ZX_HANDLER(handler_##name, number) return number;
#include "../../src/zx/instructions.def"
#undef ZX_INSTRUCTION
}

int main(void) {
  static const unsigned expected[] = {
#define ZX_INSTRUCTION(name, number, ...) [number] = number,
#include "../../src/zx/instructions.def"
#undef ZX_INSTRUCTION
  };
  unsigned length = sizeof expected / sizeof expected[0];
  for (unsigned i = 0; i < length; ++i) {
    assert(dispatch(i) == expected[i]);
  }
  assert(!dispatch(length) && !dispatch(UINT32_MAX));
  arithmetic();
  words();
  frames();
  for (unsigned n = 1; n <= 9; n++) {
    bench_args(n, 0);
    bench_args(n, 1);
  }
  for (int i = 0; i < 3; i++) {
    bench(0, "C float", reference);
    bench(0, "ARM float", zx_arm_float_steps);
    bench(1, "C word", reference);
    bench(1, "ARM word", zx_arm_word_steps);
  }
}
