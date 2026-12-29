#ifndef ZIRAN_ZX_MEMORY_H
#define ZIRAN_ZX_MEMORY_H

#include "ops01.h"
#include "runtime.h"
#include <stdlib.h>
#include <string.h>

/* Raw C memory: one linear byte array owned by each runtime, like a Wasm
   memory. An address is a 32-bit byte offset and the first 16 bytes stay
   reserved, so zero is the null pointer. Like C, bounds and lifetimes inside
   the array are the program's business. An access outside the array traps.

   Allocations use power-of-two size classes. Each chunk has an eight-byte
   header holding its class and, while free, the next free chunk.

   A dynamic value stored in C memory lives in a side table keyed by its
   address. The four bytes at that address hold a marker derived from the
   address, so a later byte write makes the entry stale; the collector drops
   stale entries and marks the others. */
enum {
  ZX_MEMORY_RESERVED = 16,
  ZX_MEMORY_PAGE = 4096,
  ZX_MEMORY_STACK = 1u << 20,
  ZX_MEMORY_FIBER_STACK = 1u << 16
};

/* The array stops 64 KiB short of the 32-bit address space. */
#define ZX_MEMORY_LIMIT (UINT64_C(0x100000000) - 65536)

struct ZxMemoryRef {
  uint32_t address;
  ZxValue value;
};

/* Ends the program that owns this memory after an access outside it. */
_Noreturn void zx_memory_trap(ZxMemory *);
/* Throws the RangeError for C frames that need more than the shadow stack. */
_Noreturn void zx_memory_stack_error(ZxMemory *);

/* A 64-bit host reserves every address a program can form, so growing
   never moves the array and compiled code needs no check: a load or store
   outside the array faults, and the port turns the fault into a trap. Other
   hosts move the array as it grows. */
#if UINTPTR_MAX > UINT32_MAX && SIZE_MAX > UINT32_MAX && !defined(__EMSCRIPTEN__) &&   \
    (!defined(_WIN32) || defined(__x86_64__))
#define ZX_MEMORY_GUARDED 1
int zx_memory_reserve(ZxMemory *);
int zx_memory_commit(ZxMemory *, uint32_t size);
void zx_memory_release(ZxMemory *);
int zx_memory_trim(ZxMemory *, uint32_t pad);
#endif

/* The interpreter and the bulk operations check their ranges on every host. */
static inline void zx_memory_check(const ZxMemory *m, uint32_t address,
                                   uint64_t bytes) {
  /* The memory size is 32 bits. Reject larger lengths before adding so
     the end cannot wrap. Fixed-width loads and stores need one comparison. */
  if (bytes > UINT32_MAX || address + bytes > m->size) {
    zx_memory_trap((ZxMemory *)m);
  }
}

static inline uint32_t zx_memory_marker(uint32_t address) {
  return address ^ UINT32_C(0x9e3779b9);
}

/* 0 when the host has no room; the memory is then unchanged. */
static inline int zx_memory_grow(ZxMemory *m, uint64_t needed) {
  if (needed > ZX_MEMORY_LIMIT) {
    return 0;
  }
  uint64_t size = m->size ? m->size : 65536;
  while (size < needed) {
    size *= 2;
  }
  if (size > ZX_MEMORY_LIMIT) {
    size = ZX_MEMORY_LIMIT;
  }
  unsigned char *pages = realloc(m->ref_pages, (size_t)(size / ZX_MEMORY_PAGE));
  if (!pages) {
    return 0;
  }
  m->ref_pages = pages;
#ifdef ZX_MEMORY_GUARDED
  if (!zx_memory_commit(m, (uint32_t)size)) {
    m->refused = !m->size;
    return 0;
  }
#else
  /* The shadow stack reserves far more than most programs touch. Take such a
     jump as new zeroed storage, whose pages cost nothing until they are used,
     and extend storage that is already mostly in use in place. */
  int fresh = m->size <= size / 4;
  unsigned char *base =
      fresh ? calloc(1, (size_t)size) : realloc(m->base, (size_t)size);
  if (!base) {
    return 0;
  }
  if (!fresh) {
    memset(base + m->size, 0, (size_t)(size - m->size));
  } else if (m->base) {
    memcpy(base, m->base, m->size);
    free(m->base);
  }
  m->base = base;
#endif
  memset(pages + m->size / ZX_MEMORY_PAGE, 0,
         (size_t)((size - m->size) / ZX_MEMORY_PAGE));
  m->size = (uint32_t)size;
  if (!m->top) {
    m->top = ZX_MEMORY_RESERVED;
  }
  return 1;
}

