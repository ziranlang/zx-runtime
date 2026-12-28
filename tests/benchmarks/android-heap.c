/* Build with NDK clang -Os -Isrc -I.deps/spec/src. Exercise the actual
   page allocator without linking the interpreter or allocating guest roots. */
#include "zx/small_heap.h"
#include <assert.h>
#include <stdio.h>
#include <time.h>

_Noreturn void zx_error(const char *message, ...) {
  fprintf(stderr, "%s\n", message);
  abort();
}

static void destroy(ZxRuntime *r) {
  ZxHeapPool *pool = r->heap_pool;
  while (pool->pages) {
    ZxHeapPage *next = pool->pages->next_page;
    free(pool->pages);
    pool->pages = next;
  }
  free(pool);
}

static void check_slots(void) {
  ZxRuntime r = {0};
  size_t allocated = 0;
  for (size_t size = sizeof(ZxHeap); size <= ZX_SIZE_CLASSES * ZX_SLOT_STEP; size++) {
    size_t clear = size % 3 == 0 ? sizeof(ZxHeap) : size;
    unsigned bucket = (size - 1) / ZX_SLOT_STEP;
    ZxRun *run = &r.texts.runs[bucket];
    if (run->next == run->end) {
      zx_run_fill(&r, bucket);
      memset(run->next, 0xa5, run->end - run->next);
    }
    unsigned char *bytes = zx_heap_block(&r, size, clear);
    for (size_t j = 0; j < clear; j++) {
      assert(!bytes[j]);
    }
    for (size_t j = clear; j < size; j++) {
      assert(bytes[j] == 0xa5);
    }
    ZxHeap *h = (ZxHeap *)bytes;
    h->type = ZX_OBJECT;
    ZxHeapPage *page = ((ZxSlotHeader *)h - 1)->page;
    assert(page && page->stride >= size + sizeof(ZxSlotHeader));
    allocated++;
  }
  assert(r.heap_count - zx_runs_unused(&r) == allocated);
  zx_runs_end(&r);
  assert(r.heap_count == allocated && !zx_runs_unused(&r));
  for (ZxHeapPage *p = r.heap_pool->pages; p; p = p->next_page) {
    unsigned live = 0;
    for (unsigned i = 0; i < p->used; i++) {
      ZxHeap *h = zx_page_slot(p, i);
      assert(!h->type || h->type == ZX_OBJECT);
      live += h->type != 0;
    }
    assert(live == p->live);
  }
  destroy(&r);
}

static void measure(void) {
  enum { N = 16000, repeats = 90 };

  clock_t elapsed = 0;
  for (int pass = 0; pass < repeats; pass++) {
    ZxRuntime r = {0};
    clock_t start = clock();
    for (int i = 0; i < N; i++) {
      ZxHeap *h = zx_heap_block(&r, sizeof(ZxHeap) + 16, sizeof(ZxHeap));
      h->type = ZX_STRING;
    }
    zx_runs_end(&r);
    elapsed += clock() - start;
    assert(r.heap_count == N);
    destroy(&r);
  }
  printf("%.2f ns/allocation\n", (double)elapsed * 1e9 / CLOCKS_PER_SEC / N / repeats);
}

static void check_marks(void) {
  ZxHeapPage page = {0};
  for (unsigned bit = 0; bit < ZX_PAGE_WORDS * 32; bit++) {
    page.marked[bit / 32] = 1u << (bit % 32);
    zx_page_keep_marks(&page);
    for (unsigned i = 0; i < ZX_PAGE_WORDS; ++i) {
      assert(page.marked[i] == 0);
      assert(page.kept[i] == (i == bit / 32 ? 1u << (bit % 32) : 0));
    }
  }
#if defined(__ANDROID__) && defined(__ARM_NEON)
  ZxValue values[4] = {{0}};
  for (unsigned i = 0; i < 4; ++i) {
    for (int tag = -2; tag <= ZX_CELL; ++tag) {
      values[i].type = tag;
      assert(zx_scalar_group(values) == (tag >= ZX_VOID && tag < ZX_STRING));
    }
    values[i].type = ZX_BOOLEAN;
  }
#endif
}

int main(void) {
  check_marks();
  check_slots();
  for (int i = 0; i < 5; i++) {
    measure();
  }
}
