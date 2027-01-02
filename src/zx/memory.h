#ifndef ZIRAN_ZX_MEMORY_H
#define ZIRAN_ZX_MEMORY_H

#include "ops01.h"
#include "runtime.h"
#include "sha256.h"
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
  ZX_MEMORY_GRAIN_BITS = 6,
  ZX_MEMORY_GRAIN = 1 << ZX_MEMORY_GRAIN_BITS, /* What a ref_grains flag stands for. */
  ZX_MEMORY_EMPTY = 1 << 20,     /* Zeroed blocks from here on take fresh pages. */
  ZX_MEMORY_RETURNED = 16 << 20, /* Free blocks from here on leave the host. */
  ZX_MEMORY_STACK = 1u << 20,
  /* Room kept below the limit for the frame of a compiled function that calls nothing.
   */
  ZX_MEMORY_RED = 1024,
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

/* Linux can also discard whole pages inside a movable allocation. */
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
#define ZX_MEMORY_DISCARD 1
/* Gives the pages of a block back to the host and clears the block. 0 when this host
   cannot; the block is then unchanged. */
int zx_memory_discard(ZxMemory *, uint32_t address, uint32_t bytes);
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

/* A large zero-filled range need only occupy the pages the program uses.
   During growth the backing allocation already covers the new range. */
static inline void zx_memory_clear_range(ZxMemory *m, uint32_t start, uint32_t bytes) {
#ifdef ZX_MEMORY_DISCARD
  if (bytes >= ZX_MEMORY_EMPTY && zx_memory_discard(m, start, bytes)) {
    return;
  }
#endif
  memset(m->base + start, 0, bytes);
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
  /* A large reservation with no live references needs an empty bitmap.
     Let the host provide zero pages as they are touched. */
  size_t count = (size_t)(size / ZX_MEMORY_GRAIN);
  int empty = !m->ref_count && m->size <= size / 4;
  unsigned char *grains = empty ? calloc(count, 1) : realloc(m->ref_grains, count);
  if (!grains) {
    return 0;
  }
  if (empty) {
    free(m->ref_grains);
  }
  m->ref_grains = grains;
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
  if (fresh && m->base) {
    memcpy(base, m->base, m->size);
    free(m->base);
  }
  m->base = base;
  if (!fresh) {
    zx_memory_clear_range(m, m->size, (uint32_t)(size - m->size));
  }
#endif
  if (!empty) {
    memset(grains + m->size / ZX_MEMORY_GRAIN, 0, count - m->size / ZX_MEMORY_GRAIN);
  }
  m->size = (uint32_t)size;
  if (!m->top) {
    m->top = ZX_MEMORY_RESERVED;
  }
  return 1;
}

static inline uint32_t zx_memory_class(uint32_t bytes) {
#if defined(__GNUC__) && !defined(__ZIRAN__)
  if (bytes <= 16) {
    return 4;
  }
  return bytes > (UINT32_C(1) << 31) ? 31 : 32u - (unsigned)__builtin_clz(bytes - 1);
#else
  uint32_t c = 4;
  while (c < 31 && (UINT32_C(1) << c) < bytes) {
    c++;
  }
  return c;
#endif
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
    /* Keep the eight-byte header immediately before the aligned payload. */
    uint64_t payload = ((uint64_t)m->top + 8 + 15) & ~UINT64_C(15);
    uint64_t end = payload + (UINT64_C(1) << c);
    if (end > m->size && !zx_memory_grow(m, end)) {
      return 0;
    }
    address = (uint32_t)payload;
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
#ifdef ZX_MEMORY_DISCARD
  if (c < 32 && UINT32_C(1) << c >= ZX_MEMORY_RETURNED) {
    zx_memory_discard(m, address, UINT32_C(1) << c);
  }
#endif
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
  /* A block that no free list held has never been used and still reads as zero. */
  int used = m->bins[zx_memory_class(bytes ? (uint32_t)bytes : 1)] != 0;
  uint32_t address = zx_memory_alloc(m, (uint32_t)bytes);
  if (address && used) {
    zx_memory_check(m, address, bytes);
    zx_memory_clear_range(m, address, (uint32_t)bytes);
  }
  return address;
}

