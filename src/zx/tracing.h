/* Finds the values that the program can reach. The program waits while this runs. In a
   large heap other threads help, so that it waits less. Included by value.c. */
#if defined(__linux__) && !defined(ZX_PORTABLE)
#ifndef ZX_TRACE_HELPERS
#define ZX_TRACE_HELPERS 3
#endif
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

/* Values that wait for a thread: a chain linked by their marks, or a range. */
typedef struct {
  ZxHeap *chain;
  const ZxValue *values;
  size_t count;
} TraceWork;

typedef struct TraceCrew TraceCrew;

/* The work of one thread. The last link of CHAIN points to itself, leaving NULL
   exclusively for values that nothing has reached. */
typedef struct {
  ZxHeap *chain;
  /* The other threads, or NULL, and where the main thread keeps them. */
  TraceCrew *crew, *room;
  /* About how many values this thread has seen, until it asks for help. */
  size_t seen;
} Tracer;

/* The trace callback ABI passes only a value. Each collection saves the caller's
   tracer so a host can trace an independent runtime on this thread. */
static _Thread_local Tracer *tracing;

#ifdef ZX_TRACE_HELPERS
enum { TRACE_ALONE = 8192, TRACE_WORKS = 64, TRACE_SPAN = 1024, TRACE_SHARE = 64 };

struct TraceCrew {
  pthread_mutex_t lock;
  pthread_cond_t wake, rest;
  ZxRuntime *runtime;
  TraceWork works[TRACE_WORKS];
  /* Changed under the lock. A thread that may share its work reads them without it. */
  int queued, busy;
  int started, stopped;
  /* Values with a trace function of a module, which only the main thread calls. */
  ZxHeap *hosted;
  pthread_t threads[ZX_TRACE_HELPERS];
};

/* Another thread may look at the mark to learn whether it is there. */
static inline void trace_link(ZxHeap *heap, ZxHeap *next) {
  __atomic_store_n(&heap->mark, next, __ATOMIC_RELAXED);
}

/* Whether this thread is the first to reach HEAP while others look too. */
static inline int trace_claim(ZxHeap *heap) {
  ZxHeapPage *page = ((ZxSlotHeader *)heap - 1)->page;
  if (page) {
    unsigned bit = zx_page_bit(page, heap);
    uint32_t *word = &page->marked[bit / 32], mask = UINT32_C(1) << bit % 32;
    return !(__atomic_load_n(word, __ATOMIC_RELAXED) & mask) &&
           !(__atomic_fetch_or(word, mask, __ATOMIC_RELAXED) & mask);
  }
  ZxHeap *none = NULL;
  return !__atomic_load_n(&heap->mark, __ATOMIC_RELAXED) &&
         __atomic_compare_exchange_n(&heap->mark, &none, heap, 0, __ATOMIC_RELAXED,
                                     __ATOMIC_RELAXED);
}
#endif

static inline void mark_into(Tracer *t, ZxValue value) {
  if (!zx_is_reference(value) || !value.heap) {
    return;
  }
  ZxHeap *heap = value.heap;
#ifdef ZX_TRACE_HELPERS
  if (t->crew) {
    if (!trace_claim(heap)) {
      return;
    }
    trace_link(heap, t->chain ? t->chain : heap);
    if (heap->type != ZX_STRING) {
      t->chain = heap;
    } else if (heap->room && heap->room->owner && trace_claim(heap->room->owner)) {
      trace_link(heap->room->owner, heap);
    }
    return;
  }
#endif
  if (zx_heap_marked(heap)) {
    return;
  }
  zx_heap_mark(heap, t->chain ? t->chain : heap);
  if (heap->type != ZX_STRING) {
    t->chain = heap;
  } else if (heap->room && heap->room->owner) {
    /* The mark of a text is never followed, so any value but NULL will do. */
    zx_heap_mark(heap->room->owner, heap);
  }
}

static void mark(ZxValue value) {
  mark_into(tracing, value);
}

#ifdef ZX_LINUX_TEXT_SSE2
/* Reduce sixteen tags to four unsigned maxima. Only the first word in each
   slot is a tag. Payload and padding lanes cannot influence the result.
   Negative tags (including boxed locals) must reach mark_into. */