static inline uint32_t zx_memory_class(uint32_t bytes) {
  uint32_t c = 4;
  while (c < 31 && (UINT32_C(1) << c) < bytes) {
    c++;
  }
  return c;
}

static inline uint32_t zx_memory_word(const ZxMemory *m, uint32_t address) {
  uint32_t word;
  zx_memory_check(m, address, sizeof word);
  memcpy(&word, m->base + address, sizeof word);
  return word;
}

static inline void zx_memory_set_word(ZxMemory *m, uint32_t address, uint32_t word) {
  zx_memory_check(m, address, sizeof word);
  memcpy(m->base + address, &word, sizeof word);
}

static inline uint32_t zx_memory_alloc(ZxMemory *m, uint32_t bytes) {
  uint32_t c = zx_memory_class(bytes ? bytes : 1);
  if (bytes > UINT32_C(1) << 31) {
    return 0;
  }
  if (!m->size && !zx_memory_grow(m, 65536)) {
    return 0;
  }
  uint32_t address = m->bins[c];
  if (address) {
    m->bins[c] = zx_memory_word(m, address - 4);
  } else {
    uint64_t end = (uint64_t)m->top + 8 + (UINT64_C(1) << c);
    if (end > m->size && !zx_memory_grow(m, end)) {
      return 0;
    }
    address = m->top + 8;
    m->top = (uint32_t)end;
  }
  zx_memory_set_word(m, address - 8, c);
  /* The live byte length becomes the next free address on release. */
  zx_memory_set_word(m, address - 4, bytes);
  return address;
}

static inline uint32_t zx_memory_capacity(const ZxMemory *m, uint32_t address) {
  return UINT32_C(1) << (zx_memory_word(m, address - 8) & 31);
}

static void zx_memory_drop_refs(ZxMemory *m, uint32_t first, uint32_t end);

static inline void zx_memory_free(ZxMemory *m, uint32_t address) {
  if (!address) {
    return;
  }
  uint32_t c = zx_memory_word(m, address - 8) & 31;
  zx_memory_check(m, address, UINT64_C(1) << c);
  zx_memory_drop_refs(m, address, address + (UINT32_C(1) << c));
  zx_memory_set_word(m, address - 4, m->bins[c]);
  m->bins[c] = address;
}

static void zx_memory_copy(ZxMemory *m, uint32_t to, uint32_t from, uint32_t bytes);

static inline uint32_t zx_memory_resize(ZxMemory *m, uint32_t address, uint32_t bytes) {
  if (!address) {
    return zx_memory_alloc(m, bytes);
  }
  uint32_t capacity = zx_memory_capacity(m, address);
  if (bytes <= capacity) {
    zx_memory_set_word(m, address - 4, bytes);
    return address;
  }
  uint32_t next = zx_memory_alloc(m, bytes);
  if (next) {
    zx_memory_copy(m, next, address, capacity);
    zx_memory_free(m, address);
  }
  return next;
}

static inline uint32_t zx_memory_zeroed(ZxMemory *m, uint32_t count, uint32_t size) {
  uint64_t bytes = (uint64_t)count * size;
  if (bytes > UINT32_C(1) << 31) {
    return 0;
  }
  uint32_t address = zx_memory_alloc(m, (uint32_t)bytes);
  if (address && bytes) {
    zx_memory_check(m, address, bytes);
    memset(m->base + address, 0, (size_t)bytes);
  }
  return address;
}

/* Shadow stack frames for addressable locals, temporaries and variadic
   arguments. Frames are released in order by the function that took them.
   Each fiber runs on its own shadow stack, swapped with its execution. */
