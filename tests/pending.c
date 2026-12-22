/* Native code holds values while guest code runs and collects. */
#include "zx/heap.h"
#include "zx/numeric_views.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static ZxValue text(ZxRuntime *r, const char *value) {
  return zx_utf8(r, value);
}

static int is(ZxRuntime *r, ZxValue value, const char *expected) {
  return value.type == ZX_STRING && zx_same_value(value, text(r, expected));
}

/* Collects, then allocates over whatever the collection freed. */
static void churn(ZxRuntime *r) {
  zx_collect(r);
  for (int i = 0; i < 64; i++) {
    char other[32];
    snprintf(other, sizeof other, "other value %d", i);
    ZxValue key = text(r, other), value = text(r, other);
    zx_object(r, &key, &value, 1);
  }
}

/* Captures: the name of a new value, and whether to throw it. */
static ZxValue make(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  (void)args;
  (void)n;
  churn(r);
  ZxValue key = text(r, "name");
  ZxValue label = zx_join_strings(r, fn.heap->items[0], text(r, "!"));
  ZxValue result = zx_object(r, &key, &label, 1);
  if (fn.heap->items[1].number) {
    zx_throw(r, result);
  }
  return result;
}

static ZxValue held[1];

/* Keeps a value of this test for as long as the test runs. */
static ZxValue keep(ZxRuntime *r, ZxValue value) {
  zx_set(r, held[0], zx_number((double)held[0].heap->length), value);
  return value;
}

static ZxValue maker(ZxRuntime *r, const char *name, int throws) {
  ZxValue captures[] = {text(r, name), zx_boolean(throws)};
  return keep(r, zx_native_closure(r, make, captures, 2));
}

/* Runs TRY on three functions and returns the name of the outcome. */
static ZxValue attempt(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  (void)args;
  (void)n;
  ZxValue *parts = fn.heap->items, value;
  ZxValue outcome = zx_try_call(r, parts[0], parts[1], parts[2]);
  assert(zx_try_result(outcome, &value) == (parts[3].number ? 5 : 0));
  return value;
}

static int outcome(ZxRuntime *r, ZxValue body, ZxValue catcher, ZxValue finisher,
                   int caught, int throws, const char *name) {
  ZxValue parts[] = {body, catcher, finisher, zx_boolean(caught)}, result;
  ZxValue fn = zx_native_closure(r, attempt, parts, 4);
  int ok = zx_protected_call(r, fn, NULL, 0, &result);
  return ok == !throws && result.type == ZX_OBJECT &&
         is(r, zx_get(r, result, text(r, "name")), name);
}

static void pending(ZxRuntime *r) {
  ZxValue none = zx_void(), quiet = maker(r, "finisher", 0);
  ZxValue ok = maker(r, "body", 0), fail = maker(r, "body", 1);
  ZxValue handle = maker(r, "catcher", 0), rethrow = maker(r, "catcher", 1);
  assert(outcome(r, ok, none, none, 0, 0, "body!"));
  assert(outcome(r, ok, none, quiet, 0, 0, "body!"));
  assert(outcome(r, ok, handle, quiet, 0, 0, "body!"));
  assert(outcome(r, fail, none, quiet, 0, 1, "body!"));
  assert(outcome(r, fail, handle, quiet, 1, 0, "catcher!"));
  assert(outcome(r, fail, rethrow, quiet, 0, 1, "catcher!"));
  /* An error from the finisher replaces every earlier outcome. */
  ZxValue late = maker(r, "late", 1);
  assert(outcome(r, ok, none, late, 0, 1, "late!"));
  assert(outcome(r, fail, none, late, 0, 1, "late!"));
  assert(outcome(r, fail, handle, late, 0, 1, "late!"));
  assert(outcome(r, fail, rethrow, late, 0, 1, "late!"));
}

/* Captures: the primitive a method returns after it has collected. */
static ZxValue convert(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  (void)args;
  (void)n;
  churn(r);
  ZxValue value = fn.heap->items[0];
  return value.type == ZX_STRING ? zx_join_strings(r, value, text(r, "!")) : value;
}

/* An object whose conversion to VALUE runs guest code. */
static ZxValue guest(ZxRuntime *r, ZxValue value) {
  ZxValue method = zx_native_closure(r, convert, &value, 1);
  ZxValue key = text(r, value.type == ZX_STRING ? "toString" : "valueOf");
  return keep(r, zx_object(r, &key, &method, 1));
}

/* A callback that returns twice its Number as such an object. */
static ZxValue doubled(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  (void)fn;
  assert(n);
  return guest(r, zx_number(args[0].number * 2));
}

static ZxValue method(ZxRuntime *r, ZxValue value, const char *name,
                      const ZxValue *args, size_t n) {
  return zx_method(r, value, keep(r, text(r, name)), args, n);
}

static void define_method(ZxRuntime *r, int core, const char *name) {
  ZxValue method[] = {zx_number(core), text(r, name), zx_number(1), zx_void()};
  zx_call(r, zx_builtin(r, ZX_BUILTIN_METHOD_DEFINE), method, 4);
}

/* Native methods that convert or call back while they hold a new value. */
static void natives(ZxRuntime *r) {
  ZxValue message = guest(r, text(r, "message"));
  ZxValue error = zx_call(r, zx_builtin(r, ZX_BUILTIN_ERROR), &message, 1);
  assert(is(r, zx_get(r, error, text(r, "message")), "message!"));

  ZxValue names[] = {text(r, "name"), text(r, "message")};
  ZxValue texts[] = {guest(r, text(r, "Name")), message};
  error = keep(r, zx_call(r, zx_builtin(r, ZX_BUILTIN_ERROR), NULL, 0));
  zx_set(r, error, names[0], texts[0]);
  zx_set(r, error, names[1], texts[1]);
  assert(is(r, method(r, error, "toString", NULL, 0), "Name!: message!"));

  ZxValue items[] = {guest(r, zx_number(1)), guest(r, zx_number(2))};
  ZxValue make_view[] = {zx_number(ZX_TA_F64), zx_number(ZX_TA_NEW),
                         keep(r, zx_array(r, items, 2))};
  ZxValue view = zx_call(r, zx_builtin(r, ZX_BUILTIN_NUMERIC_ARRAY), make_view, 3);
  keep(r, view);
  assert(zx_get(r, view, zx_number(0)).number == 1);
  assert(zx_get(r, view, zx_number(1)).number == 2);
  define_method(r, 199, "indexOf");
  define_method(r, 209, "map");
  ZxValue search = zx_number(2);
  assert(method(r, view, "indexOf", &search, 1).number == 1);
  ZxValue callback = keep(r, zx_native_closure(r, doubled, NULL, 0));
  view = keep(r, method(r, view, "map", &callback, 1));
  assert(zx_get(r, view, zx_number(0)).number == 2);
  assert(zx_get(r, view, zx_number(1)).number == 4);
}

int main(void) {
  ZxRuntime r = {0};
  held[0] = zx_array(&r, NULL, 0);
  ZxRoots roots = {r.roots, held, 1};
  r.roots = &roots;
  pending(&r);
  natives(&r);
  r.roots = roots.parent;
  zx_dispose(&r);
  puts("PASS values pending in native code across collections");
  return 0;
}
