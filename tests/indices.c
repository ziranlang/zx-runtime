/* Property indices and byte offsets use different bounds on 32-bit hosts. */
#include "zx/value.c"
#include <assert.h>
#include <stdio.h>

static ZxRuntime runtime;

int main(void) {
  ZxRuntime *r = &runtime;
  ZxValue items[37];
  for (int i = 0; i < 37; i++) {
    items[i] = zx_number(i % 7);
  }
  ZxValue list = zx_array(r, items, 37);
  for (int start = 0; start < 37; start++) {
    for (int key = 0; key <= 7; key++) {
      ZxValue input[] = {zx_number(key ? key : -0.0), zx_number(start)};
      int first = -1, last = -1;
      for (int j = start; j < 37; j++) {
        if (j % 7 == key) {
          first = j;
          break;
        }
      }
      for (int j = start; j >= 0; j--) {
        if (j % 7 == key) {
          last = j;
          break;
        }
      }
      assert(array_search(r, CORE_ARRAY_INDEX, list, input, 2).number == first);
      assert(array_search(r, CORE_ARRAY_LAST_INDEX, list, input, 2).number == last);
      assert(array_search(r, CORE_ARRAY_INCLUDES, list, input, 2).number ==
             (first >= 0));
    }
  }
  list.heap->items[4] = array_hole();
  list.heap->items[5] = zx_boolean(1);
  list.heap->items[6] = zx_number(NAN);
  ZxValue key = zx_number(4);
  assert(array_search(r, CORE_ARRAY_INDEX, list, &key, 1).number == 11);
  key = zx_number(NAN);
  assert(array_search(r, CORE_ARRAY_INCLUDES, list, &key, 1).number);
  assert(array_search(r, CORE_ARRAY_INDEX, list, &key, 1).number == -1);
  ZxValue out = zx_object(r, NULL, NULL, 0);
  uint64_t written = UINT32_MAX;
  append_flat(r, out, zx_number(7), 0, 0, &written);
  append_flat(r, out, zx_number(8), 0, 0, &written);
  assert(written == UINT64_C(4294967297));
  assert(equal(zx_get(r, out, zx_utf8(r, "4294967295")), zx_number(7)));
  assert(equal(zx_get(r, out, zx_utf8(r, "4294967296")), zx_number(8)));
  assert(zx_get(r, out, zx_utf8(r, "0")).type == ZX_VOID);
  written = UINT64_C(9007199254740990);
  append_flat(r, out, zx_number(9), 0, 0, &written);
  assert(equal(zx_get(r, out, zx_utf8(r, "9007199254740990")), zx_number(9)));

  ZxValue args[] = {new_buffer(r, 8), zx_number(1)};
  ZxValue view = new_data_view(r, args, 2, zx_void());
  const ZxViewSpan *span = view.heap->data;
  assert(span->kind == ZX_TA_DATA_VIEW);
  assert(span->data == as_buffer(args[0])->bytes + 1);
  assert(!*span->detached);
  zx_buffer_detach(args[0]);
  assert(*span->detached);
  puts("PASS flattened result indices and DataView span metadata");
  return 0;
}
