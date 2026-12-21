#include "zx/heap.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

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

/* A host callback may run an independent guest and then raise its own error. */
static ZxValue nested(ZxRuntime *r, ZxValue self, const ZxValue *args, size_t n) {
  (void)self;
  assert(r == &active && n == 1);
  ZxValue result;
  int valid = args[0].number != 0;
  int ok = zx_protected_call(&plain, zx_builtin(&plain, 8), args, valid, &result);
  assert(ok == valid);
  zx_error("outer");
}

static void check_nested(void) {
  static const ZxFrontend positions = {.locate = locate};
  active.frontend = &positions;
  ZxValue fn = zx_native_closure(&active, nested, NULL, 0);
  for (int valid = 0; valid <= 1; valid++) {
    ZxValue arg = zx_number(valid), error;
    int ok = zx_protected_call(&active, fn, &arg, 1, &error);
    assert(!ok && error.type == ZX_STRING);
    char *message = zx_to_utf8(&active, error);
    assert(!strcmp(message, "frame:0: outer"));
    free(message);
  }
}

/* Reuse a stack region with different argument and local counts. Only the
   closure and copied arguments should keep objects alive during collection. */
static void check_frame_reuse(void) {
  ZxRuntime r = {0};
  r.program.function_count = 1;
  r.program.functions = calloc(1, sizeof *r.program.functions);
  ZxFunction *fn = r.program.functions;
  fn->parameters = malloc(5);
  memset(fn->parameters, 255, 5);
  ZxValue closure = zx_closure(&r, 0, NULL, 0);
  (void)zx_stack_values(&r, 1);
  ZxStackChunk *stack = r.stack;
  for (unsigned n = 0; n <= 5; n++) {
    for (unsigned extra = 0; extra <= 2; extra += 2) {
      fn->arity = n;
      fn->locals = n + extra;
      ZxValue args[] = {zx_utf8(&r, "kept"), zx_number(2), zx_number(3), zx_number(4),
                        zx_number(5)};
      ZxValue stale = zx_cell(&r, zx_number(99));
      for (size_t i = stack->used; i < stack->capacity; i++) {
        stack->values[i] = stale;
      }
      ZxFrame f;
      zx_enter_untyped(&r, &f, closure, n ? args : NULL, n, 7, fn->locals, n);
      r.frame = &f;
      zx_collect(&r);
      assert(r.heap_count == (n ? 2u : 1u));
      assert(f.nregisters == 7 && f.nlocals == n + extra);
      for (unsigned i = 0; i < f.nregisters; i++) {
        assert(f.registers[i].type == ZX_VOID);
      }
      for (unsigned i = n; i < f.nlocals; i++) {
        assert(f.locals[i].type == ZX_VOID);
      }
      if (n) {
        assert(f.locals[0].type == ZX_STRING && f.locals[0].heap == args[0].heap);
        assert(f.locals[0].heap->length == 4);
      }
      for (unsigned i = 1; i < n; i++) {
        assert(f.locals[i].type == ZX_NUMBER && f.locals[i].number == i + 1);
      }
      zx_leave_frame(&r, &f);
      assert(!r.frame && !r.depth && r.stack == stack && stack->used == 1);
    }
  }
  zx_raise_runtime(NULL);
  zx_dispose(&r);
}

int main(void) {
  check_frame_reuse();
  puts("PASS untyped frame reuse and collector roots");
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
  check_nested();
  zx_dispose(&active);
  assert(!active.frontend && !zx_location(&active, 2, out, sizeof out));
  zx_dispose(&plain);
  puts("PASS runtime-local frontend dispatch and disposal");
}
