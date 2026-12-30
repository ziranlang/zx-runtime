#include "zx/heap.h"
#include "zx/memory.h"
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

/* Reference flags describe the 64 bytes containing the marker's first byte.
   A small range can start in clean bytes and end in others. */
static void check_memory_pages(void) {
  ZxRuntime r = {0};
  ZxMemory *m = &r.memory;
  uint32_t page = 4096;
  assert(zx_memory_alloc(m, 4 * page));
  zx_memory_store_value(m, page + 1, zx_number(19));
  zx_memory_set_word(m, 25, zx_memory_marker(25));
  assert(zx_memory_next_ref(m, 24, 48) == 48);
  assert(zx_memory_next_ref(m, page - 8, page + 8) == page + 1);
  zx_memory_copy(m, 3 * page - 10, page - 8, 16);
  assert(zx_memory_load_value(m, 3 * page - 1).number == 19);
  assert(m->ref_count == 2);
  zx_memory_drop_refs(m, 24, 48);
  assert(m->ref_count == 2);
  zx_memory_drop_refs(m, page - 8, page + 8);
  assert(m->ref_count == 1 && zx_memory_load_value(m, page + 1).number == 0);
  zx_memory_drop_refs(m, 3 * page - 2, 3 * page + 8);
  assert(!m->ref_count);
  zx_dispose(&r);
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
      fn->registers = 7;
      if (extra) {
        fn->parameters[0] = ZX_STRING;
        fn->parameters[2] = ZX_NUMBER;
        zx_enter_checked(&r, &f, closure, n ? args : NULL, n, fn);
      } else {
        memset(fn->parameters, 255, 5);
        zx_enter_untyped(&r, &f, closure, n ? args : NULL, n, 7, fn->locals, n);
      }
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
  ZxValue bad[] = {zx_utf8(&r, "first"), zx_number(2), zx_void(), zx_void(), zx_void()};
  ZxValue error;
  assert(!zx_protected_call(&r, closure, bad, 5, &error));
  char *message = zx_to_utf8(&r, error);
  assert(strstr(message, "function argument type mismatch"));
  free(message);
  /* Missing arguments arrive as void at the checked entry. */
  assert(!zx_protected_call(&r, closure, bad, 1, &error));
  message = zx_to_utf8(&r, error);
  assert(strstr(message, "function argument type mismatch"));
  free(message);
  zx_raise_runtime(NULL);
  zx_dispose(&r);
}

/* The explicit value-call API must work with and without frontend hooks.
 * A failing body leaves a real frame visible to its handler until return. */
static ZxFrame *failing_frame;
static unsigned handled, entered;

static ZxValue protected_body(ZxRuntime *r, ZxValue self, const ZxValue *args,
                              size_t n) {
  entered++;
  assert(!n);
  (void)args;
  zx_collect(r);
  if (self.heap->items[0].number == 0) {
    return self.heap->items[1];
  }
  ZxFrame frame = {.parent = r->frame, .closure = self, .line = 731};
  r->frame = &frame;
  r->depth++;
  failing_frame = &frame;
  ZxValue value = zx_number(83);
  zx_throw(r, zx_array(r, &value, 1));
}

static ZxValue protected_handler(ZxRuntime *r, ZxValue self, const ZxValue *args,
                                 size_t n) {
  handled++;
  assert(n == 1 && r->frame == failing_frame && r->frame->line == 731);
  zx_collect(r);
  assert(args[0].type == ZX_ARRAY && args[0].heap->length == 1);
  assert(args[0].heap->items[0].number == 83);
  if (self.heap->items[0].number != 0) {
    zx_throw(r, zx_number(97));
  }
  return args[0];
}

static void check_handled_calls(ZxRuntime *r) {
  ZxValue keep[] = {zx_void(), zx_void(), zx_void()};
  ZxRoots roots = {r->roots, keep, 3};
  r->roots = &roots;
  for (unsigned mode = 0; mode < 3; mode++) {
    ZxValue captures[] = {zx_number(mode), zx_utf8(r, "kept")};
    keep[0] = captures[1];
    keep[0] = zx_native_closure(r, protected_body, captures, 2);
    ZxValue fail = zx_number(mode == 2);
    keep[1] = zx_native_closure(r, protected_handler, &fail, 1);
    ZxValue body = keep[0], handler = keep[1];
    keep[0] = keep[1] = zx_void();
    ZxFrame caller = {.closure = zx_void(), .native = 7};
    r->frame = &caller;
    r->depth = 1;
    unsigned before = handled;
    int ok = zx_protected_call_handler(r, body, NULL, 0, handler, &keep[2]);
    assert(ok == (mode == 0));
    assert(handled == before + (mode != 0));
    assert(r->frame == &caller && r->depth == 1 && caller.native == 7);
    assert(r->roots == &roots);
    if (!mode) {
      assert(keep[2].type == ZX_STRING && keep[2].heap->length == 4);
    } else if (mode == 1) {
      assert(keep[2].type == ZX_ARRAY && keep[2].heap->items[0].number == 83);
    } else {
      assert(keep[2].type == ZX_NUMBER && keep[2].number == 97);
    }
    zx_collect(r);
    r->frame = NULL;
    r->depth = 0;
  }
  r->roots = roots.parent;
}

static ZxValue request(ZxRuntime *r, ZxValue self, const ZxValue *args, size_t n) {
  (void)self;
  assert(n == 1);
  return zx_import_request(r, zx_utf8(r, "./example"), args[0], NULL);
}

static void check_import_attributes(void) {
  ZxRuntime r = {0};
  ZxValue fn = zx_native_closure(&r, request, NULL, 0);
  ZxValue keys[] = {zx_utf8(&r, "unsupported"), zx_utf8(&r, "other")};
  ZxValue values[] = {zx_utf8(&r, "text"), zx_number(1)};
  ZxValue with = zx_utf8(&r, "with");
  for (size_t count = 1; count <= 2; count++) {
    ZxValue attrs = zx_object(&r, keys, values, count);
    ZxValue options = zx_object(&r, &with, &attrs, 1), error;
    assert(!zx_protected_call(&r, fn, &options, 1, &error));
    ZxValue message = zx_get(&r, error, zx_utf8(&r, "message"));
    const char *expected = count == 1 ? "unsupported import attribute"
                                      : "import attribute values must be strings";
    assert(zx_same_value(message, zx_utf8(&r, expected)));
  }
  int json = 0;
  ZxValue type = zx_utf8(&r, "type"), format = zx_utf8(&r, "json");
  ZxValue attrs = zx_object(&r, &type, &format, 1);
  ZxValue options = zx_object(&r, &with, &attrs, 1);
  zx_import_request(&r, zx_utf8(&r, "./data"), options, &json);
  assert(json);
  zx_dispose(&r);
}

int main(void) {
  check_import_attributes();
  check_memory_pages();
  check_frame_reuse();
  puts("PASS untyped frame reuse and collector roots");
  static const ZxFrontend hooks = {.call = call,
                                   .error_string = text,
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
  zx_bridge_throw(&active, arg);
  assert(throws == 1);
  check_handled_calls(&active);
  check_handled_calls(&plain);
  assert(entered == 6 && handled == 4);
  puts("PASS explicit handled calls, pre-unwind inspection and collector roots");
  check_nested();
  zx_dispose(&active);
  assert(!active.frontend && !zx_location(&active, 2, out, sizeof out));
  zx_dispose(&plain);
  puts("PASS runtime-local frontend dispatch and disposal");
}