static inline uint32_t zx_memory_stack_enter(ZxMemory *m, uint32_t bytes) {
  if (!m->stack_limit) {
    uint32_t size = m->stack_bytes ? m->stack_bytes : ZX_MEMORY_STACK;
    m->stack_limit = zx_memory_alloc(m, size);
    if (!m->stack_limit) {
      zx_error("out of memory");
    }
    m->stack = m->stack_limit + size;
  }
  uint32_t frame = (bytes + 15) & ~UINT32_C(15);
  if (m->stack < m->stack_limit || frame > m->stack - m->stack_limit) {
    zx_memory_stack_error(m);
  }
  m->stack -= frame;
  zx_memory_check(m, m->stack, bytes);
  memset(m->base + m->stack, 0, bytes);
  return m->stack;
}

static inline void zx_memory_stack_leave(ZxMemory *m, uint32_t bytes) {
  m->stack += (bytes + 15) & ~UINT32_C(15);
}

/* After an abrupt exit, return to a saved stack pointer. Zero was saved
   before the stack existed and means its top. */
static inline void zx_memory_stack_restore(ZxMemory *m, uint32_t saved) {
  uint32_t size = m->stack_bytes ? m->stack_bytes : ZX_MEMORY_STACK;
  m->stack = saved || !m->stack_limit ? saved : m->stack_limit + size;
}

/* ---------- dynamic values stored in C memory ---------- */

static inline uint32_t zx_memory_slot(const ZxMemory *m, uint32_t address) {
  uint32_t mask = m->ref_capacity - 1, at = (address * UINT32_C(2654435761)) & mask;
  while (m->refs[at].address && m->refs[at].address != address) {
    at = (at + 1) & mask;
  }
  return at;
}

static inline void zx_memory_put(ZxMemory *m, uint32_t address, ZxValue value) {
  if (2 * (m->ref_count + 1) > m->ref_capacity) {
    ZxMemoryRef *old = m->refs;
    uint32_t capacity = m->ref_capacity;
    m->ref_capacity = capacity ? capacity * 2 : 64;
    m->refs = calloc(m->ref_capacity, sizeof *m->refs);
    if (!m->refs) {
      zx_error("out of memory");
    }
    for (uint32_t i = 0; i < capacity; i++) {
      if (old[i].address) {
        m->refs[zx_memory_slot(m, old[i].address)] = old[i];
      }
    }
    free(old);
  }
  uint32_t at = zx_memory_slot(m, address);
  if (!m->refs[at].address) {
    m->ref_count++;
  }
  m->refs[at] = (ZxMemoryRef){address, value};
  m->ref_pages[address / ZX_MEMORY_PAGE] = 1;
}

static inline void zx_memory_store_value(ZxMemory *m, uint32_t address, ZxValue value) {
  zx_memory_check(m, address, 4);
  zx_memory_put(m, address, value);
  zx_memory_set_word(m, address, zx_memory_marker(address));
}

/* Memory never given a dynamic value reads as the Number 0, the C null. */
static inline ZxValue zx_memory_load_value(const ZxMemory *m, uint32_t address) {
  ZxValue zero = {ZX_NUMBER, .number = 0};
  if (zx_memory_word(m, address) != zx_memory_marker(address) || !m->ref_count) {
    return zero;
  }
  const ZxMemoryRef *ref = &m->refs[zx_memory_slot(m, address)];
  return ref->address ? ref->value : zero;
}

static int zx_memory_has_refs(const ZxMemory *m, uint32_t first, uint32_t end) {
  if (!m->ref_count || first >= end) {
    return 0;
  }
  for (uint32_t page = first / ZX_MEMORY_PAGE; page <= (end - 1) / ZX_MEMORY_PAGE;
       page++) {
    if (m->ref_pages[page]) {
      return 1;
    }
  }
  return 0;
}

/* A reference can only exist where its marker survived in the block itself,
   so small ranges scan the block exactly, one byte at a time: markers live
   at arbitrary byte addresses and a word-grained scan misses unaligned
   references. Check the page flags first, since most small C buffers never
   share a page with a dynamic value. */