__attribute__((target("avx512f"))) static size_t scalar_prefix(const ZxValue *values,
                                                               size_t count) {
  _Static_assert(sizeof(ZxValue) == 16 && offsetof(ZxValue, type) == 0 &&
                     sizeof values->type == 4 && ZX_STRING == 3,
                 "ZX tag layout");
  __m512i limit = _mm512_set1_epi32(ZX_STRING - 1);
  size_t i = 0;
  for (; count - i >= 16; i += 16) {
    const ZxValue *p = values + i;
    unsigned mask;
    __asm__("vmovdqu32 (%1), %%zmm0\n\tvmovdqu32 128(%1), %%zmm1\n\t"
            "vpmaxud 64(%1), %%zmm0, %%zmm0\n\tvpmaxud 192(%1), %%zmm1, %%zmm1\n\t"
            "vpmaxud %%zmm1, %%zmm0, %%zmm0\n\tvpcmpud $1, %%zmm0, %2, %%k1\n\t"
            "kmovw %%k1, %0"
            : "=r"(mask)
            : "r"(p), "v"(limit), "m"(*(const ZxValue(*)[16])p)
            : "zmm0", "zmm1", "k1");
    if (mask & 0x1111) {
      break;
    }
  }
  return i;
}
#endif

/* The tracer comes from the thread-local pointer once per collection. On hosts with
   emulated TLS, resolving it inside this loop's function costs a runtime
   call for every nonempty object, even for arrays of scalars. */
static void mark_values(Tracer *t, const ZxValue *values, size_t count) {
#ifdef ZX_LINUX_TEXT_SSE2
  if (count >= 64 && __builtin_cpu_supports("avx512f")) {
    size_t skipped = scalar_prefix(values, count);
    values += skipped;
    count -= skipped;
  }
#elif defined(__ANDROID__) && defined(__ARM_NEON)
  while (count >= 4) {
    if (!zx_scalar_group(values)) {
      for (unsigned i = 0; i < 4; ++i) {
        mark_into(t, values[i]);
      }
    }
    values += 4;
    count -= 4;
  }
#endif
  for (size_t i = 0; i < count; i++) {
    mark_into(t, values[i]);
  }
}

static void mark_names(ZxRuntime *r, Tracer *t, ZxNames *names) {
#ifdef ZX_TRACE_HELPERS
  /* Two threads that both find the old round mark the same names, which is no harm. */
  if (__atomic_load_n(&names->round, __ATOMIC_RELAXED) != r->names_round) {
    __atomic_store_n(&names->round, r->names_round, __ATOMIC_RELAXED);
    mark_values(t, names->keys, names->count);
  }
#else
  if (names->round != r->names_round) {
    names->round = r->names_round;
    mark_values(t, names->keys, names->count);
  }
#endif
}

/* The records of one page that mark_array has traced in place. */
typedef struct {
  ZxHeapPage *page;
  unsigned records, fields;
} TracedPage;

static void traced_page_end(const Tracer *t, TracedPage *at) {
  if (!at->records) {
    return;
  }
#ifdef ZX_TRACE_HELPERS
  if (t->crew) {
    __atomic_fetch_add(&at->page->traced, at->records, __ATOMIC_RELAXED);
    __atomic_fetch_add(&at->page->fields, at->fields, __ATOMIC_RELAXED);
    at->records = at->fields = 0;
    return;
  }
#endif
  (void)t;
  at->page->traced += at->records;
  at->page->fields += at->fields;
  at->records = at->fields = 0;
}

/* Scan flat records while their headers are hot instead of linking every
   row into the pending list and walking the array again in reverse. Mark
   children normally so cycles and nested arrays never recurse here. */
static void mark_array(ZxRuntime *r, Tracer *t, const ZxValue *items, size_t length) {
  TracedPage at = {0};
  for (size_t i = 0; i < length; i++) {
    ZxValue item = items[i];
    if (item.type == ZX_OBJECT && item.heap) {
      ZxHeap *row = item.heap;
      /* Adjacent records often share a page across several snapshots. Read
         its mark bitmap before touching another cold record header. The page
         stays allocated throughout tracing, even when the array is sparse. */
      if (!at.page || (uintptr_t)row - (uintptr_t)at.page >= ZX_PAGE_BYTES) {
        traced_page_end(t, &at);
        at.page = ((ZxSlotHeader *)row - 1)->page;
      }
      unsigned bit = at.page ? zx_page_bit(at.page, row) : 0;
#ifdef ZX_TRACE_HELPERS
      if (at.page &&
          __atomic_load_n(&at.page->marked[bit / 32], __ATOMIC_RELAXED) >> bit % 32 &
              1) {
        continue;
      }
#else
      if (at.page && zx_page_has(at.page->marked, bit)) {
        continue;
      }
#endif
      if (!at.page || row->type != ZX_OBJECT || row->data) {
        mark_into(t, item);
        continue;
      }
      ZxNames *names = shared_names(row);
      if (names) {
#ifdef ZX_TRACE_HELPERS
        if (t->crew) {
          if (!trace_claim(row)) {
            continue;
          }
        } else {
          zx_page_mark(at.page, row);
        }
#else
        zx_page_mark(at.page, row);
#endif
        at.records++;
        at.fields += row->length;
        mark_names(r, t, names);
        mark_values(t, row->items, row->length);
        continue;
      }
    }
    mark_into(t, item);
  }
  traced_page_end(t, &at);
}

