/* Exercise both the initial stack frame and resumption of a live frame. */
#include "zx/context.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>

enum { STACK_SIZE = 256 * 1024, ROUNDS = 128 };

static ZxContext child;
static void *caller;
static volatile unsigned step;

static void exchange(void **save, void *resume, unsigned id) {
  volatile unsigned cookie = id;
#if defined(__arm__) && defined(__ARM_FP) && __ARM_FP
  /* The two stacks use different bit patterns in every preserved register.
   * softfp also needs this even though it passes arguments in core registers. */
  uint64_t expected[8], observed[8];
  for (unsigned i = 0; i < 8; ++i) {
    expected[i] = ((uint64_t)id << 32) | (id ^ (0x12340000u + i));
  }
  __asm__ volatile("vldmia %0, {d8-d15}"
                   :
                   : "r"(expected)
                   : "d8", "d9", "d10", "d11", "d12", "d13", "d14", "d15", "memory");
#endif
  zx_context_switch(save, resume);
#if defined(__arm__) && defined(__ARM_FP) && __ARM_FP
  __asm__ volatile("vstmia %0, {d8-d15}" : : "r"(observed) : "memory");
  assert(!memcmp(expected, observed, sizeof expected));
#endif
  assert(cookie == id);
}

static void run_child(void) {
  for (unsigned i = 0;; ++i) {
    assert(step == 2 * i);
    step++;
    exchange(&child.saved, caller, 2 * i + 1);
  }
}

int main(void) {
  zx_context_create(&child, STACK_SIZE, 0, run_child);
  for (unsigned i = 0; i < ROUNDS; ++i) {
    exchange(&caller, child.saved, 2 * i);
    assert(step == 2 * i + 1);
    step++;
  }
  zx_context_dispose(&child, STACK_SIZE);
  zx_context_dispose_caller(caller);
  return 0;
}