static int zx_memory_range_has_refs(const ZxMemory *m, uint32_t first, uint32_t end) {
  if (!zx_memory_has_refs(m, first, end)) {
    return 0;
  }
  if (end - first > ZX_MEMORY_PAGE) {
    return 1;
  }
  /* Words straddling the end of linear memory cannot hold markers: storing
     one would already have written past the array. */
  uint32_t stop = m->size - 3 < end ? m->size - 3 : end;
  for (uint32_t at = first; at < stop; at++) {
    if (zx_memory_word(m, at) == zx_memory_marker(at)) {
      return 1;
    }
  }
  return 0;
}

/* Remove one entry and close its probe chain by pulling later chain members
   back (Knuth's Algorithm R). No tombstones are left, lookups still stop at
   the first empty slot, and chains that wrap past the end of the table stay
   correct. Dropping references then costs the freed block, not the table. */
static void zx_memory_erase(ZxMemory *m, uint32_t address) {
  uint32_t mask = m->ref_capacity - 1;
  uint32_t i = zx_memory_slot(m, address);
  if (m->refs[i].address != address) {
    return;
  }
  m->ref_count--;
  for (;;) {
    m->refs[i] = (ZxMemoryRef){0, {ZX_NUMBER, .number = 0}};
    uint32_t j = i;
    for (;;) {
      j = (j + 1) & mask;
      if (!m->refs[j].address) {
        return;
      }
      uint32_t home = (m->refs[j].address * UINT32_C(2654435761)) & mask;
      int between = i < j ? (home > i && home <= j) : (home > i || home <= j);
      if (between) {
        continue;
      }
      m->refs[i] = m->refs[j];
      i = j;
      break;
    }
  }
}

/* Rebuild the table without the entries in [first, end), or without stale
   entries when first equals end. Small ranges no longer come through here:
   they erase locally. Large ranges and the collector, which walks every
   entry anyway, still do. */
static void zx_memory_rebuild(ZxMemory *m, uint32_t first, uint32_t end,
                              void (*mark)(ZxValue)) {
  ZxMemoryRef *old = m->refs;
  uint32_t capacity = m->ref_capacity;
  m->refs = calloc(capacity ? capacity : 1, sizeof *m->refs);
  if (!m->refs) {
    zx_error("out of memory");
  }
  m->ref_count = 0;
  if (first == end) {
    memset(m->ref_pages, 0, m->size / ZX_MEMORY_PAGE);
  }
  for (uint32_t i = 0; i < capacity; i++) {
    uint32_t address = old[i].address;
    if (!address || (address >= first && address < end) ||
        (first == end && zx_memory_word(m, address) != zx_memory_marker(address))) {
      continue;
    }
    m->refs[zx_memory_slot(m, address)] = old[i];
    m->ref_count++;
    m->ref_pages[address / ZX_MEMORY_PAGE] = 1;
    if (mark) {
      mark(old[i].value);
    }
  }
  free(old);
}

static void zx_memory_drop_refs(ZxMemory *m, uint32_t first, uint32_t end) {
  if (!zx_memory_has_refs(m, first, end)) {
    return;
  }
  if (end - first > ZX_MEMORY_PAGE) {
    zx_memory_rebuild(m, first, end, NULL);
    return;
  }
  /* Small blocks carry their own proof: a reference survives only where its
     marker survived, so scan the freed bytes and delete each hit locally.
     The collector still handles stale entries wholesale. */
  uint32_t stop = m->size - 3 < end ? m->size - 3 : end;
  for (uint32_t at = first; at < stop; at++) {
    if (zx_memory_word(m, at) == zx_memory_marker(at)) {
      zx_memory_erase(m, at);
    }
  }
}

static inline void zx_memory_mark(ZxMemory *m, void (*mark)(ZxValue)) {
  if (m->ref_count) {
    zx_memory_rebuild(m, 0, 0, mark);
  }
}

