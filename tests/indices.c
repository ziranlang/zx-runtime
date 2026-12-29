/* Property indices and byte offsets use different bounds on 32-bit hosts. */
#include "zx/value.c"
#include <assert.h>
#include <stdio.h>

static ZxRuntime runtime;

int main(void) {
  ZxRuntime *r = &runtime;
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
