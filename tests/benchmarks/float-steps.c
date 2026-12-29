/* Exercise the decoded single-precision steps with aliased destinations.
   Include frame entry and return once per 128 arithmetic instructions. */
#include "zx/heap.h"
#include "zx/ops01.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <time.h>

#define WORDS(...)                                                                     \
  (uint32_t[]) {                                                                       \
    __VA_ARGS__                                                                        \
  }
#define I(op, ...)                                                                     \
  {op, sizeof WORDS(__VA_ARGS__) / sizeof(uint32_t), WORDS(__VA_ARGS__)}
#define GROUP                                                                          \
  I(ZX_OP_TYPED, 0, ZX01_F32, ZX01_ADD, 0, 1),                                         \
      I(ZX_OP_TYPED, 2, ZX01_F32, ZX01_MUL, 0, 1),                                     \
      I(ZX_OP_TYPED, 2, ZX01_F32, ZX01_SUB, 1, 2),                                     \
      I(ZX_OP_TYPED, 0, ZX01_F32, ZX01_DIV, 2, 1)
#define FOUR GROUP, GROUP, GROUP, GROUP
#define SIXTEEN FOUR, FOUR, FOUR, FOUR
static ZxInstruction code[] = {I(ZX_OP_ARGUMENT, 0, 0), I(ZX_OP_ARGUMENT, 1, 1),
                               SIXTEEN, SIXTEEN, I(ZX_OP_RETURN, 0)};

static double reference(double x, double y) {
  for (int i = 0; i < 32; ++i) {
    float sum = (float)x + (float)y;
    float product = sum * (float)y;
    float difference = (float)y - product;
    x = difference / (float)y;
  }
  return x;
}

int main(void) {
  ZxRuntime r = {0};
  unsigned char params[] = {ZX_NUMBER, ZX_NUMBER};
  ZxFunction f = {.arity = 2,
                  .locals = 2,
                  .registers = 3,
                  .parameters = params,
                  .length = sizeof code / sizeof *code,
                  .code = code};
  ZxModule module = {0};
  ZxValue name = zx_string(&r, u"float", 5);
  r.program = (ZxProgram){.strings = &name,
                          .string_count = 1,
                          .modules = &module,
                          .module_count = 1,
                          .functions = &f,
                          .function_count = 1};
  ZxValue fn = zx_direct_closure(&r, 0);
  static const double values[] = {
      0., -0., 1., -1.75, 0x1p-140, 0x1.000001p24, 0x1p127, INFINITY, -INFINITY, NAN};
  for (int pass = 0; pass < 2; ++pass) {
    for (size_t i = 0; i < sizeof values / sizeof *values; ++i) {
      for (size_t j = 0; j < sizeof values / sizeof *values; ++j) {
        ZxValue args[] = {zx_number(values[i]), zx_number(values[j])};
        ZxValue result = zx_call_values(&r, fn, args, 2);
        double want = reference(values[i], values[j]);
        assert(result.type == ZX_NUMBER);
        assert(isnan(want)
                   ? isnan(result.number)
                   : result.number == want && signbit(result.number) == signbit(want));
      }
    }
    assert(r.steps->sites[0].steps);
  }

  enum { CALLS = 100000 };

  ZxValue args[] = {zx_number(3.25), zx_number(1.125)};
  double want = reference(args[0].number, args[1].number);
  for (int sample = 0; sample < 7; ++sample) {
    clock_t start = clock();
    for (int i = 0; i < CALLS; ++i) {
      ZxValue value = zx_call_values(&r, fn, args, 2);
      assert(value.number == want);
    }
    printf("%.3f ns/op\n", 1e9 * (clock() - start) / CLOCKS_PER_SEC / CALLS / 128);
  }
  r.program = (ZxProgram){0};
  zx_dispose(&r);
  return 0;
}