/* Collect references before moving any bytes, including overlapping ranges. */
static __attribute__((noinline)) void
zx_memory_copy_refs(ZxMemory *m, uint32_t to, uint32_t from, uint32_t bytes) {
  uint32_t count = 0;
  /* At most one collected reference per source byte, and at most one per
     table entry; the small path never walks the whole table. */
  size_t bound = bytes <= ZX_MEMORY_PAGE ? bytes : m->ref_count;
  ZxMemoryRef *moved = malloc(bound * sizeof *moved);
  if (!moved) {
    zx_error("out of memory");
  }
  if (bytes <= ZX_MEMORY_PAGE) {
    /* The block lists its own references: collect them from the surviving
       markers instead of walking the whole table on every small copy. */
    uint32_t stop = m->size - 3 < from + bytes ? m->size - 3 : from + bytes;
    for (uint32_t at = from; at < stop; at++) {
      if (zx_memory_word(m, at) == zx_memory_marker(at)) {
        const ZxMemoryRef *ref = &m->refs[zx_memory_slot(m, at)];
        if (ref->address == at) {
          moved[count++] = (ZxMemoryRef){to + (at - from), ref->value};
        }
      }
    }
  } else {
    for (uint32_t i = 0; i < m->ref_capacity; i++) {
      uint32_t address = m->refs[i].address;
      if (address >= from && address < from + bytes &&
          zx_memory_word(m, address) == zx_memory_marker(address)) {
        moved[count++] = (ZxMemoryRef){to + (address - from), m->refs[i].value};
      }
    }
  }
  memmove(m->base + to, m->base + from, bytes);
  for (uint32_t i = 0; i < count; i++) {
    zx_memory_store_value(m, moved[i].address, moved[i].value);
  }
  free(moved);
}

/* Most copies only need the range checks and the byte move. Keep the
   temporary reference table and its cleanup off that path. */
static void zx_memory_copy(ZxMemory *m, uint32_t to, uint32_t from, uint32_t bytes) {
  if (!bytes) {
    return;
  }
  zx_memory_check(m, from, bytes);
  zx_memory_check(m, to, bytes);
  if (!zx_memory_range_has_refs(m, from, from + bytes)) {
    memmove(m->base + to, m->base + from, bytes);
    return;
  }
  zx_memory_copy_refs(m, to, from, bytes);
}

/* The bytes before the first zero byte at ADDRESS, which the array must hold. */
static inline uint32_t zx_memory_length(ZxMemory *m, uint32_t address) {
  zx_memory_check(m, address, 1);
  const unsigned char *text = m->base + address;
  const unsigned char *end = memchr(text, 0, m->size - address);
  if (!end) {
    zx_memory_trap(m);
  }
  return (uint32_t)(end - text);
}

/* The operations on addresses and sizes alone, shared with native code. */
static inline uint32_t zx_memory_operation(ZxMemory *m, uint32_t op, uint32_t a,
                                           uint32_t b, uint32_t c) {
  switch (op) {
  case ZX_MEMORY_ALLOC:
    return zx_memory_alloc(m, a);
  case ZX_MEMORY_FREE:
    zx_memory_free(m, a);
    return 0;
  case ZX_MEMORY_RESIZE:
    return zx_memory_resize(m, a, b);
  case ZX_MEMORY_COPY:
    zx_memory_copy(m, a, b, c);
    return 0;
  case ZX_MEMORY_FILL:
    if (c) {
      zx_memory_check(m, a, c);
      memset(m->base + a, (int)(b & 255), c);
    }
    return 0;
  case ZX_MEMORY_COMPARE: {
    if (!c) {
      return 0;
    }
    zx_memory_check(m, a, c);
    zx_memory_check(m, b, c);
    int order = memcmp(m->base + a, m->base + b, c);
    return (uint32_t)(order < 0 ? -1 : order > 0);
  }
  case ZX_MEMORY_ZEROED:
    return zx_memory_zeroed(m, a, b);
  case ZX_MEMORY_ENTER:
    return zx_memory_stack_enter(m, a);
  case ZX_MEMORY_LEAVE:
    zx_memory_stack_leave(m, a);
    return 0;
  case ZX_MEMORY_TRIM:
#ifdef ZX_MEMORY_GUARDED
    return zx_memory_trim(m, a);
#else
    /* The backing allocation cannot be decommitted in parts. */
    return 0;
#endif
  case ZX_MEMORY_LENGTH:
    return zx_memory_length(m, a);
  default:
    zx_error("invalid memory operation");
  }
}

static inline void zx_memory_dispose(ZxMemory *m) {
#ifdef ZX_MEMORY_GUARDED
  zx_memory_release(m);
#else
  free(m->base);
#endif
  free(m->ref_pages);
  free(m->refs);
  memset(m, 0, sizeof *m);
}

#endif
