#define _GNU_SOURCE
#include "zx/memory.h"
#include <assert.h>
#include <sys/mman.h>
#include <unistd.h>

static unsigned resident(unsigned char *base, size_t bytes) {
  size_t page = sysconf(_SC_PAGESIZE);
  unsigned char *vec = malloc(bytes / page);
  assert(vec && !mincore(base, bytes, vec));
  unsigned count = 0;
  for (size_t i = 0; i < bytes / page; i++) {
    count += vec[i] & 1;
  }
  free(vec);
  return count;
}

/* A movable heap can start between pages. Its old bytes and the allocator's
   adjacent storage must survive clearing the new range, even at both edges. */
static void movable_growth(void) {
  unsigned page = sysconf(_SC_PAGESIZE), n = 4 << 20;
  unsigned char *storage = malloc(n + 2 * page);
  assert(storage);
  memset(storage, 7, n + 2 * page);
  ZxMemory m = {.base = storage + 13, .size = page};
  unsigned char *aligned = storage + (page - (uintptr_t)storage % page);
  unsigned before = resident(aligned, n);
  zx_memory_clear_range(&m, m.size, n);
  assert(before - resident(aligned, n) >= n / page - 3);
  for (unsigned i = 0; i < n + 2 * page; i++) {
    assert(storage[i] == (i >= page + 13 && i < page + 13 + n ? 0 : 7));
  }
  free(storage);
}

int main(void) {
  movable_growth();
  ZxMemory m = {0};
  unsigned n = 8 << 20, page = sysconf(_SC_PAGESIZE);
  uint32_t hole = zx_memory_alloc(&m, n);
  uint32_t live = zx_memory_alloc(&m, n);
  uint32_t tail = zx_memory_alloc(&m, n);
  assert(hole && live && tail);
  memset(m.base + hole, 1, n);
  memset(m.base + live, 2, n);
  memset(m.base + tail, 3, n);
  zx_memory_free(&m, tail);
  unsigned before = resident(m.base, m.size);
  assert(!zx_memory_trim(&m, UINT32_MAX));
  assert(zx_memory_trim(&m, n / 2));
  unsigned partial = resident(m.base, m.size);
  assert(before - partial == n / 2 / page - 1);
  assert(!zx_memory_trim(&m, n / 2));
  assert(zx_memory_trim(&m, 0));
  assert(!zx_memory_trim(&m, 0));
  zx_memory_free(&m, hole);
  assert(zx_memory_trim(&m, UINT32_MAX));
  unsigned after = resident(m.base, m.size);
  printf("resident pages %u -> %u -> %u\n", before, partial, after);
  assert(before - after == 2 * (n / page - 1));
  for (unsigned i = 0; i < n; i++) {
    assert(m.base[live + i] == 2);
  }
  assert(zx_memory_alloc(&m, n) == hole);
  assert(zx_memory_alloc(&m, n) == tail);
  memset(m.base + hole, 4, n);
  zx_memory_free(&m, hole);
  assert(zx_memory_trim(&m, 0));
  /* A zeroed table takes no pages, and a freed picture atlas leaves at once. */
  zx_memory_free(&m, tail);
  assert(zx_memory_zeroed(&m, n, 1) == tail);
  for (unsigned i = 0; i < n; i += i < 64 || i > n - 64 ? 1 : 61) {
    assert(!m.base[tail + i]);
  }
  memset(m.base + tail, 5, n);
  unsigned used = resident(m.base, m.size);
  zx_memory_free(&m, tail);
  assert(zx_memory_zeroed(&m, n, 1) == tail);
  assert(used - resident(m.base, m.size) >= n / page - 2);
  assert(m.base[tail - 1] == zx_memory_word(&m, tail - 4) >> 24 && !m.base[tail] &&
         !m.base[tail + n - 1]);
  uint32_t atlas = zx_memory_alloc(&m, 2 * n);
  memset(m.base + atlas, 6, 2 * n);
  unsigned full = resident(m.base, m.size);
  zx_memory_free(&m, atlas);
  assert(full - resident(m.base, m.size) >= 2 * n / page - 2);
  assert(zx_memory_alloc(&m, 2 * n) == atlas);
  zx_memory_dispose(&m);
}