static void trace_range(ZxRuntime *r, Tracer *t, const ZxValue *values, size_t count) {
  /* Keep the ordinary tight loop for short and numeric arrays. */
  if (count >= 64 && values[0].type == ZX_OBJECT) {
    mark_array(r, t, values, count);
  } else {
    mark_values(t, values, count);
  }
}

static void trace_shared(ZxRuntime *r, Tracer *t, const ZxValue *values, size_t count);

/* Marks what HEAP refers to, except what only its own trace function knows. */
static void trace_heap(ZxRuntime *r, Tracer *t, ZxHeap *heap) {
  if (heap->type == ZX_ARRAY) {
    trace_shared(r, t, heap->items, heap->length);
  } else {
    mark_values(t, heap->items, heap->length);
  }
  if (heap->type == ZX_OBJECT) {
    ZxNames *names = shared_names(heap);
    if (!names) {
      mark_values(t, heap->keys, heap->length);
    } else {
      mark_names(r, t, names);
    }
    ObjectIndex *info = heap->data;
    if (info) {
      mark_into(t, info->descriptors);
      mark_into(t, info->prototype);
      mark_into(t, info->boxed);
      mark_into(t, info->state);
      if (info->numbers) {
        mark_into(t, (ZxValue){ZX_OBJECT, .heap = info->numbers});
      }
      if (info->iterator_state) {
        mark_into(t, (ZxValue){ZX_FUNCTION, .heap = info->iterator_state});
      }
    }
  } else if (heap->type == ZX_FUNCTION) {
    if (heap->builtin == ZX_HEAP_CLOSURE && heap->closure_prototype) {
      mark_into(t, (ZxValue){ZX_OBJECT, .heap = heap->closure_prototype});
    }
    if (heap->data) {
      mark_into(t, (ZxValue){ZX_OBJECT, .heap = heap->data});
    }
  } else if (heap->type == ZX_ARRAY) {
    if (heap->array_prototype) {
      mark_into(t, (ZxValue){ZX_OBJECT, .heap = heap->array_prototype});
    }
    if (heap->data) {
      mark_into(t, (ZxValue){ZX_OBJECT, .heap = heap->data});
    }
  }
}

static ZxHeap *trace_next(Tracer *t) {
  ZxHeap *heap = t->chain;
  t->chain = heap->mark == heap ? NULL : heap->mark;
  t->seen++;
  return heap;
}

#ifdef ZX_TRACE_HELPERS
static int trace_put(TraceCrew *crew, TraceWork work) {
  pthread_mutex_lock(&crew->lock);
  int room = crew->queued < TRACE_WORKS;
  if (room) {
    crew->works[crew->queued] = work;
    __atomic_store_n(&crew->queued, crew->queued + 1, __ATOMIC_RELAXED);
    pthread_cond_signal(&crew->wake);
    pthread_cond_signal(&crew->rest);
  }
  pthread_mutex_unlock(&crew->lock);
  return room;
}

/* Call this with the lock and only when a work is queued. */
static TraceWork trace_take(TraceCrew *crew) {
  __atomic_store_n(&crew->queued, crew->queued - 1, __ATOMIC_RELAXED);
  return crew->works[crew->queued];
}

/* Gives the first links of a long chain away when a thread has nothing to do. */
static void trace_give(Tracer *t) {
  TraceCrew *crew = t->crew;
  if (__atomic_load_n(&crew->queued, __ATOMIC_RELAXED) +
          __atomic_load_n(&crew->busy, __ATOMIC_RELAXED) >=
      crew->started) {
    return;
  }
  ZxHeap *last = t->chain;
  for (int i = 1; last && i < TRACE_SHARE; i++) {
    last = last->mark == last ? NULL : last->mark;
  }
  if (!last || last->mark == last) {
    return;
  }
  ZxHeap *first = t->chain, *rest = last->mark;
  trace_link(last, last);
  if (trace_put(crew, (TraceWork){.chain = first})) {
    t->chain = rest;
  } else {
    trace_link(last, rest);
  }
}

static void trace_work(ZxRuntime *r, Tracer *t, TraceWork work) {
  t->chain = work.chain;
  if (work.count) {
    trace_range(r, t, work.values, work.count);
  }
}

