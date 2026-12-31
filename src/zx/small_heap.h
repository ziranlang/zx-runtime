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
  ZX_SLOT_STEP = 16,
  /* Slots are at least this far apart. */
  ZX_SLOT_GRAIN = sizeof(void *) == 8 ? 64 : 32,
  ZX_PAGE_WORDS = ZX_PAGE_BYTES / ZX_SLOT_GRAIN / 32,
  /* A full run of free slots is about this long. */
  ZX_RUN_BYTES = 4096,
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
  /* Plain records fully traced from arrays during this collection. */
  unsigned traced, fields;
  /* The slots that survived the last collection, and those marked in this one. */
  uint32_t kept[ZX_PAGE_WORDS], marked[ZX_PAGE_WORDS];
  ZxSlotHeader data[];
};

struct ZxHeapPool {
  ZxHeapPage *available[ZX_SIZE_CLASSES];
  ZxHeapPage *pages, *spare;
  unsigned spares;
  unsigned short reserved[ZX_SIZE_CLASSES];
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

/* Only skip groups that cannot contain a reference. Unsigned comparison
   deliberately sends boxed locals and other negative tags to the scalar walk. */
#if defined(__ANDROID__) && defined(__ARM_NEON)
static inline int zx_scalar_group(const ZxValue *v) {
  _Static_assert(sizeof(ZxValue) == 16 && offsetof(ZxValue, type) == 0 &&
                     sizeof v->type == 4 && ZX_STRING == 3,
                 "ZX tag layout");
  unsigned highest;
#if defined(__aarch64__)
  __asm__("ld4 {v0.4s, v1.4s, v2.4s, v3.4s}, [%1]\n\t"
          "umaxv s0, v0.4s\n\tfmov %w0, s0"
          : "=r"(highest)
          : "r"(v), "m"(*(const ZxValue(*)[4])v)
          : "v0", "v1", "v2", "v3");
#else
  const ZxValue *next = v + 2;
  __asm__("vld4.32 {d0-d3}, [%1]\n\tvld4.32 {d4-d7}, [%2]\n\t"
          "vmax.u32 d0, d0, d4\n\tvpmax.u32 d0, d0, d0\n\tvmov.32 %0, d0[0]"
          : "=r"(highest)
          : "r"(v), "r"(next), "m"(*(const ZxValue(*)[4])v)
          : "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7");
#endif
  return highest < ZX_STRING;
}
#endif

static inline void zx_page_keep_marks(ZxHeapPage *page) {
#if defined(__ANDROID__) && defined(__ARM_NEON)
  _Static_assert(ZX_PAGE_WORDS % 8 == 0, "complete pairs of vectors");
  for (unsigned i = 0; i < ZX_PAGE_WORDS; i += 8) {
    __asm__(
#if defined(__aarch64__)
        "ldp q0, q1, [%0]\n\tstp q0, q1, [%1]\n\t"
        "movi v0.16b, #0\n\tstp q0, q0, [%0]"
        :
        : "r"(page->marked + i), "r"(page->kept + i)
        : "v0", "v1", "memory"
#else
        "vld1.32 {d0-d3}, [%0]\n\tvst1.32 {d0-d3}, [%1]\n\t"
        "veor q0, q0, q0\n\tveor q1, q1, q1\n\tvst1.32 {d0-d3}, [%0]"
        :
        : "r"(page->marked + i), "r"(page->kept + i)
        : "d0", "d1", "d2", "d3", "memory"
#endif
    );
  }
#else
  memcpy(page->kept, page->marked, sizeof page->kept);
  memset(page->marked, 0, sizeof page->marked);
#endif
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

static inline void zx_page_mark(ZxHeapPage *page, ZxHeap *heap) {
  unsigned bit = zx_page_bit(page, heap);
  page->marked[bit / 32] |= UINT32_C(1) << bit % 32;
}

/* A fully traced record needs no worklist link. Its bit remains authoritative
   for aliases, weak keys and finalizer tokens until sweeping finishes. */
static inline int zx_heap_marked(const ZxHeap *heap) {
  if (heap->mark || heap->type != ZX_OBJECT) {
    return heap->mark != NULL;
  }
  const ZxHeapPage *page = ((const ZxSlotHeader *)heap - 1)->page;
  return page && zx_page_has(page->marked, zx_page_bit(page, heap));
}

static inline void zx_heap_mark(ZxHeap *heap, ZxHeap *mark) {
  heap->mark = mark;
  ZxHeapPage *page = ((ZxSlotHeader *)heap - 1)->page;
  if (page) {
    zx_page_mark(page, heap);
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

/* The next free slots in a row, which count as live values from now on. */
static __attribute__((noinline, unused)) void zx_run_fill(ZxRuntime *r,
                                                          unsigned bucket) {
  ZxHeapPage *page = r->heap_pool ? r->heap_pool->available[bucket] : NULL;
  if (!page) {
    page = zx_page_new(r, bucket);
  }
  /* Reserve one slot on first use. Grow with demand across page boundaries,
     keeping runs small until this class has consumed two pages of slots
     since collection. Busy classes then use full runs. */
  ZxRun *run = &r->texts.runs[bucket];
  unsigned prior = run->page ? r->heap_pool->reserved[bucket] : 0;
  int busy = prior * page->stride >= 2 * ZX_PAGE_BYTES;
  unsigned extra = (busy ? ZX_RUN_BYTES : ZX_RUN_BYTES / 4) / page->stride;
  if (!busy && extra > prior / 8) {
    extra = prior / 8;
  }
  unsigned first = page->free, end = first + 1, limit = end + extra;
  if (limit > page->count) {
    limit = page->count;
  }
  /* Slots past the high-water mark cannot have survived collection. */
  while (end < limit && end < page->used &&
         !zx_page_has(page->kept, zx_page_bit(page, zx_page_slot(page, end)))) {
    end++;
  }
  if (end >= page->used) {
    end = limit;
    page->used = end;
  }
  if (!busy) {
    r->heap_pool->reserved[bucket] = prior + end - first;
  }
  page->live += end - first;
  page->free = zx_page_free(page, end);
  if (page->free == page->count) {
    zx_page_remove(page);
  }
  size_t bytes = (size_t)(end - first) * page->stride;
  r->heap_count += end - first;
  r->allocation_bytes += bytes;
  char *start = (char *)zx_page_slot(page, first) - sizeof(ZxSlotHeader);
  *run = (ZxRun){start, start + bytes, page, page->stride};
}

/* Gives the unused slots back, before something looks at the pages. */
static inline void zx_runs_end(ZxRuntime *r) {
  for (unsigned i = 0; i < ZX_SIZE_CLASSES; i++) {
    ZxRun *run = &r->texts.runs[i];
    if (run->next != run->end) {
      /* Count while clearing tags, avoiding a separate pass and division.
         Never read the payload of a slot that was not allocated. */
      unsigned unused = 0;
      for (char *slot = run->next; slot != run->end; slot += run->stride) {
        ZxHeap *heap = (ZxHeap *)((ZxSlotHeader *)slot + 1);
#if defined(__ANDROID__) && defined(__aarch64__)
        __asm__("strh wzr, %0" : "=m"(heap->type));
#elif defined(__ANDROID__) && defined(__ARM_NEON)
        __asm__("strh %1, %0" : "=Q"(heap->type) : "r"(0));
#else
        heap->type = 0;
#endif
        unused++;
      }
      run->page->live -= unused;
      r->heap_count -= unused;
    }
    *run = (ZxRun){0};
  }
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
    r->heap_count++;
    r->allocation_bytes += bytes;
    return block;
  }
  unsigned bucket = (bytes - 1) / ZX_SLOT_STEP;
  ZxRun *run = &r->texts.runs[bucket];
  if (run->next == run->end) {
    zx_run_fill(r, bucket);
  }
  slot = (ZxSlotHeader *)run->next;
  run->next += run->stride;
  slot->page = run->page;
#if defined(__GNUC__) && defined(__x86_64__) && defined(__SSE2__) && !defined(__ILP32__)
  /* The allocator owns precisely this header. Never clear the start of a
     caller-initialized text or record, even on a reused, unaligned slot. */
  if (clear == sizeof(ZxHeap)) {
    _Static_assert(sizeof(ZxHeap) == 64, "x86-64 heap header");
    ZxHeap *heap = (ZxHeap *)(slot + 1);
    __asm__("pxor %%xmm0, %%xmm0\n\tmovdqu %%xmm0, (%1)\n\t"
            "movdqu %%xmm0, 16(%1)\n\tmovdqu %%xmm0, 32(%1)\n\t"
            "movdqu %%xmm0, 48(%1)"
            : "=m"(*heap)
            : "r"(heap)
            : "xmm0");
    return heap;
  }
#elif defined(__ANDROID__) && defined(__ARM_NEON)
  /* Text and record builders fill the payload themselves. Clear exactly
     their header, leaving the bytes immediately following it untouched. */
  if (clear == sizeof(ZxHeap)) {
    ZxHeap *heap = (ZxHeap *)(slot + 1);
#ifdef __aarch64__
    _Static_assert(sizeof(ZxHeap) == 64, "ARM64 heap header");
    __asm__("movi v0.16b, #0\n\tstp q0, q0, [%1]\n\tstp q0, q0, [%1, #32]"
            : "=m"(*heap)
            : "r"(heap)
            : "v0");
#else
    _Static_assert(sizeof(ZxHeap) == 36, "ARMv7 heap header");
    __asm__("veor q0, q0, q0\n\tveor q1, q1, q1\n\t"
            "vst1.8 {d0-d3}, [%1]\n\tstr %2, [%1, #32]"
            : "=m"(*heap)
            : "r"(heap), "r"(0)
            : "q0", "q1");
#endif
    return heap;
  }
#endif
  return memset(slot + 1, 0, clear);
}

/* Frees a block that is not in a page. */
static inline void zx_heap_drop(ZxHeap *heap) {
  if (heap) {
    free((ZxSlotHeader *)heap - 1);
  }
}
#endif
