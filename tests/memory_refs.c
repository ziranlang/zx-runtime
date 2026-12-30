#include "zx/memory.h"
#include <assert.h>

static unsigned marked;

static void mark(ZxValue value) {
  assert(value.type == ZX_NUMBER);
  marked += (unsigned)value.number;
}

/* A collection keeps the flags of surviving values, drops those of overwritten ones and
   leaves the pages of unused flags alone. */
int main(void) {
  ZxMemory m = {0};
  uint32_t block = zx_memory_alloc(&m, 1 << 20);
  assert(block);
  for (uint32_t i = 0; i < 100; i++) {
    zx_memory_store_value(&m, block + i * 256, (ZxValue){ZX_NUMBER, .number = 1});
  }
  for (uint32_t i = 0; i < 100; i += 2) {
    zx_memory_set_word(&m, block + i * 256, 0);
  }
  zx_memory_mark(&m, mark);
  assert(marked == 50 && m.ref_count == 50);
  for (uint32_t i = 0; i < 100; i++) {
    uint32_t at = block + i * 256;
    assert(m.ref_grains[at / ZX_MEMORY_GRAIN] == (i & 1));
    assert(zx_memory_load_value(&m, at).number == (i & 1));
  }
  /* A flag without an entry goes once a scan finds nothing. */
  uint32_t empty = block + 200 * 256;
  m.ref_grains[empty / ZX_MEMORY_GRAIN] = 1;
  zx_memory_mark(&m, mark);
  assert(marked == 100 && m.ref_count == 50);
  assert(zx_memory_next_ref(&m, empty, empty + 256) == empty + 256);
  assert(!m.ref_grains[empty / ZX_MEMORY_GRAIN]);
  assert(zx_memory_next_ref(&m, block, block + 512) == block + 256);
  zx_memory_dispose(&m);
  puts("dynamic values in linear memory keep their flags through collections");
}