static void *trace_help(void *argument) {
  TraceCrew *crew = argument;
  ZxRuntime *r = crew->runtime;
  Tracer own = {.crew = crew};
  pthread_mutex_lock(&crew->lock);
  for (;;) {
    while (!crew->queued && !crew->stopped) {
      pthread_cond_wait(&crew->wake, &crew->lock);
    }
    if (!crew->queued) {
      break;
    }
    TraceWork work = trace_take(crew);
    __atomic_store_n(&crew->busy, crew->busy + 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&crew->lock);
    trace_work(r, &own, work);
    while (own.chain) {
      ZxHeap *heap = trace_next(&own);
      if (heap->type == ZX_USERDATA && heap->userdata_class->trace) {
        pthread_mutex_lock(&crew->lock);
        trace_link(heap, crew->hosted ? crew->hosted : heap);
        crew->hosted = heap;
        pthread_cond_signal(&crew->rest);
        pthread_mutex_unlock(&crew->lock);
        continue;
      }
      trace_heap(r, &own, heap);
      if (own.seen % 32 == 0 && own.chain) {
        trace_give(&own);
      }
    }
    pthread_mutex_lock(&crew->lock);
    __atomic_store_n(&crew->busy, crew->busy - 1, __ATOMIC_RELAXED);
    pthread_cond_signal(&crew->rest);
  }
  pthread_mutex_unlock(&crew->lock);
  return NULL;
}

/* How many processors this thread may use. */
static int trace_processors(void) {
  unsigned long set[1024 / (8 * sizeof(long))] = {0};
  int count = 0;
  if (syscall(SYS_sched_getaffinity, 0, sizeof set, set) > 0) {
    for (size_t i = 0; i < sizeof set / sizeof *set; i++) {
      count += __builtin_popcountl(set[i]);
    }
  }
  return count;
}

/* Starts the helpers, when the last collection kept many values or once this one has
   seen many. A host that allows no more threads traces with those it has. */
static void trace_call(ZxRuntime *r, Tracer *t) {
  TraceCrew *crew = t->room;
  int helpers = trace_processors() - 1;
  if (helpers > ZX_TRACE_HELPERS) {
    helpers = ZX_TRACE_HELPERS;
  }
  if (helpers < 1) {
    return;
  }
  *crew = (TraceCrew){.runtime = r};
  pthread_attr_t attributes;
  if (pthread_attr_init(&attributes)) {
    return;
  }
  pthread_mutex_init(&crew->lock, NULL);
  pthread_cond_init(&crew->wake, NULL);
  pthread_cond_init(&crew->rest, NULL);
  pthread_attr_setstacksize(&attributes, 256 * 1024);
  /* The program's signal handlers belong to its own threads. */
  sigset_t all, before;
  sigfillset(&all);
  pthread_sigmask(SIG_SETMASK, &all, &before);
  int started = 0;
  pthread_mutex_lock(&crew->lock);
  while (started < helpers &&
         !pthread_create(&crew->threads[started], &attributes, trace_help, crew)) {
    started++;
  }
  crew->started = started;
  pthread_mutex_unlock(&crew->lock);
  pthread_sigmask(SIG_SETMASK, &before, NULL);
  pthread_attr_destroy(&attributes);
  t->crew = crew;
}

static void trace_dismiss(Tracer *t) {
  TraceCrew *crew = t->crew;
  if (!crew) {
    return;
  }
  pthread_mutex_lock(&crew->lock);
  crew->stopped = 1;
  pthread_cond_broadcast(&crew->wake);
  pthread_mutex_unlock(&crew->lock);
  for (int i = 0; i < crew->started; i++) {
    pthread_join(crew->threads[i], NULL);
  }
  pthread_cond_destroy(&crew->rest);
  pthread_cond_destroy(&crew->wake);
  pthread_mutex_destroy(&crew->lock);
  t->crew = NULL;
}

/* Gives the main thread something to do. Returns 0 when no thread has work left. */
static int trace_wait(ZxRuntime *r, Tracer *t) {
  TraceCrew *crew = t->crew;
  pthread_mutex_lock(&crew->lock);
  while (!crew->queued && !crew->hosted && crew->busy) {
    pthread_cond_wait(&crew->rest, &crew->lock);
  }
  TraceWork work = {.chain = crew->hosted};
  crew->hosted = NULL;
  if (!work.chain && crew->queued) {
    work = trace_take(crew);
  }
  pthread_mutex_unlock(&crew->lock);
  trace_work(r, t, work);
  return work.chain || work.count;
}
#endif

/* Marks the values of a range, and lets the helpers take most of a long one. */
static void trace_shared(ZxRuntime *r, Tracer *t, const ZxValue *values, size_t count) {
#ifdef ZX_TRACE_HELPERS
  if (t->crew && count >= 2 * TRACE_SPAN) {
    size_t span = count / (TRACE_WORKS / 2);
    if (span < TRACE_SPAN) {
      span = TRACE_SPAN;
    }
    while (count >= 2 * span &&
           trace_put(t->crew,
                     (TraceWork){.values = values + count - span, .count = span})) {
      count -= span;
    }
  }
#endif
  trace_range(r, t, values, count);
}
