/* A parent that a whole kind of values shares counts its changes, and only those. */
#include "zx/value.c"
#include <assert.h>
#include <stdio.h>

static ZxRuntime r;

static ZxValue text(const char *name) {
  return zx_utf8(&r, name);
}

int main(void) {
  ZxValue parent = zx_object(&r, NULL, NULL, 0), plain = zx_object(&r, NULL, NULL, 0);
  ZxValue other = zx_object(&r, NULL, NULL, 0);
  zx_set(&r, parent, text("method"), zx_number(1));
  assert(!r.parent_changes && zx_plain_field(parent, text("method")));
  parent_link(&r, parent, zx_null());
  assert(!r.parent_changes && !zx_plain_field(parent, text("method")));

  uint64_t before = r.parent_changes;
  zx_set(&r, parent, text("method"), zx_number(2));
  assert(r.parent_changes > before);
  before = r.parent_changes;
  zx_set(&r, parent, text("more"), zx_number(3));
  assert(r.parent_changes > before);
  before = r.parent_changes;
  zx_object_delete(&r, parent, text("more"));
  assert(r.parent_changes > before);
  before = r.parent_changes;
  PropertyState state = property_state(&r, parent, text("method"));
  state.flags = 0;
  save_state(&r, parent, text("method"), state);
  assert(r.parent_changes > before);
  before = r.parent_changes;
  assert(set_parent(&r, parent, other) && r.parent_changes > before);

  before = r.parent_changes;
  zx_get(&r, parent, text("method"));
  zx_get(&r, parent, text("missing"));
  zx_object_delete(&r, parent, text("missing"));
  zx_set(&r, plain, text("method"), zx_number(1));
  zx_object_delete(&r, plain, text("method"));
  assert(set_parent(&r, plain, parent) && set_parent(&r, plain, zx_null()));
  assert(r.parent_changes == before);

  uint16_t numbers[129] = {[128] = 1};
  r.program.parents = &(ZxImageParent){.kind = 128};
  r.program.parent_index = numbers;
  r.program.parent_count = 1;
  r.program.parent_limit = 129;
  ZxValue made[] = {zx_number(128), zx_object(&r, NULL, NULL, 0), zx_number(5)};
  assert(instance_new(&r, made, 3).heap == made[1].heap);
  assert(instance_kind(made[1]) == 128 && !made[1].heap->data);
  assert(made[1].heap->capacity == 5 && !made[1].heap->length);

  /* Every method registered for a kind of value, each with a function to call. */
  method_register(&r, CORE_TEXT_SLICE, text("slice"), 2, zx_void());
  method_register(&r, CORE_NUMBER_SELF, text("self"), 0, zx_void());
  method_register(&r, CORE_TABLE_GET, text("get"), 1, zx_void());
  ZxValue kind = zx_number(PARENT_TEXT), methods = methods_of(&r, &kind, 1);
  assert(methods.heap->length == 3 && equal(methods.heap->items[0], text("slice")));
  assert(methods.heap->items[1].number == CORE_TEXT_SLICE);
  ZxValue part[] = {zx_number(1)};
  assert(equal(zx_call_receiver(&r, methods.heap->items[2], text("abc"), part, 1),
               text("bc")));
  kind = zx_number(PARENT_TABLES + 2);
  methods = methods_of(&r, &kind, 1);
  assert(methods.heap->length == 3 && methods.heap->items[1].number == CORE_TABLE_GET);
  /* A registered method needs no place among the names of its kind. */
  ZxImageParent texts = {.kind = PARENT_TEXT}, tables = {.kind = PARENT_TABLES + 2};
  assert(parent_expects(&r, &texts, text("slice")));
  assert(!parent_expects(&r, &texts, text("self")));
  assert(!parent_expects(&r, &texts, text("get")));
  assert(parent_expects(&r, &tables, text("get")));
  kind = zx_number(PARENT_BOOLEAN);
  assert(!methods_of(&r, &kind, 1).heap->length);

  /* What only the runner has: walking a text, and the test for a function's objects. */
  kind = zx_number(PARENT_ITERATORS + ITER_STRING);
  methods = methods_of(&r, &kind, 1);
  assert(methods.heap->length == 6 && equal(methods.heap->items[0], text("next")));
  ZxValue walk = zx_call_receiver(&r, methods.heap->items[5], text("ab"), NULL, 0);
  ZxValue first = zx_call_receiver(&r, methods.heap->items[2], walk, NULL, 0);
  assert(equal(zx_get(&r, first, text("value")), text("a")));
  kind = zx_number(PARENT_FUNCTION);
  methods = methods_of(&r, &kind, 1);
  assert(methods.heap->length == 6 && equal(methods.heap->items[0], text("inherits")));
  assert(equal(methods.heap->items[3], text("compile")));
  puts("PASS changes of shared parents");
  return 0;
}