/* Shadow stack frames for addressable locals, temporaries and variadic
   arguments. Frames are released in order by the function that took them.
   Each fiber runs on its own shadow stack, swapped with its execution. */
static inline void zx_memory_stack_start(ZxMemory *m) {
  if (m->stack_limit) {
    return;
  }
  uint32_t size = m->stack_bytes ? m->stack_bytes : ZX_MEMORY_STACK;
  uint32_t block = zx_memory_alloc(m, size);
  if (!block) {
    zx_error("out of memory");
  }
  m->stack_limit = block + ZX_MEMORY_RED;
  m->stack = block + size;
}

static inline void zx_memory_stack_free(ZxMemory *m, uint32_t limit) {
  zx_memory_free(m, limit - ZX_MEMORY_RED);
}

static inline uint32_t zx_memory_stack_enter(ZxMemory *m, uint32_t bytes) {
  zx_memory_stack_start(m);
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
  m->stack = saved || !m->stack_limit ? saved : m->stack_limit - ZX_MEMORY_RED + size;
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
  m->ref_grains[address / ZX_MEMORY_GRAIN] = 1;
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

/* The first address from FIRST up to END with a surviving marker, or END. A reference
   can only exist there. Markers live at any byte address, so a flagged grain is read
   one byte at a time. One that turns out to hold none loses its flag: a stack frame
   once used for a value costs a later copy nothing. */
static uint32_t zx_memory_next_ref(ZxMemory *m, uint32_t first, uint32_t end) {
  if (!m->ref_count) {
    return end;
  }
  while (first < end) {
    uint32_t grain = first / ZX_MEMORY_GRAIN, start = grain * ZX_MEMORY_GRAIN;
    uint32_t next = start + ZX_MEMORY_GRAIN, stop = next < end ? next : end;
    if (m->ref_grains[grain]) {
      /* A word that straddles the end of the array cannot hold a marker. */
      uint32_t last = m->size - 3 < next ? m->size - 3 : next, at = first;
      while (at < last && zx_memory_word(m, at) != zx_memory_marker(at)) {
        at++;
      }
      if (at < stop) {
        return at;
      }
      if (at >= last) {
        for (at = start; at < first && zx_memory_word(m, at) != zx_memory_marker(at);
             at++) {
        }
        m->ref_grains[grain] = at < first;
      }
    }
    first = stop;
  }
  return end;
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

/* Rebuild the table without stale entries and mark the values of the others. */
static inline void zx_memory_mark(ZxMemory *m, void (*mark)(ZxValue)) {
  if (!m->ref_count) {
    return;
  }
  ZxMemoryRef *old = m->refs;
  uint32_t capacity = m->ref_capacity;
  m->refs = calloc(capacity, sizeof *m->refs);
  if (!m->refs) {
    zx_error("out of memory");
  }
  m->ref_count = 0;
  /* Clear the flags of the old entries only. All flags together are 1/64 of the memory,
     far more than the entries of a large program with few dynamic values. A flag
     another entry left behind costs one scan of its grain. */
  for (uint32_t i = 0; i < capacity; i++) {
    if (old[i].address) {
      m->ref_grains[old[i].address / ZX_MEMORY_GRAIN] = 0;
    }
  }
  for (uint32_t i = 0; i < capacity; i++) {
    uint32_t address = old[i].address;
    if (!address || zx_memory_word(m, address) != zx_memory_marker(address)) {
      continue;
    }
    m->refs[zx_memory_slot(m, address)] = old[i];
    m->ref_count++;
    m->ref_grains[address / ZX_MEMORY_GRAIN] = 1;
    mark(old[i].value);
  }
  free(old);
}

/* A reference survives only where its marker did, so the freed bytes list their own.
   The collector drops the stale ones. */
static void zx_memory_drop_refs(ZxMemory *m, uint32_t first, uint32_t end) {
  for (uint32_t at = first; (at = zx_memory_next_ref(m, at, end)) < end; at++) {
    zx_memory_erase(m, at);
  }
}

/* Collect references before moving any bytes, including overlapping ranges. */
static __attribute__((noinline)) void
zx_memory_copy_refs(ZxMemory *m, uint32_t to, uint32_t from, uint32_t bytes) {
  uint32_t count = 0, end = from + bytes;
  /* At most one reference per source byte, and at most one per table entry. */
  size_t bound = bytes < m->ref_count ? bytes : m->ref_count;
  ZxMemoryRef *moved = malloc(bound * sizeof *moved);
  if (!moved) {
    zx_error("out of memory");
  }
  for (uint32_t at = from; (at = zx_memory_next_ref(m, at, end)) < end; at++) {
    const ZxMemoryRef *ref = &m->refs[zx_memory_slot(m, at)];
    if (ref->address == at) {
      moved[count++] = (ZxMemoryRef){to + (at - from), ref->value};
    }
  }
  memmove(m->base + to, m->base + from, bytes);
  for (uint32_t i = 0; i < count; i++) {
    zx_memory_store_value(m, moved[i].address, moved[i].value);
  }
  free(moved);
}

/* Moves 1 to ZX_MEMORY_GRAIN bytes without a call. All loads come before the first
   store, so the ranges may overlap. */
static inline void zx_memory_move_few(unsigned char *to, const unsigned char *from,
                                      uint32_t bytes) {
  typedef struct {
    uint64_t low, high;
  } Pair;

  if (bytes >= 16) {
    Pair first, second, third, last;
    uint32_t middle = bytes > 32 ? 16 : 0, later = bytes > 32 ? bytes - 32 : 0;
    memcpy(&first, from, 16);
    memcpy(&second, from + middle, 16);
    memcpy(&third, from + later, 16);
    memcpy(&last, from + bytes - 16, 16);
    memcpy(to, &first, 16);
    memcpy(to + middle, &second, 16);
    memcpy(to + later, &third, 16);
    memcpy(to + bytes - 16, &last, 16);
  } else if (bytes >= 8) {
    uint64_t first, last;
    memcpy(&first, from, 8);
    memcpy(&last, from + bytes - 8, 8);
    memcpy(to, &first, 8);
    memcpy(to + bytes - 8, &last, 8);
  } else if (bytes >= 4) {
    uint32_t first, last;
    memcpy(&first, from, 4);
    memcpy(&last, from + bytes - 4, 4);
    memcpy(to, &first, 4);
    memcpy(to + bytes - 4, &last, 4);
  } else {
    unsigned char first = from[0], middle = from[bytes / 2], last = from[bytes - 1];
    to[0] = first;
    to[bytes / 2] = middle;
    to[bytes - 1] = last;
  }
}

static inline void zx_memory_fill(ZxMemory *m, uint32_t to, uint32_t byte,
                                  uint32_t bytes) {
  if (!bytes) {
    return;
  }
  zx_memory_check(m, to, bytes);
  unsigned char *at = m->base + to;
  if (bytes < 8 || bytes > ZX_MEMORY_GRAIN) {
    memset(at, (int)(byte & 255), bytes);
    return;
  }
  uint64_t word = (byte & 255) * UINT64_C(0x0101010101010101);
  for (uint32_t i = 0; i + 8 < bytes; i += 8) {
    memcpy(at + i, &word, 8);
  }
  memcpy(at + bytes - 8, &word, 8);
}

static inline uint32_t zx_memory_compare(ZxMemory *m, uint32_t a, uint32_t b,
                                         uint32_t bytes) {
  if (!bytes) {
    return 0;
  }
  zx_memory_check(m, a, bytes);
  zx_memory_check(m, b, bytes);
  const unsigned char *x = m->base + a, *y = m->base + b;
  if (bytes >= 8 && bytes <= 16) {
    uint64_t first[2], last[2];
    memcpy(&first[0], x, 8);
    memcpy(&first[1], y, 8);
    memcpy(&last[0], x + bytes - 8, 8);
    memcpy(&last[1], y + bytes - 8, 8);
    if (first[0] == first[1] && last[0] == last[1]) {
      return 0;
    }
  }
  int order = memcmp(x, y, bytes);
  return (uint32_t)(order < 0 ? -1 : order > 0);
}

/* Most copies only need the range checks and the byte move. Keep the
   temporary reference table and its cleanup off that path. */
static void zx_memory_copy(ZxMemory *m, uint32_t to, uint32_t from, uint32_t bytes) {
  if (!bytes) {
    return;
  }
  zx_memory_check(m, from, bytes);
  zx_memory_check(m, to, bytes);
  if (bytes <= ZX_MEMORY_GRAIN &&
      !(m->ref_grains[from / ZX_MEMORY_GRAIN] |
        m->ref_grains[(from + bytes - 1) / ZX_MEMORY_GRAIN])) {
    zx_memory_move_few(m->base + to, m->base + from, bytes);
    return;
  }
  if (zx_memory_next_ref(m, from, from + bytes) == from + bytes) {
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

/* Whether OP works on addresses and sizes alone and leaves the shadow stack as it is.
 */
static inline int zx_memory_plain(uint32_t op) {
  return op <= ZX_MEMORY_ZEROED || op == ZX_MEMORY_LENGTH || op == ZX_MEMORY_TRIM ||
         op == ZX_MEMORY_SHA256 || (op >= ZX_MEMORY_ROOTS && op <= ZX_MEMORY_YIELD);
}

/* The words in a range of addresses that the program holds in registers, on stacks and
   in module slots; see roots.h. */
#if defined(ZX_RESUMABLE) || defined(ZX_PORTABLE) || defined(_WIN32) ||                \
    defined(__wasm__) ||                                                               \
    !(defined(__x86_64__) || defined(__aarch64__) || defined(__arm__) ||               \
      defined(__i386__))
/* This host does not tell where the stacks of its compiled code are. */
#define ZX_ROOTS_UNKNOWN

static inline uint32_t zx_memory_roots(ZxMemory *m, uint32_t bounds, uint32_t to,
                                       uint32_t capacity) {
  (void)m;
  (void)bounds;
  (void)to;
  (void)capacity;
  return UINT32_MAX;
}
#else
uint32_t zx_memory_roots(ZxMemory *, uint32_t bounds, uint32_t to, uint32_t capacity);
#endif

/* Fibers by number; see fiber.c. */
#if defined(ZX_RESUMABLE) || defined(ZX_PORTABLE) || defined(__wasm__)
/* A fiber of this host waits by leaving the C functions below, which only calls can do.
 */
static inline uint32_t zx_memory_fiber(ZxMemory *m) {
  (void)m;
  return 0;
}

static inline uint32_t zx_memory_resume(ZxMemory *m, uint32_t number) {
  (void)m;
  zx_error("no fiber has the number %u", number);
}

static inline void zx_memory_yield(ZxMemory *m) {
  (void)m;
  zx_error("yield is only available inside a fiber");
}
#else
#define ZX_NUMBERED_FIBERS
uint32_t zx_memory_fiber(ZxMemory *);
uint32_t zx_memory_resume(ZxMemory *, uint32_t number);
void zx_memory_yield(ZxMemory *);
#endif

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
    zx_memory_fill(m, a, b, c);
    return 0;
  case ZX_MEMORY_COMPARE:
    return zx_memory_compare(m, a, b, c);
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
  case ZX_MEMORY_SHA256:
    if (c) {
      zx_memory_check(m, a, 32);
      zx_memory_check(m, b, (uint64_t)c * 64);
      zx_sha256_blocks(m->base + a, m->base + b, c);
    }
    return 0;
  case ZX_MEMORY_ROOTS:
    return zx_memory_roots(m, a, b, c);
  case ZX_MEMORY_FIBER:
    return zx_memory_fiber(m);
  case ZX_MEMORY_RESUME:
    return zx_memory_resume(m, a);
  case ZX_MEMORY_YIELD:
    zx_memory_yield(m);
    return 0;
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
  free(m->ref_grains);
  free(m->globals);
  free(m->refs);
  memset(m, 0, sizeof *m);
}

#endif
