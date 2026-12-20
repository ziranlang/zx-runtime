#include "zx/heap.h"
#include <assert.h>
#include <stdio.h>

static ZxRuntime active, plain;
static unsigned traces, throws;

static ZxValue call(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  assert(r == &active && n == 1 && fn.type == ZX_NUMBER);
  return args[0];
}

static ZxValue text(ZxRuntime *r, const char *bytes, size_t length) {
  assert(r == &active && length == 3 && !memcmp(bytes, "a\0b", 3));
  return zx_number(17);
}

static ZxValue dispatch(ZxRuntime *r, ZxValue handler, ZxValue *error) {
  assert(r == &active && error->number == -43);
  return handler;
}

static void throw_value(ZxRuntime *r, ZxValue value) {
  assert(r == &active && value.number == -43);
  throws++;
}

static size_t locate(ZxRuntime *r, unsigned level, char *out, size_t size) {
  assert(r == &active);
  return snprintf(out, size, "frame:%u:", level);
}

static void traceback(ZxRuntime *r) {
  assert(r == &active);
  traces++;
}

int main(void) {
  static const ZxFrontend hooks = {.call = call,
                                   .error_string = text,
                                   .dispatch_handler = dispatch,
                                   .throw_value = throw_value,
                                   .locate = locate,
                                   .traceback = traceback};
  active.frontend = &hooks;
  ZxValue arg = zx_number(-43), handler = zx_number(7);
  char out[32];
  assert(zx_location(&active, 2, out, sizeof out) == 8 && !strcmp(out, "frame:2:"));
  assert(!zx_location(&plain, 2, out, sizeof out) && !*out);
  assert(!zx_location(NULL, 2, out, sizeof out));
  zx_report_traceback(NULL);
  zx_report_traceback(&active);
  zx_report_traceback(&plain);
  assert(traces == 1);
  assert(zx_bridge_string(&active, "a\0b", 3).number == 17);
  ZxValue raw = zx_bridge_string(&plain, "a\0b", 3);
  assert(raw.type == ZX_STRING && raw.heap->length == 3);
  assert(zx_bridge_call(&active, handler, &arg, 1).number == -43);
  assert(zx_bridge_call(&plain, zx_builtin(&plain, 8), &arg, 1).number == 43);
  assert(zx_protect_dispatch(&active, handler, &arg).number == 7);
  assert(zx_protect_dispatch(&plain, handler, &arg).number == -43);
  zx_bridge_throw(&active, arg);
  assert(throws == 1);
  zx_dispose(&active);
  assert(!active.frontend && !zx_location(&active, 2, out, sizeof out));
  zx_dispose(&plain);
  puts("PASS runtime-local frontend dispatch and disposal");
}
