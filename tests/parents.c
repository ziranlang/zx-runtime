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
  puts("PASS changes of shared parents");
  return 0;
}
