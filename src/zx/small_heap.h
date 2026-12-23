#ifndef ZIRAN_ZX_SMALL_HEAP_H
#define ZIRAN_ZX_SMALL_HEAP_H
#include "runtime.h"
#include <stdlib.h>
#include <string.h>

/* Fixed payloads follow the header. The flexible member also supplies the
   alignment required by ZxValue on 32-bit hosts. */
typedef struct {
  ZxHeap header;
  ZxValue items[];
} FixedHeap;

/* Nonmoving pages for short-lived values. No reference into a live object
   changes during collection. A collection marks live values in a table of their
   page, so it never reads a dead one, unless a value of that page owns memory
   outside the page. Larger blocks are linked from the runtime. */
enum {
  ZX_PAGE_BYTES = 32768,
  ZX_SIZE_CLASSES = 64,
  ZX_SLOT_STEP = 16,
  /* Slots are at least this far apart. */
  ZX_SLOT_GRAIN = sizeof(void *) == 8 ? 64 : 32,
  ZX_PAGE_WORDS = ZX_PAGE_BYTES / ZX_SLOT_GRAIN / 32,
  /* Empty pages that stay for the next values: as much as any program may
     allocate between two collections. */
  ZX_SPARE_PAGES = 1024 * 1024 / ZX_PAGE_BYTES
};
typedef struct ZxHeapPage ZxHeapPage;
typedef struct ZxHeapPool ZxHeapPool;

typedef union {
  ZxHeapPage *page;
  double alignment;
} ZxSlotHeader;

_Static_assert(sizeof(ZxHeap) + sizeof(ZxSlotHeader) >= ZX_SLOT_GRAIN,
               "two slots would share a mark");

struct ZxHeapPage {
  /* The next page with a free slot. A full page has no PREV. */
  ZxHeapPage *next, **prev;
  ZxHeapPage *next_page;
  /* FREE is the next free slot, and the slots from USED on were never used. */
  unsigned live, free, used, count, stride, bucket;
  /* Whether a value may own memory outside the page. */
  int owns;
  /* The slots that survived the last collection, and those marked in this one. */
  uint32_t kept[ZX_PAGE_WORDS], marked[ZX_PAGE_WORDS];
  ZxSlotHeader data[];
};

struct ZxHeapPool {
  ZxHeapPage *available[ZX_SIZE_CLASSES];
  ZxHeapPage *pages, *spare;
  unsigned spares;
};

static inline void zx_page_add(ZxHeapPool *pool, ZxHeapPage *page) {
  ZxHeapPage **head = &pool->available[page->bucket];
  page->next = *head;
  page->prev = head;
  if (page->next) {
    page->next->prev = &page->next;
  }
  *head = page;
}

static inline void zx_page_remove(ZxHeapPage *page) {
  if (page->next) {
    page->next->prev = page->prev;
  }
  *page->prev = page->next;
  page->prev = NULL;
}

static inline ZxHeap *zx_page_slot(ZxHeapPage *page, unsigned index) {
  return (ZxHeap *)((ZxSlotHeader *)((unsigned char *)page->data +
                                     (size_t)index * page->stride) +
                    1);
}

/* The bit of HEAP in the tables of its page. */
static inline unsigned zx_page_bit(const ZxHeapPage *page, const ZxHeap *heap) {
  return (unsigned)((const unsigned char *)heap - (const unsigned char *)page) /
         ZX_SLOT_GRAIN;
}

static inline int zx_page_has(const uint32_t *table, unsigned bit) {
  return table[bit / 32] >> bit % 32 & 1;
}

/* The first slot from INDEX on that did not survive the last collection. */
static inline unsigned zx_page_free(ZxHeapPage *page, unsigned index) {
  while (index < page->count &&
         zx_page_has(page->kept, zx_page_bit(page, zx_page_slot(page, index)))) {
    index++;
  }
  return index;
}

static inline void zx_heap_mark(ZxHeap *heap, ZxHeap *mark) {
  heap->mark = mark;
  ZxHeapPage *page = ((ZxSlotHeader *)heap - 1)->page;
  if (page) {
    unsigned bit = zx_page_bit(page, heap);
    page->marked[bit / 32] |= UINT32_C(1) << bit % 32;
  }
}

/* Call this before HEAP gets memory of its own that its collection must free. */
static inline void zx_heap_owns(ZxHeap *heap) {
  ZxHeapPage *page = ((ZxSlotHeader *)heap - 1)->page;
  if (page) {
    page->owns = 1;
  }
}

static inline ZxHeapPage *zx_page_new(ZxRuntime *r, unsigned bucket) {
  if (!r->heap_pool) {
    r->heap_pool = calloc(1, sizeof *r->heap_pool);
    if (!r->heap_pool) {
      zx_error("out of memory");
    }
  }
  ZxHeapPool *pool = r->heap_pool;
  ZxHeapPage *page = pool->spare;
  if (page) {
    pool->spare = page->next_page;
    pool->spares--;
  } else {
    page = malloc(ZX_PAGE_BYTES);
    if (!page) {
      zx_error("out of memory");
    }
  }
  unsigned stride = sizeof(ZxSlotHeader) + (bucket + 1) * ZX_SLOT_STEP;
  *page = (ZxHeapPage){.next_page = pool->pages,
                       .count = (ZX_PAGE_BYTES - sizeof *page) / stride,
                       .stride = stride,
                       .bucket = bucket};
  pool->pages = page;
  zx_page_add(pool, page);
  return page;
}

/* A block that starts with a ZxHeap. The next collection frees it if it is not
   marked. The caller sets its type before that. */
static inline void *zx_heap_block(ZxRuntime *r, size_t bytes, size_t clear) {
  ZxSlotHeader *slot;
  if (bytes > ZX_SIZE_CLASSES * ZX_SLOT_STEP) {
    if (bytes > SIZE_MAX - sizeof *slot) {
      zx_error("heap allocation size overflow");
    }
    slot = malloc(sizeof *slot + bytes);
    if (!slot) {
      zx_error("out of memory");
    }
    slot->page = NULL;
    ZxHeap *block = memset(slot + 1, 0, clear);
    block->next = r->heap;
    r->heap = block;
    return block;
  }
  unsigned bucket = (bytes - 1) / ZX_SLOT_STEP;
  ZxHeapPage *page = r->heap_pool ? r->heap_pool->available[bucket] : NULL;
  if (!page) {
    page = zx_page_new(r, bucket);
  }
  ZxHeap *block = zx_page_slot(page, page->free);
  ((ZxSlotHeader *)block - 1)->page = page;
  page->live++;
  unsigned next = page->free + 1;
  if (next > page->used) {
    /* No slot from here on was ever used. */
    page->used = next;
  } else {
    next = zx_page_free(page, next);
  }
  page->free = next;
  if (next == page->count) {
    zx_page_remove(page);
  }
  return memset(block, 0, clear);
}

/* Frees a block that is not in a page. */
static inline void zx_heap_drop(ZxHeap *heap) {
  if (heap) {
    free((ZxSlotHeader *)heap - 1);
  }
}
#endif
