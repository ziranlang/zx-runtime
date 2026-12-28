/* A portable host can explicitly authorize timeouts on a single-agent heap. */
#include "zx/value.c"
#include <assert.h>
#include <stdio.h>

static double delay;
static int permit;

static int park(double ms) {
  delay = ms;
  return permit;
}

int main(void) {
  static ZxRuntime r;
  ZxValue buffer = allocate_buffer(&r, 8, 8, 0, 1);
  ZxValue view = new_view(&r, ZX_TA_I32, buffer, 4, 1);
  ZxValue wait = zx_get(&r, atomics_namespace(&r), zx_utf8(&r, "wait"));
  ZxValue args[] = {view, zx_number(0), zx_number(0), zx_number(2.5)}, result;
  assert(!zx_protected_call(&r, wait, args, 4, &result));
  r.park_isolated = park;
  permit = 1;
  assert(zx_protected_call(&r, wait, args, 4, &result));
  assert(delay == 2.5 && zx_same_value(result, zx_utf8(&r, "timed-out")));
  args[2] = zx_number(1);
  assert(zx_protected_call(&r, wait, args, 4, &result));
  assert(delay == 0 && zx_same_value(result, zx_utf8(&r, "not-equal")));
  r.nonblocking_agent = 1;
  delay = -1;
  assert(!zx_protected_call(&r, wait, args, 4, &result));
  args[2] = args[3] = zx_number(0);
  assert(!zx_protected_call(&r, wait, args, 4, &result));
  assert(delay == -1);
  ZxValue async_wait = zx_get(&r, atomics_namespace(&r), zx_utf8(&r, "waitAsync"));
  assert(zx_protected_call(&r, async_wait, args, 4, &result));
  assert(zx_same_value(zx_get(&r, result, zx_utf8(&r, "value")),
                       zx_utf8(&r, "timed-out")));
  r.nonblocking_agent = 0;
  args[2] = zx_number(1);
  permit = 0;
  assert(!zx_protected_call(&r, wait, args, 4, &result));
  args[2] = args[3] = zx_number(0);
  assert(!zx_protected_call(&r, wait, args, 4, &result));
  zx_dispose(&r);
  puts("isolated wait permissions and timeouts passed");
}
