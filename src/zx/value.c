#include "runtime.h"
#include "closure.h"
#ifdef ZIRAN_POSIX_RUNNER
#include "execution_profile.h"
#include "trace_compiler.h"
#ifdef ZX_TRACE_LLVM
_Thread_local ZxLoopCompiler *zx_loop_compiler;
#endif
_Thread_local ZxExecutionProfile *zx_execution_profile;
_Thread_local ZxHeapProfile *zx_heap_profile;
#endif
#include "heap.h"
#include "i32.h"
#include "../../modules/math/scalar.h"
#include "memory.h"
#include "small_heap.h"
#include "json.h"
#include "guarded.h"
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__GLIBC__) && defined(__USE_MISC)
#if __GLIBC_PREREQ(2, 32)
#include <sys/single_threaded.h>
#define ZX_SINGLE_THREADED_STDIO
#endif
#endif

void (*zx_before_exit)(int status);

_Noreturn void zx_exit(int status) {
  void (*before)(int) = zx_before_exit;
  zx_before_exit = NULL;
  if (before) {
    before(status);
  }
  exit(status);
}

_Noreturn void zx_error(const char *fmt, ...) {
  char message[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(message, sizeof message, fmt, ap);
  va_end(ap);
  zx_raise_message(message);
  zx_report_error(message);
  zx_exit(1);
}

#ifdef ZX_PARTS
/* The tool puts this call in place of the code it cuts out. No program catches it. */
__attribute__((export_name("zx_part_missing"))) _Noreturn void
zx_part_missing(unsigned part) {
  char message[64];
  snprintf(message, sizeof message, "this engine was made without part %x", part);
  zx_report_error(message);
  zx_exit(1);
}
#endif

static void *allocate(size_t n) {
  void *p = calloc(n ? n : 1, 1);
  if (!p) {
    zx_error("out of memory");
  }
  return p;
}

static bool fixed_items(int type) {
  return type == ZX_FUNCTION || type == ZX_CELL || type == ZX_USERDATA;
}

/* A record stores its keys in a second span of the same allocation. */
static size_t item_width(int type) {
  return type == ZX_OBJECT ? 2 * sizeof(ZxValue) : sizeof(ZxValue);
}

static ZxValue allocate_heap(ZxRuntime *r, int type, size_t n, bool fill_string) {
  const bool string = type == ZX_STRING;
  /* Small literals (including JSX elements and their props) normally never
     grow. Keep up to eight value slots next to their header until they do. */
  const bool fixed = fixed_items(type) || (type == ZX_ARRAY && n <= 8) ||
                     (type == ZX_OBJECT && n && n <= 4);
  size_t header = type == ZX_FUNCTION ? sizeof(ZxClosureHeap)
                  : fixed             ? sizeof(FixedHeap)
                                      : sizeof(ZxHeap);
  size_t width = string ? sizeof(uint16_t) : item_width(type);
  if (n > (SIZE_MAX - header) / width - string) {
    zx_error("heap allocation size overflow");
  }
  size_t bytes = (n + string) * width;
  ZxHeap *h;
  if (string && fill_string) {
    /* The caller writes every unit. Avoid clearing the whole buffer first. */
    if (r->spare_string && r->spare_string->capacity == n) {
      h = r->spare_string;
      r->spare_string = NULL;
      memset(h, 0, header);
      h->next = r->heap;
      r->heap = h;
      r->heap_count++;
      r->allocation_bytes += header + bytes;
    } else {
      h = zx_heap_block(r, header + bytes, header);
    }
    ((uint16_t *)(h + 1))[n] = 0;
  } else {
    size_t size = header + (string || fixed ? bytes : 0);
    h = zx_heap_block(r, size, size);
  }
  h->type = type;
  h->length = h->capacity = n;
  if (string) {
    h->text = (uint16_t *)(h + 1);
  } else if (fixed) {
    h->items =
        type == ZX_FUNCTION ? ((ZxClosureHeap *)h)->items : ((FixedHeap *)h)->items;
  } else if (bytes) {
    zx_heap_owns(h);
    h->items = allocate(bytes);
    r->allocation_bytes += bytes;
  }
  if (type == ZX_OBJECT && n) {
    h->keys = h->items + n;
  }
  return (ZxValue){type, .heap = h};
}

static ZxValue heap(ZxRuntime *r, int type, size_t n) {
  return allocate_heap(r, type, n, false);
}

/* A bounded, weak index of large immutable byte strings. A sample selects
 * a candidate only. Check every byte before sharing an existing allocation.
 * Keep recent byte imports separate from survivors so short-lived values
 * never displace long-lived strings. Collection clears both weak pointers
 * before sweeping and indexes the survivors again. */
static bool intern_length(size_t n) {
  return n >= 4096 && n <= 4 * 1024 * 1024;
}

/* Hash the same positions in raw bytes, contiguous units or a pair of spans. */
static unsigned byte_slot(const char *bytes, const uint16_t *text, size_t first,
                          const uint16_t *tail, size_t second) {
  size_t length = first + second;
  uint32_t hash = (uint32_t)length;
  for (size_t i = 0; i < 8; i++) {
    size_t at = (length - 1) * i / 7;
    unsigned c = bytes        ? (unsigned char)bytes[at]
                 : at < first ? text[at]
                              : tail[at - first];
    hash = (hash ^ c) * 16777619u;
  }
  return hash >> 26;
}

static int short_bytes_equal(ZxHeap *known, int builtin, const char *bytes, size_t n) {
  if (!known || known->builtin != builtin || known->length != n) {
    return 0;
  }
  for (size_t i = 0; i < n; i++) {
    if (known->text[i] != (unsigned char)bytes[i]) {
      return 0;
    }
  }
  return 1;
}

/* A byte string holding exactly these bytes. Short and common lengths are
   interned, so equal byte strings usually share storage. */
ZxValue zx_byte_string(ZxRuntime *r, const char *bytes, size_t length) {
  ZxHeap **slot = NULL;
  if (length <= ZX_SHORT_TEXT_LIMIT) {
    slot = zx_short_text_slot(r, bytes, NULL, length);
    ZxHeap *known = *slot;
    if (short_bytes_equal(known, ZX_HEAP_BYTES, bytes, length)) {
      return (ZxValue){ZX_STRING, .heap = known};
    }
  } else if (intern_length(length)) {
    unsigned index = byte_slot(bytes, NULL, length, NULL, 0);
    slot = &r->interned_bytes[index].recent;
    ZxHeap *known = r->interned_bytes[index].survivor;
    if (known && known->length == length) {
      ZxValue value = {ZX_STRING, .heap = known};
      const char *view = zx_byte_view(r, value);
      if (view && !memcmp(view, bytes, length)) {
        *slot = known;
        return value;
      }
    }
  }
  ZxValue value = allocate_heap(r, ZX_STRING, length, true);
  uint16_t *restrict out = value.heap->text;
  size_t i = 0;
  for (; length - i >= 16; i += 16) {
    unsigned char block[16];
    memcpy(block, bytes + i, sizeof block);
    for (size_t j = 0; j < 16; j++) {
      out[i + j] = block[j];
    }
  }
  for (; i < length; i++) {
    out[i] = (unsigned char)bytes[i];
  }
  value.heap->builtin = ZX_HEAP_BYTES;
  if (slot) {
    *slot = value.heap;
  }
  return value;
}

ZxValue zx_heap_value(ZxRuntime *r, int type, size_t n) {
  return heap(r, type, n);
}

void zx_object_clear_index(ZxHeap *object) {
  free(object->data);
  object->data = NULL;
}

static bool inline_values(const ZxHeap *h) {
  return (h->type == ZX_ARRAY || h->type == ZX_OBJECT) &&
         h->items == ((const FixedHeap *)h)->items;
}

enum { ZX_SHARED_FIELDS = 16 };

/* The list that a record shares its names with, or NULL when it has its own. Its values
 * then follow its header, and there is room for no more. */
static ZxNames *shared_names(const ZxHeap *record) {
  return !record->capacity || record->keys == record->items + record->capacity
             ? NULL
             : (ZxNames *)((char *)record->keys - offsetof(ZxNames, keys));
}

/* The shared list of these names. Unless they come from the program's text, the first
 * record with them gets none, because such names may never come again. */
static ZxNames *share_names(ZxRuntime *r, const ZxValue *keys, size_t count,
                            bool program) {
  uintptr_t hash = count;
  for (size_t i = 0; i < count; i++) {
    hash = hash * 31 + ((uintptr_t)keys[i].heap >> 4);
  }
  struct ZxNameSlot *slot =
      &r->name_slots[(hash ^ hash >> 7) %
                     (sizeof r->name_slots / sizeof *r->name_slots)];
  ZxNames *names = slot->names;
  if (slot->hash == hash && names && names->count == count) {
    size_t i = 0;
    while (i < count && keys[i].type == ZX_STRING &&
           keys[i].heap == names->keys[i].heap) {
      i++;
    }
    if (i == count) {
      return names;
    }
  }
  if (slot->hash != hash && !program) {
    *slot = (struct ZxNameSlot){hash, NULL};
    return NULL;
  }
  for (size_t i = 0; i < count; i++) {
    if (keys[i].type != ZX_STRING) {
      return NULL;
    }
  }
  names = allocate(sizeof *names + count * sizeof *keys);
  names->next = r->names;
  names->count = (uint32_t)count;
  memcpy(names->keys, keys, count * sizeof *keys);
  r->names = names;
  *slot = (struct ZxNameSlot){hash, names};
  return names;
}

/* A record that shares its names. The caller fills in its values. */
static ZxHeap *shared_record(ZxRuntime *r, int kind, ZxNames *names) {
  size_t count = names->count, size = sizeof(FixedHeap) + count * sizeof(ZxValue);
  FixedHeap *record = zx_heap_block(r, size, sizeof *record);
  ZxHeap *h = &record->header;
  h->type = ZX_OBJECT;
  h->builtin = (int16_t)kind;
  h->length = h->capacity = count;
  h->items = record->items;
  h->keys = names->keys;
  return h;
}

/* Frees the lists of names that no live record shares. */
static void sweep_names(ZxRuntime *r) {
  for (size_t i = 0; i < sizeof r->name_slots / sizeof *r->name_slots; i++) {
    ZxNames *names = r->name_slots[i].names;
    if (names && names->round != r->names_round) {
      r->name_slots[i].names = NULL;
    }
  }
  for (ZxNames **link = &r->names, *names; (names = *link);) {
    if (names->round == r->names_round) {
      link = &names->next;
    } else {
      *link = names->next;
      free(names);
    }
  }
}

/* Whether a value has memory outside its block that release_contents() frees. */
static bool owns_memory(const ZxHeap *h) {
  return h->type == ZX_STRING     ? h->byte_view != NULL
         : h->type == ZX_USERDATA ? h->userdata_class->finalize != NULL
         : h->type == ZX_OBJECT && h->data
             ? true
             : h->capacity && !fixed_items(h->type) && !inline_values(h);
}

/* Frees what a value owns outside its block. */
static void release_contents(ZxHeap *h) {
  if (h->type == ZX_STRING) {
    free(h->byte_view);
  } else if (h->type == ZX_USERDATA) {
    if (h->userdata_class->finalize && h->data) {
      h->userdata_class->finalize(h->data);
    }
  } else if (h->type == ZX_OBJECT) {
    zx_object_clear_index(h);
  }
  if (h->type != ZX_STRING && h->capacity && !fixed_items(h->type) &&
      !inline_values(h)) {
    free(h->items);
  }
}

/* Frees a value that is not in a page. */
static void release(ZxRuntime *r, ZxHeap *h) {
  release_contents(h);
  /* Retain at most one large payload between collections. Its entire
     contents are overwritten before reuse, including the string header. */
  if (r && h->type == ZX_STRING && h->capacity >= 65536 && h->capacity <= 1048576 &&
      (!r->spare_string || h->capacity > r->spare_string->capacity)) {
    zx_heap_drop(r->spare_string);
    r->spare_string = h;
    return;
  }
  zx_heap_drop(h);
}

ZxValue zx_void(void) {
  return (ZxValue){0};
}

ZxValue zx_null(void) {
  return (ZxValue){ZX_NULL, .number = 0};
}

ZxValue zx_number(double n) {
  return (ZxValue){ZX_NUMBER, .number = n};
}

ZxValue zx_number_bits(uint64_t bits) {
  return zx_literal_number(bits);
}

ZxValue zx_boolean(int n) {
  return (ZxValue){ZX_BOOLEAN, .number = !!n};
}

/* The units that fit in the largest block of a page with their header. */
enum {
  SMALL_TEXT = (ZX_SIZE_CLASSES * ZX_SLOT_STEP - sizeof(ZxHeap)) / sizeof(uint16_t) - 1
};

/* A text of up to SMALL_TEXT units, which the caller writes. */
static inline ZxValue small_text(ZxRuntime *r, size_t length) {
  ZxHeap *h = zx_heap_block(r, sizeof *h + (length + 1) * sizeof(uint16_t), sizeof *h);
  uint16_t *units = (uint16_t *)(h + 1);
  h->type = ZX_STRING;
  h->length = h->capacity = length;
  h->text = units;
  units[length] = 0;
  return (ZxValue){ZX_STRING, .heap = h};
}

/* Copies LENGTH units, mostly few, without a call for up to 16. Two pieces that may
   overlap spare a loop, whose end the processor would have to guess. */
static inline void copy_units(uint16_t *to, const uint16_t *from, size_t length) {
  if (length > 16) {
    memcpy(to, from, length * sizeof *to);
  } else if (length >= 8) {
    memcpy(to, from, 16);
    memcpy(to + length - 8, from + length - 8, 16);
  } else if (length >= 4) {
    memcpy(to, from, 8);
    memcpy(to + length - 4, from + length - 4, 8);
  } else if (length) {
    to[0] = from[0];
    to[length / 2] = from[length / 2];
    to[length - 1] = from[length - 1];
  }
}

ZxValue zx_string(ZxRuntime *r, const uint16_t *p, size_t n) {
  if (n <= SMALL_TEXT) {
    ZxValue text = small_text(r, n);
    copy_units(text.heap->text, p, n);
    return text;
  }
  ZxValue v = allocate_heap(r, ZX_STRING, n, true);
  if (n) {
    memcpy(v.heap->text, p, n * 2);
  }
  return v;
}

#if defined(__linux__) && defined(__x86_64__) && defined(__SSE2__) &&                  \
    !defined(__ANDROID__) && defined(__GNUC__)
#define ZX_LINUX_TEXT_SSE2 1
#endif
#if defined(__GNUC__) && defined(__SSE2__) && (defined(__i386__) || defined(__x86_64__))
#define ZX_TEXT_SSE2 1
#elif defined(__GNUC__) && defined(__ARM_NEON) &&                                      \
    __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define ZX_TEXT_NEON 1

/* The prefix has already been checked while counting UTF-16 units. */
static inline size_t widen_ascii_blocks(const char *s, size_t length, uint16_t *out) {
  size_t blocks = length / 16;
  if (blocks) {
#ifdef __aarch64__
    __asm__ volatile("1: ldr q0, [%0], #16\n\t"
                     "uxtl v1.8h, v0.8b\n\tuxtl2 v2.8h, v0.16b\n\t"
                     "stp q1, q2, [%1], #32\n\t"
                     "subs %2, %2, #1\n\tb.ne 1b"
                     : "+&r"(s), "+&r"(out), "+&r"(blocks)
                     :
                     : "v0", "v1", "v2", "cc", "memory");
#else
    __asm__ volatile("1: vld1.8 {d0,d1}, [%0]!\n\t"
                     "vmovl.u8 q1, d0\n\tvmovl.u8 q2, d1\n\t"
                     "vst1.16 {d2-d5}, [%1]!\n\t"
                     "subs %2, %2, #1\n\tbne 1b"
                     : "+&r"(s), "+&r"(out), "+&r"(blocks)
                     :
                     : "q0", "q1", "q2", "cc", "memory");
#endif
  }
  if (length & 8) {
#ifdef __aarch64__
    __asm__ volatile("ldr d0, [%0]\n\tuxtl v1.8h, v0.8b\n\tstr q1, [%1]"
                     :
                     : "r"(s), "r"(out)
                     : "v0", "v1", "memory");
#else
    __asm__ volatile("vld1.8 {d0}, [%0]\n\tvmovl.u8 q1, d0\n\tvst1.16 {d2,d3}, [%1]"
                     :
                     : "r"(s), "r"(out)
                     : "q0", "q1", "memory");
#endif
  }
  return length & ~(size_t)7;
}

/* A failed block must leave the output untouched for scalar Unicode encoding. */
static inline bool pack_ascii(const uint16_t *text, char *out) {
  unsigned high;
#ifdef __aarch64__
  __asm__ volatile("ldp q0, q1, [%1]\n\t"
                   "umax v2.8h, v0.8h, v1.8h\n\tumaxv h2, v2.8h\n\t"
                   "umov %w0, v2.h[0]\n\tcmp %w0, #128\n\tb.hs 1f\n\t"
                   "uzp1 v2.16b, v0.16b, v1.16b\n\tstr q2, [%2]\n1:"
                   : "=&r"(high)
                   : "r"(text), "r"(out)
                   : "v0", "v1", "v2", "cc", "memory");
#else
  __asm__ volatile("vld1.16 {d0-d3}, [%1]\n\t"
                   "vmax.u16 q2, q0, q1\n\tvmax.u16 d4, d4, d5\n\t"
                   "vpmax.u16 d4, d4, d4\n\tvpmax.u16 d4, d4, d4\n\t"
                   "vmov.u16 %0, d4[0]\n\tcmp %0, #128\n\tbhs 1f\n\t"
                   "vmovn.i16 d4, q0\n\tvmovn.i16 d5, q1\n\t"
                   "vst1.8 {d4,d5}, [%2]\n1:"
                   : "=&r"(high)
                   : "r"(text), "r"(out)
                   : "q0", "q1", "q2", "cc", "memory");
#endif
  return high < 128;
}
#endif

/* The ASCII bytes S starts with, but for up to seven, widened to P if given. */
static inline size_t widen_ascii(const char *s, size_t n, uint16_t *p) {
  size_t at = 0;
#ifdef ZX_TEXT_SSE2
  for (; n - at >= 16; at += 16) {
    unsigned mask;
    __asm__("movdqu (%1), %%xmm0\n\t"
            "pmovmskb %%xmm0, %0"
            : "=r"(mask)
            : "r"(s + at)
            : "xmm0", "memory");
    if (mask) {
      break;
    }
    if (p) {
      __asm__ volatile("movdqu (%0), %%xmm0\n\t"
                       "pxor %%xmm1, %%xmm1\n\t"
                       "movdqa %%xmm0, %%xmm2\n\t"
                       "punpcklbw %%xmm1, %%xmm0\n\t"
                       "punpckhbw %%xmm1, %%xmm2\n\t"
                       "movdqu %%xmm0, (%1)\n\t"
                       "movdqu %%xmm2, 16(%1)"
                       :
                       : "r"(s + at), "r"(p + at)
                       : "xmm0", "xmm1", "xmm2", "memory");
    }
  }
#endif
  for (uint64_t eight; n - at >= 8; at += 8) {
    memcpy(&eight, s + at, 8);
    if (eight & UINT64_C(0x8080808080808080)) {
      break;
    }
    for (size_t half = 0; p && half < 8; half += 4, eight >>= 32) {
      uint64_t four = (uint32_t)eight;
      four = (four | four << 16) & UINT64_C(0x0000ffff0000ffff);
      four = (four | four << 8) & UINT64_C(0x00ff00ff00ff00ff);
      memcpy(p + at + half, &four, 8);
    }
  }
  return at;
}

#if defined(ZX_TEXT_SSE2) && defined(__x86_64__)
/* Eight adjacent two-byte sequences, packed little-endian. Test both prefix
   patterns and exclude C0/C1 before consuming any input. Mixed and malformed
   blocks stay at their original position for exact scalar error handling. */
typedef uint16_t ZxPairs __attribute__((vector_size(16)));
#define ZX_PAIRS(x) ((ZxPairs){x, x, x, x, x, x, x, x})

static inline bool decode_pairs(const char *in, uint16_t *out) {
  ZxPairs bytes;
  memcpy(&bytes, in, sizeof bytes);
  unsigned mask;
  __asm__("movdqa %1, %%xmm0\n\tpand %2, %%xmm0\n\tpcmpeqw %3, %%xmm0\n\t"
          "movdqa %1, %%xmm1\n\tpand %4, %%xmm1\n\tpxor %%xmm2, %%xmm2\n\t"
          "pcmpeqw %%xmm2, %%xmm1\n\tpandn %%xmm0, %%xmm1\n\tpmovmskb %%xmm1, %0"
          : "=r"(mask)
          : "x"(bytes), "x"(ZX_PAIRS(0xc0e0)), "x"(ZX_PAIRS(0x80c0)),
            "x"(ZX_PAIRS(0x1e))
          : "xmm0", "xmm1", "xmm2");
  if (mask != 65535) {
    return false;
  }
  if (out) {
    ZxPairs units = ((bytes & ZX_PAIRS(31)) << 6) | ((bytes >> 8) & ZX_PAIRS(63));
    memcpy(out, &units, sizeof units);
  }
  return true;
}

static inline bool encode_pairs(const uint16_t *in, char *out) {
  ZxPairs units;
  memcpy(&units, in, sizeof units);
  unsigned mask;
  /* Unsigned saturating subtraction checks 0x80..0x7ff in every lane. */
  __asm__("movdqa %1, %%xmm0\n\tpsubw %2, %%xmm0\n\tpsubusw %3, %%xmm0\n\t"
          "pxor %%xmm1, %%xmm1\n\tpcmpeqw %%xmm1, %%xmm0\n\tpmovmskb %%xmm0, %0"
          : "=r"(mask)
          : "x"(units), "x"(ZX_PAIRS(128)), "x"(ZX_PAIRS(1919))
          : "xmm0", "xmm1");
  if (mask != 65535) {
    return false;
  }
  ZxPairs bytes = ZX_PAIRS(0x80c0) | (units >> 6) | ((units & ZX_PAIRS(63)) << 8);
  memcpy(out, &bytes, sizeof bytes);
  return true;
}

#undef ZX_PAIRS
#endif

static size_t decode_utf8(const char *s, size_t n, uint16_t *p) {
  size_t used = 0;
  for (size_t i = 0; i < n;) {
    size_t plain = widen_ascii(s + i, n - i, p ? p + used : NULL);
    used += plain;
    i += plain;
    if (i == n) {
      break;
    }
#if defined(ZX_TEXT_SSE2) && defined(__x86_64__)
    if (n - i >= 16 && ((unsigned char)s[i] & 0xe0) == 0xc0 &&
        decode_pairs(s + i, p ? p + used : NULL)) {
      do {
        i += 16;
        used += 8;
      } while (n - i >= 16 && decode_pairs(s + i, p ? p + used : NULL));
      continue;
    }
#endif
    unsigned c = (unsigned char)s[i++];
    if (c >= 0x80) {
      unsigned lead = c, count = c >= 0xc2 && c <= 0xdf   ? 1
                                 : c >= 0xe0 && c <= 0xef ? 2
                                 : c >= 0xf0 && c <= 0xf4 ? 3
                                                          : 0;
      c &= count == 1 ? 31 : count == 2 ? 15 : 7;
      unsigned j = 0;
      for (; j < count && i < n; j++) {
        unsigned b = (unsigned char)s[i];
        if (b < 0x80 || b > 0xbf ||
            (j == 0 && ((lead == 0xe0 && b < 0xa0) || (lead == 0xed && b >= 0xa0) ||
                        (lead == 0xf0 && b < 0x90) || (lead == 0xf4 && b >= 0x90)))) {
          break;
        }
        c = (c << 6) | (b & 63);
        i++;
      }
      if (!count || j != count) {
        c = 0xfffd;
      }
    }
    if (!p) {
      used += 1 + (c > 0xffff);
    } else if (c > 0xffff) {
      c -= 0x10000;
      p[used++] = 0xd800 | (c >> 10);
      p[used++] = 0xdc00 | (c & 1023);
    } else {
      p[used++] = (uint16_t)c;
    }
  }
  return used;
}

/* Only immutable results may use this weak index. Keep zx_string available
   to callers that fill or repair a new buffer after allocation. */
static ZxValue string_span(ZxRuntime *r, const uint16_t *text, size_t length) {
  if (length == 1 && *text < 128) {
    ZxHeap **letter = &r->texts.letters[*text];
    if (!*letter) {
      *letter = zx_string(r, text, 1).heap;
    }
    return (ZxValue){ZX_STRING, .heap = *letter};
  }
  if (length > ZX_SHORT_TEXT_LIMIT) {
    return zx_string(r, text, length);
  }
  ZxHeap **slot = zx_short_text_slot(r, NULL, text, length);
  ZxHeap *known = *slot;
  if (known && !known->builtin && known->length == length &&
      (!length || !memcmp(known->text, text, length * sizeof *text))) {
    return (ZxValue){ZX_STRING, .heap = known};
  }
  ZxValue v = zx_string(r, text, length);
  *slot = v.heap;
  return v;
}

void zx_copy_ascii(const char *src, size_t n, uint16_t *dst) {
#ifdef ZX_TEXT_NEON
  size_t i = n >= 8 ? widen_ascii_blocks(src, n, dst) : 0;
#elif defined(ZX_TEXT_SSE2)
  /* Prefix bytes were checked during the sizing pass. Widen each only once. */
  size_t i = 0;
  for (; n - i >= 16; i += 16) {
    __asm__ volatile("movdqu (%0), %%xmm0\n\t"
                     "pxor %%xmm1, %%xmm1\n\t"
                     "movdqa %%xmm0, %%xmm2\n\t"
                     "punpcklbw %%xmm1, %%xmm0\n\t"
                     "punpckhbw %%xmm1, %%xmm2\n\t"
                     "movdqu %%xmm0, (%1)\n\t"
                     "movdqu %%xmm2, 16(%1)"
                     :
                     : "r"(src + i), "r"(dst + i)
                     : "xmm0", "xmm1", "xmm2", "memory");
  }
  if (n - i >= 8) {
    __asm__ volatile("movq (%0), %%xmm0\n\t"
                     "pxor %%xmm1, %%xmm1\n\t"
                     "punpcklbw %%xmm1, %%xmm0\n\t"
                     "movdqu %%xmm0, (%1)"
                     :
                     : "r"(src + i), "r"(dst + i)
                     : "xmm0", "xmm1", "memory");
    i += 8;
  }
#else
  size_t i = widen_ascii(src, n, dst);
#endif
  for (; i < n; ++i) {
    dst[i] = (unsigned char)src[i];
  }
}

ZxValue zx_utf8_bytes(ZxRuntime *r, const char *s, size_t n) {
  /* Count only the multibyte suffix so long translations need no scratch copy. */
  size_t prefix = widen_ascii(s, n, NULL);
  while (prefix < n && (unsigned char)s[prefix] < 128) {
    prefix++;
  }
  // Native calls and JSX repeatedly construct the same short property names.
  // This index is weak. Always compare the full input, including embedded NULs.
  ZxHeap **slot = NULL;
  if (prefix == n && n <= ZX_SHORT_TEXT_LIMIT) {
    slot = zx_short_text_slot(r, s, NULL, n);
    ZxHeap *known = *slot;
    if (short_bytes_equal(known, 0, s, n)) {
      return (ZxValue){ZX_STRING, .heap = known};
    }
  }
  /* Each input byte yields at most one UTF-16 unit, even on invalid input.
     Short translations can use the same weak cache as immutable spans. */
  if (prefix < n && n <= ZX_SHORT_TEXT_LIMIT) {
    uint16_t units[ZX_SHORT_TEXT_LIMIT];
    zx_copy_ascii(s, prefix, units);
    size_t used = decode_utf8(s + prefix, n - prefix, units + prefix);
    return string_span(r, units, prefix + used);
  }
  size_t length = prefix;
  if (prefix < n) {
    length += decode_utf8(s + prefix, n - prefix, NULL);
  }
  ZxValue v = heap(r, ZX_STRING, length);
  zx_copy_ascii(s, prefix, v.heap->text);
  if (prefix < n) {
    decode_utf8(s + prefix, n - prefix, v.heap->text + prefix);
  } else if (slot) {
    *slot = v.heap;
  }
  return v;
}

ZxValue zx_utf8(ZxRuntime *r, const char *s) {
  return zx_utf8_bytes(r, s, strlen(s));
}

#include "bigint.h"
#include "errors.h"
#include "symbols.h"

static int proxy_object(ZxValue);
static ZxValue ordinary_primitive(ZxRuntime *, ZxValue, int);
static double property_number(ZxRuntime *, ZxValue);
static _Noreturn void property_error(ZxRuntime *, const char *);
static _Noreturn void numeric_range_error(ZxRuntime *, const char *);

_Noreturn void zx_throw_error(ZxRuntime *r, int constructor, const char *message) {
  ZxValue text = zx_utf8(r, message);
  zx_throw(r, error_new(r, constructor, &text, 1));
}

/* The most units that a number has as a text. */
enum { ZX_NUMBER_UNITS = 40 };

/* How many digits the whole number has that NUMBER is, or 0 for any other number. */
static inline size_t whole_digits(double number) {
  if (!(number >= 0 && number <= UINT32_MAX) || (double)(uint32_t)number != number) {
    return 0;
  }
  uint32_t whole = (uint32_t)number;
  return whole < 100000
             ? 1u + (whole >= 10) + (whole >= 100) + (whole >= 1000) + (whole >= 10000)
             : 6u + (whole >= 1000000) + (whole >= 10000000) + (whole >= 100000000) +
                   (whole >= 1000000000);
}

/* Writes the COUNT digits of REST. */
static inline void write_digits(uint32_t rest, size_t count, uint16_t *out) {
  size_t i = count;
  for (; rest >= 100; rest /= 100) {
    uint32_t two = rest % 100;
    out[--i] = (uint16_t)('0' + two % 10);
    out[--i] = (uint16_t)('0' + two / 10);
  }
  if (rest >= 10) {
    out[1] = (uint16_t)('0' + rest % 10);
    rest /= 10;
  }
  out[0] = (uint16_t)('0' + rest);
}

static size_t number_units(double number, uint16_t *out) {
  size_t digits = whole_digits(number);
  if (digits) {
    write_digits((uint32_t)number, digits, out);
    return digits;
  }
  char text[ZX_NUMBER_UNITS];
  zx_format_number(number, text, sizeof text);
  size_t count = 0;
  for (; text[count]; count++) {
    out[count] = (unsigned char)text[count];
  }
  return count;
}

ZxValue zx_text(ZxRuntime *r, ZxValue v) {
  if (big_data(v)) {
    return big_text(r, big_data(v), 10);
  }
  if (v.type == ZX_STRING) {
    return v;
  }
  if (v.type == ZX_NUMBER) {
    uint16_t units[ZX_NUMBER_UNITS];
    size_t count = number_units(v.number, units);
    return string_span(r, units, count);
  }
  if (v.type == ZX_BOOLEAN) {
    return zx_utf8(r, v.number ? "true" : "false");
  }
  if (v.type == ZX_NULL) {
    return zx_utf8(r, "null");
  }
  if (v.type == ZX_VOID) {
    return zx_utf8(r, "undefined");
  }
  if (error_kind(v)) {
    return error_text(r, v);
  }
  if (proxy_object(v)) {
    return zx_text(r, ordinary_primitive(r, v, 1));
  }
  property_error(r, "cannot convert value to a string");
  return zx_void();
}

size_t zx_encode_utf8(const ZxHeap *string, char *s) {
  if (string->builtin == ZX_HEAP_BYTES) {
    const uint16_t *restrict text = string->text;
    const size_t length = string->length;
    size_t i = 0;
    for (; length - i >= 16; i += 16) {
      unsigned char block[16];
      for (size_t j = 0; j < 16; j++) {
        block[j] = (unsigned char)text[i + j];
      }
      memcpy(s + i, block, sizeof block);
    }
    for (; i < length; i++) {
      s[i] = (char)text[i];
    }
    s[length] = 0;
    return string->length;
  }
  size_t at = 0;
  size_t i = 0;
#ifdef ZX_TEXT_NEON
  /* Most property names fit in a partial block. Finish the prefix without
     returning to the Unicode loop for each byte or probing mixed blocks again. */
  const uint16_t *text = string->text;
  size_t length = string->length;
  while (length - i >= 16 && pack_ascii(text + i, s + i)) {
    i += 16;
  }
  while (i < length && text[i] < 0x80) {
    s[i] = (char)text[i];
    i++;
  }
  if (i == length) {
    s[i] = 0;
    return i;
  }
  at = i;
#elif defined(ZX_TEXT_SSE2)
  size_t next_block = 0;
#endif
  while (i < string->length) {
#ifdef ZX_TEXT_SSE2
    if (i >= next_block && string->length - i >= 16) {
      /* Check all nine upper bits of both halves before packing. Saturation
         alone would silently turn surrogates into NULs. Never store on failure. */
      unsigned mask;
      __asm__ volatile("movdqu (%1), %%xmm0\n\t"
                       "movdqu 16(%1), %%xmm1\n\t"
                       "movdqa %%xmm0, %%xmm2\n\t"
                       "por %%xmm1, %%xmm2\n\t"
                       "psrlw $7, %%xmm2\n\t"
                       "pxor %%xmm3, %%xmm3\n\t"
                       "pcmpeqw %%xmm3, %%xmm2\n\t"
                       "pmovmskb %%xmm2, %0\n\t"
                       "cmp $65535, %0\n\t"
                       "jne 1f\n\t"
                       "packuswb %%xmm1, %%xmm0\n\t"
                       "movdqu %%xmm0, (%2)\n"
                       "1:"
                       : "=&r"(mask)
                       : "r"(string->text + i), "r"(s + at)
                       : "xmm0", "xmm1", "xmm2", "xmm3", "cc", "memory");
      if (mask == 65535) {
        i += 16;
        at += 16;
        continue;
      }
      next_block = i + 16;
    }
#endif
#if defined(ZX_TEXT_SSE2) && defined(__x86_64__)
    if (string->length - i >= 8 && string->text[i] >= 128 && string->text[i] < 2048 &&
        encode_pairs(string->text + i, s + at)) {
      do {
        i += 8;
        at += 16;
      } while (string->length - i >= 8 && encode_pairs(string->text + i, s + at));
      continue;
    }
#endif
    unsigned c = string->text[i];
    if (c >= 0xd800 && c <= 0xdbff && i + 1 < string->length &&
        string->text[i + 1] >= 0xdc00 && string->text[i + 1] <= 0xdfff) {
      c = 0x10000 + ((c - 0xd800) << 10) + (string->text[++i] - 0xdc00);
    } else if (c >= 0xd800 && c <= 0xdfff) {
      c = 0xfffd;
    }
    if (c < 0x80) {
      s[at++] = (char)c;
    } else if (c < 0x800) {
      s[at++] = 0xc0 | (c >> 6);
      s[at++] = 0x80 | (c & 63);
    } else if (c < 0x10000) {
      s[at++] = 0xe0 | (c >> 12);
      s[at++] = 0x80 | ((c >> 6) & 63);
      s[at++] = 0x80 | (c & 63);
    } else {
      s[at++] = 0xf0 | (c >> 18);
      s[at++] = 0x80 | ((c >> 12) & 63);
      s[at++] = 0x80 | ((c >> 6) & 63);
      s[at++] = 0x80 | (c & 63);
    }
    i++;
  }
  s[at] = 0;
  return at;
}

const char *zx_byte_view(ZxRuntime *r, ZxValue value) {
  if (value.type != ZX_STRING || value.heap->builtin != ZX_HEAP_BYTES) {
    return NULL;
  }
  ZxHeap *h = value.heap;
  if (!h->byte_view) {
    zx_heap_owns(h);
    h->byte_view = zx_to_utf8_bytes(r, value, NULL);
    r->allocation_bytes += h->length + 1;
  }
  return h->byte_view;
}

char *zx_to_utf8_bytes(ZxRuntime *r, ZxValue v, size_t *length) {
  v = zx_text(r, v);
  size_t width = v.heap->builtin == ZX_HEAP_BYTES ? 1 : 3;
  if (v.heap->length > (SIZE_MAX - 1) / width) {
    zx_error("string conversion size overflow");
  }
  char *text = malloc(v.heap->length * width + 1);
  if (!text) {
    zx_error("out of memory");
  }
  size_t used = zx_encode_utf8(v.heap, text);
  if (length) {
    *length = used;
  }
  return text;
}

char *zx_to_utf8(ZxRuntime *r, ZxValue v) {
  return zx_to_utf8_bytes(r, v, NULL);
}

ZxValue zx_array(ZxRuntime *r, const ZxValue *p, size_t n) {
  ZxValue v = heap(r, ZX_ARRAY, n);
  if (n && p) {
    memcpy(v.heap->items, p, n * sizeof *p);
  }
  return v;
}

ZxValue zx_object(ZxRuntime *r, const ZxValue *keys, const ZxValue *items, size_t n) {
  if (n && n <= ZX_SHARED_FIELDS) {
    ZxNames *names = share_names(r, keys, n, false);
    if (names) {
      ZxValue record = {ZX_OBJECT, .heap = shared_record(r, 0, names)};
      memcpy(record.heap->items, items, n * sizeof *items);
      return record;
    }
  }
  ZxValue v = heap(r, ZX_OBJECT, n);
  if (n) {
    memcpy(v.heap->keys, keys, n * sizeof *keys);
    memcpy(v.heap->items, items, n * sizeof *items);
  }
  return v;
}

ZxValue zx_cell(ZxRuntime *r, ZxValue item) {
  ZxValue v = heap(r, ZX_CELL, 1);
  v.heap->items[0] = item;
  return v;
}

ZxValue zx_closure(ZxRuntime *r, uint32_t fn, const ZxValue *captures, size_t n) {
  if (fn >= r->program.function_count || n != r->program.functions[fn].captures) {
    zx_error("invalid function reference");
  }
  ZxValue v = heap(r, ZX_FUNCTION, n);
  v.heap->function = fn;
  v.heap->builtin = -1;
  if (n) {
    memcpy(v.heap->items, captures, n * sizeof *captures);
  }
  return v;
}

static uint32_t uint32(double);
static double signed32(uint32_t);

/* Math and typed arrays share the same binary16 conversion. */
#include "float16.h"

/* These selectors are typed numeric primitives. Compatibility modules own
 * conversions, missing arguments and source-language exceptional cases. */
/* Store operation + 1 so gaps in the wire IDs never select operation zero. */
static const unsigned char numeric_operations[] = {
    [ZX_BUILTIN_FLOOR] = ZIRAN_FLOOR + 1,
    [ZX_BUILTIN_CEIL] = ZIRAN_CEIL + 1,
    [ZX_BUILTIN_TRUNC] = ZIRAN_TRUNC + 1,
    [ZX_BUILTIN_ABS] = ZIRAN_ABS + 1,
    [ZX_BUILTIN_SQRT] = ZIRAN_SQRT + 1,
    [ZX_BUILTIN_MINIMUM] = ZIRAN_MINIMUM + 1,
    [ZX_BUILTIN_MAXIMUM] = ZIRAN_MAXIMUM + 1,
    [ZX_BUILTIN_SIN] = ZIRAN_SIN + 1,
    [ZX_BUILTIN_COS] = ZIRAN_COS + 1,
    [ZX_BUILTIN_ACOSH] = ZIRAN_ACOSH + 1,
    [ZX_BUILTIN_ASINH] = ZIRAN_ASINH + 1,
    [ZX_BUILTIN_ATANH] = ZIRAN_ATANH + 1,
    [ZX_BUILTIN_CLZ32] = ZIRAN_CLZ32 + 1,
    [ZX_BUILTIN_COSH] = ZIRAN_COSH + 1,
    [ZX_BUILTIN_EXPM1] = ZIRAN_EXPM1 + 1,
    [ZX_BUILTIN_FROUND] = ZIRAN_FROUND + 1,
    [ZX_BUILTIN_F16ROUND] = ZIRAN_F16ROUND + 1,
    [ZX_BUILTIN_LOG1P] = ZIRAN_LOG1P + 1,
    [ZX_BUILTIN_SINH] = ZIRAN_SINH + 1,
    [ZX_BUILTIN_TANH] = ZIRAN_TANH + 1,
    [ZX_BUILTIN_IMUL] = ZIRAN_IMUL + 1,
    [ZX_BUILTIN_TAN] = ZIRAN_TAN + 1,
    [ZX_BUILTIN_ASIN] = ZIRAN_ASIN + 1,
    [ZX_BUILTIN_ACOS] = ZIRAN_ACOS + 1,
    [ZX_BUILTIN_ATAN] = ZIRAN_ATAN + 1,
    [ZX_BUILTIN_ATAN2] = ZIRAN_ATAN2 + 1,
    [ZX_BUILTIN_POW] = ZIRAN_POW + 1,
    [ZX_BUILTIN_EXP] = ZIRAN_EXP + 1,
    [ZX_BUILTIN_LOG] = ZIRAN_LOG + 1,
    [ZX_BUILTIN_LOG2] = ZIRAN_LOG2 + 1,
    [ZX_BUILTIN_LOG10] = ZIRAN_LOG10 + 1,
    [ZX_BUILTIN_SIGN] = ZIRAN_SIGN + 1,
    [ZX_BUILTIN_CBRT] = ZIRAN_CBRT + 1,
    [ZX_BUILTIN_ROUND] = ZIRAN_ROUND_HALF_UP + 1,
    [ZX_BUILTIN_HYPOT] = ZIRAN_HYPOT + 1,
};

static int numeric_reduction(unsigned operation) {
  return operation == ZIRAN_MINIMUM || operation == ZIRAN_MAXIMUM ||
         operation == ZIRAN_HYPOT;
}

static double numeric_start(unsigned operation) {
  return operation == ZIRAN_MINIMUM   ? INFINITY
         : operation == ZIRAN_MAXIMUM ? -INFINITY
                                      : 0;
}

unsigned zx_fixed_numeric_arity(unsigned id) {
  if (id >= sizeof numeric_operations || !numeric_operations[id]) {
    return 0;
  }
  unsigned operation = numeric_operations[id] - 1;
  return numeric_reduction(operation) ? 0 : ziran_scalar_arity(operation);
}

unsigned zx_numeric_shape(unsigned id) {
  if (id >= sizeof numeric_operations || !numeric_operations[id]) {
    return 0;
  }
  unsigned operation = numeric_operations[id] - 1;
  return numeric_reduction(operation) ? 3 : ziran_scalar_arity(operation);
}

double zx_numeric_start(unsigned id) {
  return zx_numeric_shape(id) == 3 ? numeric_start(numeric_operations[id] - 1) : 0;
}

double zx_numeric_apply(unsigned id, double x, double y) {
  if (!zx_numeric_shape(id)) {
    zx_error("invalid numeric builtin");
  }
  return ziran_scalar(numeric_operations[id] - 1, x, y);
}

static ZxValue zx_math(unsigned operation, const ZxValue *args, size_t n) {
  if (numeric_reduction(operation)) {
    double result = numeric_start(operation);
    for (size_t i = 0; i < n; i++) {
      if (args[i].type != ZX_NUMBER) {
        zx_error("numeric primitive requires numbers");
      }
      result = ziran_scalar(operation, result, args[i].number);
    }
    return zx_number(result);
  }
  for (size_t i = 0; i < n; i++) {
    if (args[i].type != ZX_NUMBER) {
      zx_error("numeric primitive requires numbers");
    }
  }
  if (n != ziran_scalar_arity(operation)) {
    zx_error("numeric primitive has invalid arity");
  }
  return zx_number(
      ziran_scalar(operation, args[0].number, n == 2 ? args[1].number : 0));
}

#if defined(__ANDROID__) && !defined(__LP64__)
/* time_t ends in 2038 on these phones. */
#include <time64.h>
typedef time64_t LocalTime;
#define LOCAL_TIME_OF localtime64_r
#else
typedef time_t LocalTime;
#define LOCAL_TIME_OF localtime_r
#endif

void zx_local_time(double seconds, struct tm *local) {
  if (!isfinite(seconds) || fabs(seconds) > 8640000000000.0) {
    zx_error("localTime requires a valid epoch timestamp in seconds");
  }
  if (sizeof(LocalTime) < 8 && (seconds < -2147483648.0 || seconds >= 2147483648.0)) {
    zx_error("timestamp is outside the platform local-time range");
  }
  LocalTime whole = (LocalTime)floor(seconds);
#ifdef ZX_PORTABLE
  struct tm *converted = localtime(&whole);
  if (!converted) {
    zx_error("cannot convert local time");
  }
  *local = *converted;
#elif defined(_WIN32)
  if (localtime_s(local, &whole)) {
    zx_error("cannot convert local time");
  }
#else
  if (!LOCAL_TIME_OF(&whole, local)) {
    zx_error("cannot convert local time");
  }
#endif
}

static long local_offset(double seconds, const struct tm *local) {
#if defined(_WIN32) || defined(ZX_PORTABLE) || defined(__EMSCRIPTEN__)
  /* Emscripten's tm_gmtoff lacks the seconds that offsets had long ago. */
  time_t whole = (time_t)floor(seconds);
#ifndef _WIN32
  struct tm *converted = gmtime(&whole);
  if (!converted) {
    zx_error("cannot convert UTC time");
  }
  struct tm utc = *converted;
#else
  struct tm utc;
  if (gmtime_s(&utc, &whole)) {
    zx_error("cannot convert UTC time");
  }
#endif
  /* The dates are at most one day apart. Emscripten has a wrong tm_yday before 100. */
  int later = local->tm_year != utc.tm_year ? local->tm_year - utc.tm_year
              : local->tm_mon != utc.tm_mon ? local->tm_mon - utc.tm_mon
                                            : local->tm_mday - utc.tm_mday;
  int days = (later > 0) - (later < 0);
  return days * 86400L + (local->tm_hour - utc.tm_hour) * 3600L +
         (local->tm_min - utc.tm_min) * 60L + local->tm_sec - utc.tm_sec;
#else
  (void)seconds;
  return local->tm_gmtoff;
#endif
}

ZxValue(zx_builtin)(ZxRuntime *r, unsigned id) {
  /* Only validated IDs populate the cache. Check the bounds on every lookup. */
  if (id < ZX_BUILTIN_COUNT && r->builtins[id].type == ZX_FUNCTION) {
    return r->builtins[id];
  }
  if (!zx_wire_builtin_valid(id)) {
    zx_error("invalid builtin");
  }
  ZxValue v = heap(r, ZX_FUNCTION, 0);
  v.heap->builtin = (int)id;
  return r->builtins[id] = v;
}

enum { ZX_VALUE_SERVICE = ZX_BUILTIN_COUNT + 1 };

static ZxValue service_binding(ZxRuntime *r, ZxValue name, int builtin) {
  if (name.type != ZX_STRING) {
    zx_error("service requires a name");
  }
  ZxValue v = heap(r, ZX_FUNCTION, 1);
  v.heap->builtin = builtin;
  v.heap->items[0] = name;
  return v;
}

ZxValue zx_service(ZxRuntime *r, ZxValue name) {
  return service_binding(r, name, ZX_BUILTIN_COUNT);
}

ZxValue zx_value_service(ZxRuntime *r, ZxValue name) {
  return service_binding(r, name, ZX_VALUE_SERVICE);
}

int zx_truth(ZxValue v) {
  if (big_data(v)) {
    return big_data(v)->n != 0;
  }
  if (v.type == ZX_VOID || v.type == ZX_NULL) {
    return 0;
  }
  if (v.type == ZX_NUMBER || v.type == ZX_BOOLEAN) {
    return v.number != 0 && !isnan(v.number);
  }
  if (v.type == ZX_STRING) {
    return v.heap->length != 0;
  }
  return v.type != ZX_USERDATA || !v.heap->userdata_class->call;
}

static inline bool same_string(const ZxHeap *a, const ZxHeap *b) {
  return a == b || (a->length == b->length &&
                    !memcmp(a->text, b->text, a->length * sizeof *a->text));
}

static int equal(ZxValue a, ZxValue b) {
  if (a.type != b.type) {
    return 0;
  }
  if (a.type == ZX_VOID || a.type == ZX_NULL) {
    return 1;
  }
  if (a.type == ZX_NUMBER || a.type == ZX_BOOLEAN) {
    return a.number == b.number;
  }
  if (a.type == ZX_STRING) {
    return same_string(a.heap, b.heap);
  }
  if (big_data(a)) {
    return big_data(b) && !big_compare(big_data(a), big_data(b));
  }
  return a.heap == b.heap;
}

/* Tagged storage equality. Compatibility modules choose any additional
 * equivalences, such as merging null with absent, or numeric object values. */
static int storage_equal(ZxValue a, ZxValue b) {
  if (a.type != b.type) {
    return 0;
  }
  if (a.type == ZX_VOID || a.type == ZX_NULL) {
    return 1;
  }
  if (a.type == ZX_NUMBER || a.type == ZX_BOOLEAN) {
    return a.number == b.number;
  }
  if (a.type == ZX_STRING) {
    return same_string(a.heap, b.heap);
  }
  return a.heap == b.heap;
}

int zx_same_value(ZxValue a, ZxValue b) {
  return storage_equal(a, b);
}

int zx_string_order(ZxValue left, ZxValue right) {
  size_t first = left.heap->length, second = right.heap->length;
  size_t n = first < second ? first : second;
  for (size_t i = 0; i < n; i++) {
    if (left.heap->text[i] != right.heap->text[i]) {
      return left.heap->text[i] < right.heap->text[i] ? -1 : 1;
    }
  }
  return first < second ? -1 : first > second;
}

/* The longest text that joining or repeating makes, in UTF-16 code units. */
#define ZX_STRING_LIMIT ((size_t)0x1fffffe8)

/* Texts below this length are copied by each join. */
enum { TEXT_ROOM_MIN = 512 };

/* A text of LENGTH units at TEXT in the buffer of ROOM, ADDED of them new. The caller
   writes those. */
static ZxValue shared_text(ZxRuntime *r, ZxTextRoom *room, uint16_t *text,
                           size_t length, size_t added) {
  ZxHeap *h = zx_heap_block(r, sizeof *h, sizeof *h);
  h->type = ZX_STRING;
  h->length = length;
  h->text = text;
  h->room = room;
  r->allocation_bytes += added * sizeof *h->text;
  return (ZxValue){ZX_STRING, .heap = h};
}

/* Where a text gets spare room. */
enum { ROOM_NONE, ROOM_AFTER, ROOM_BEFORE };

/* The text of a join whose units the caller writes. A long one that is joined
   again gets a quarter more room, so that adding N units one by one copies about
   5 * N units in total. */
static ZxValue joined_text(ZxRuntime *r, size_t length, int spare) {
  /* Marks a text that was joined once. It has no units in common with others. */
  static ZxTextRoom once;
  if (length <= SMALL_TEXT) {
    return small_text(r, length);
  }
  if (length < TEXT_ROOM_MIN) {
    return allocate_heap(r, ZX_STRING, length, true);
  }
  size_t capacity = length + length / 4;
  size_t header = sizeof(ZxHeap) + sizeof(ZxTextRoom);
  if (!spare || capacity > (SIZE_MAX - header) / sizeof(uint16_t)) {
    ZxValue joined = allocate_heap(r, ZX_STRING, length, true);
    joined.heap->room = &once;
    return joined;
  }
  size_t bytes = header + capacity * sizeof(uint16_t);
  ZxHeap *h = zx_heap_block(r, bytes, header);
  h->type = ZX_STRING;
  h->length = length;
  h->room = (ZxTextRoom *)(h + 1);
  size_t start = spare == ROOM_BEFORE ? capacity - length : 0;
  *h->room = (ZxTextRoom){.owner = h,
                          .units = (uint16_t *)(h->room + 1),
                          .start = start,
                          .end = start + length,
                          .capacity = capacity};
  h->text = h->room->units + start;
  return (ZxValue){ZX_STRING, .heap = h};
}

/* Whether a join made this text. A part of another text has a room without units. */
static int joined_before(const ZxHeap *text) {
  return text->room && (!text->room->owner || text->room->capacity);
}

/* A text of LENGTH units that starts with those of LEFT. The caller writes the
   others at once, before any other text can grow. */
static ZxValue extended_text(ZxRuntime *r, ZxValue left, size_t length) {
  ZxTextRoom *room = left.heap->room;
  uint16_t *text = left.heap->text;
  size_t first = left.heap->length, added = length - first;
  int again = joined_before(left.heap);
  if (room && room->owner && text + first == room->units + room->end &&
      added <= room->capacity - room->end) {
    room->end += added;
    return shared_text(r, room, text, length, added);
  }
  ZxValue joined = joined_text(r, length, again ? ROOM_AFTER : ROOM_NONE);
  copy_units(joined.heap->text, text, first);
  return joined;
}

/* The same for a text of LENGTH units that ends with those of RIGHT. */
static ZxValue preceded_text(ZxRuntime *r, ZxValue right, size_t length) {
  ZxTextRoom *room = right.heap->room;
  uint16_t *text = right.heap->text;
  size_t second = right.heap->length, added = length - second;
  if (room->owner && text == room->units + room->start && added <= room->start) {
    room->start -= added;
    return shared_text(r, room, text - added, length, added);
  }
  ZxValue joined = joined_text(r, length, ROOM_BEFORE);
  copy_units(joined.heap->text + added, text, second);
  return joined;
}

ZxValue zx_join_strings(ZxRuntime *r, ZxValue left, ZxValue right) {
  if (left.type != ZX_STRING || right.type != ZX_STRING) {
    zx_error("joining requires two strings");
  }
  int bytes =
      left.heap->builtin == ZX_HEAP_BYTES && right.heap->builtin == ZX_HEAP_BYTES;
  size_t first = left.heap->length, second = right.heap->length;
  if (!second && (bytes || left.heap->builtin != ZX_HEAP_BYTES)) {
    return left;
  }
  if (!first && (bytes || right.heap->builtin != ZX_HEAP_BYTES)) {
    return right;
  }
  size_t limit =
      left.heap->builtin == ZX_HEAP_BYTES || right.heap->builtin == ZX_HEAP_BYTES
          ? SIZE_MAX / sizeof(uint16_t)
          : ZX_STRING_LIMIT;
  if (first > limit || second > limit - first) {
    zx_throw_error(r, ZX_BUILTIN_RANGE_ERROR, "invalid string length");
  }
  /* Rejoining chunks of an imported buffer can reuse its immutable storage.
   * Ignore small appends and prepends so repeated growth remains linear.
   * A matching sample is only a hint. Verify both spans in full. */
  size_t length = first + second;
  if (bytes && intern_length(length) && first >= length / 8 && second >= length / 8) {
    unsigned index = byte_slot(NULL, left.heap->text, first, right.heap->text, second);
    ZxHeap *known = r->interned_bytes[index].recent;
    if (!known || known->length != length) {
      known = r->interned_bytes[index].survivor;
    }
    if (known && known->length == length &&
        !memcmp(known->text, left.heap->text, first * sizeof *known->text) &&
        !memcmp(known->text + first, right.heap->text, second * sizeof *known->text)) {
      return (ZxValue){ZX_STRING, .heap = known};
    }
  }
  ZxValue joined;
  if (!joined_before(left.heap) && joined_before(right.heap)) {
    joined = preceded_text(r, right, first + second);
    copy_units(joined.heap->text, left.heap->text, first);
  } else {
    joined = extended_text(r, left, first + second);
    copy_units(joined.heap->text + first, right.heap->text, second);
  }
  if (bytes) {
    joined.heap->builtin = ZX_HEAP_BYTES;
  }
  return joined;
}

/* An absent slot is distinguishable from a stored undefined only inside the
 * array. Indexed reads and iteration expose ordinary undefined. */
static ZxValue array_hole(void) {
  return (ZxValue){ZX_VOID, .number = 1};
}

static bool is_hole(ZxValue value) {
  return value.type == ZX_VOID && value.number == 1;
}

static ZxValue array_item(const ZxHeap *array, size_t i) {
  ZxValue item = array->items[i];
  return is_hole(item) ? zx_void() : item;
}

static bool array_key(ZxValue key, size_t *index) {
  if (key.type == ZX_NUMBER && key.number >= 0 && key.number < UINT32_MAX &&
      floor(key.number) == key.number) {
    *index = (size_t)key.number;
    return true;
  }
  if (key.type != ZX_STRING || !key.heap->length ||
      (key.heap->length > 1 && key.heap->text[0] == '0')) {
    return false;
  }
  size_t value = 0;
  for (size_t i = 0; i < key.heap->length; i++) {
    unsigned digit = key.heap->text[i] - '0';
    if (digit > 9 || value > (UINT32_MAX - 1 - digit) / 10) {
      return false;
    }
    value = value * 10 + digit;
  }
  *index = value;
  return true;
}

static int named(ZxValue v, const char *s) {
  if (v.type != ZX_STRING || strlen(s) != v.heap->length) {
    return 0;
  }
  for (size_t i = 0; i < v.heap->length; i++) {
    if (v.heap->text[i] != (unsigned char)s[i]) {
      return 0;
    }
  }
  return 1;
}

enum { OBJECT_INDEX_MIN = 16 };

/* Each occupied slot refers to the first matching key in insertion order. */
typedef struct {
  size_t capacity;
  ZxValue descriptors, prototype, boxed;
  ZxValue state; /* [key, class name, value] of STATE_SET, or void */
  ZxHeap *iterator_state;
  short iterator_kind;
  short shared; /* The parent of a kind that the image names; see parents.h. */
  short kind,
      children;    /* The kind of a parent that the program chose; see parents.h. */
  ZxHeap *numbers; /* Which numbers fields of its objects hold, or NULL. */
  int fixed;
  size_t slots[];
} ObjectIndex;

static size_t *object_index_slot(const ZxHeap *object, ObjectIndex *index,
                                 ZxValue key) {
  size_t mask = index->capacity - 1;
  size_t at = zx_property_hash(key.heap) & mask;
  while (index->slots[at] &&
         !same_string(object->keys[index->slots[at] - 1].heap, key.heap)) {
    at = (at + 1) & mask;
  }
  return &index->slots[at];
}

static ObjectIndex *rebuild_object_index(ZxRuntime *r, ZxHeap *object, size_t needed) {
  size_t capacity = OBJECT_INDEX_MIN * 2;
  size_t limit = (SIZE_MAX - sizeof(ObjectIndex)) / sizeof(size_t);
  while (needed > capacity / 2) {
    if (capacity > limit / 2) {
      zx_error("object index size overflow");
    }
    capacity *= 2;
  }
  size_t bytes = sizeof(ObjectIndex) + capacity * sizeof(size_t);
  ObjectIndex *index = allocate(bytes);
  if (object->data) {
    /* Not the whole struct: where size_t has 32 bits, its padding holds a slot. */
    memcpy(index, object->data, offsetof(ObjectIndex, slots));
  }
  index->capacity = capacity;
  for (size_t i = 0; i < object->length; i++) {
    ZxValue key = object->keys[i];
    if (key.type == ZX_STRING) {
      size_t *slot = object_index_slot(object, index, key);
      if (!*slot) {
        *slot = i + 1;
      }
    }
  }
  free(object->data);
  zx_heap_owns(object);
  object->data = index;
  r->allocation_bytes += bytes;
  return index;
}

static size_t indexed_object_key(ZxRuntime *r, ZxHeap *object, ZxValue key,
                                 size_t **insertion) {
  ObjectIndex *index = object->data;
  if (!index) {
    index = rebuild_object_index(r, object, object->length + (insertion != NULL));
  }
  size_t *slot = object_index_slot(object, index, key);
  if (*slot) {
    return *slot - 1;
  }
  if (insertion) {
    if (object->length >= index->capacity / 2) {
      index = rebuild_object_index(r, object, object->length + 1);
      slot = object_index_slot(object, index, key);
    }
    *insertion = slot;
  }
  return object->length;
}

static inline size_t object_key(ZxRuntime *r, ZxHeap *object, ZxValue key,
                                size_t **insertion) {
  if ((object->data || object->length >= OBJECT_INDEX_MIN) && key.type == ZX_STRING) {
    return indexed_object_key(r, object, key, insertion);
  }
  /* Most small record accesses reuse a literal key. Keep the exact comparison
   * for computed strings and preserve the first matching field. */
  if (key.type == ZX_STRING) {
    for (size_t i = 0; i < object->length; i++) {
      const ZxValue *field = &object->keys[i];
      if (field->type == ZX_STRING && same_string(field->heap, key.heap)) {
        return i;
      }
    }
    return object->length;
  }
  for (size_t i = 0; i < object->length; i++) {
    if (equal(object->keys[i], key)) {
      return i;
    }
  }
  return object->length;
}

/* Room for NEEDED values, and for a record names of its own: call this before a change
 * of its names. */
void zx_reserve_values(ZxRuntime *r, ZxHeap *heap, size_t needed) {
  size_t old = heap->capacity;
  bool shared = heap->type == ZX_OBJECT && shared_names(heap);
  if (needed <= old && !shared) {
    return;
  }
  size_t width = item_width(heap->type), limit = SIZE_MAX / width;
  if (needed > limit) {
    zx_error("collection size overflow");
  }
  size_t capacity = needed <= old ? old
                    : old         ? old * 2
                                  : (heap->type == ZX_OBJECT ? 1 : 4);
  if (capacity < needed || capacity > limit) {
    capacity = needed;
  }
  bool move = old && inline_values(heap);
  zx_heap_owns(heap);
  ZxValue *items = realloc(old && !move ? heap->items : NULL, capacity * width);
  if (!items) {
    zx_error("out of memory");
  }
  if (move) {
    memcpy(items, heap->items, heap->length * sizeof *items);
  }
  if (heap->type == ZX_OBJECT) {
    if (heap->length) {
      memmove(items + capacity, move ? heap->keys : items + old,
              heap->length * sizeof *items);
    }
    heap->keys = items + capacity;
  }
  heap->items = items;
  heap->capacity = capacity;
  r->allocation_bytes += (move ? capacity : capacity - old) * width;
}

/* An expression typed as any obtains its member with GET before CALL. Keep
 * the actual receiver here so these calls use the normal ZX method dispatch. */
static ZxValue call_sequence_method(ZxRuntime *, ZxValue, ZxValue, const ZxValue *,
                                    size_t);

static ZxValue bound_sequence_call(ZxRuntime *r, ZxValue fn, const ZxValue *args,
                                   size_t n) {
  return call_sequence_method(r, fn, fn.heap->items[0], args, n);
}

/* A borrowed prototype method keeps its intrinsic even when .call supplies
 * a receiver belonging to a different class. KIND is that of its core operation. */
static ZxValue sequence_member(ZxRuntime *r, int kind, ZxValue receiver, ZxValue key) {
  ZxValue capture[] = {receiver, key, zx_number(kind)};
  return zx_native_closure(r, bound_sequence_call, capture, 3);
}

#include "methods.h"

static int table_place(ZxValue table);
static inline ZxValue table_apply(ZxRuntime *, unsigned operation, ZxValue table,
                                  ZxValue key, ZxValue value);
static void table_keep(ZxRuntime *, ZxValue table, const ZxMethodEntry *,
                       const ZxHeap *name);
static int table_kept(const ZxRuntime *, ZxValue table, const ZxHeap *name,
                      const ZxHeap *method);

static int sequence_method_name(const ZxRuntime *r, ZxValue v, ZxValue key) {
  return method_find(r, value_kind(v), key) != NULL;
}

enum { ZX_NULL_PROTOTYPE = 2, ZX_TEMPLATE_ARRAY = 3 };

static bool template_array(ZxValue v) {
  return v.type == ZX_ARRAY && v.heap->builtin == ZX_TEMPLATE_ARRAY;
}

static ZxValue array_from_constructor(ZxRuntime *, ZxValue, const ZxValue *, size_t);
static ZxValue iterator_dispatch(ZxRuntime *, ZxValue, ZxValue);
static ZxValue iterator_of(ZxRuntime *, ZxValue, int);
static ZxValue iterator_open(ZxRuntime *, ZxValue, int);
static ZxValue iterator_call(ZxRuntime *, ZxValue, const ZxValue *, size_t);

#include "properties.h"
static bool typed_number_element(ZxValue, ZxValue, ZxValue *, bool);
static int view_length_fixed(ZxRuntime *, ZxValue, ZxValue);
static int is_array_object(ZxRuntime *, ZxValue);
static ZxValue exotic_new(ZxRuntime *, const ZxValue *, size_t);
static ZxValue state_set(ZxRuntime *, const ZxValue *, size_t);
static ZxValue state_get(ZxRuntime *, ZxValue, ZxValue);
static ZxValue state_name(ZxValue);
static ZxValue exotic_state(ZxValue);
static void exotic_revoke(ZxValue);
static ZxValue locale_call(ZxRuntime *, const ZxValue *, size_t);
static ZxValue uri_builtin(ZxRuntime *, int, ZxValue);
static ZxValue exotic_own_keys(ZxRuntime *, ZxValue, int, int);

static ZxValue function_member(ZxRuntime *, ZxValue, ZxValue);
static ZxValue zx_method_intrinsic(ZxRuntime *, ZxValue, ZxValue, const ZxValue *,
                                   size_t);

/* The value that reading a registered name gives, before anything replaced it. */
static int method_intrinsic(ZxRuntime *r, ZxValue method, const ZxMethodEntry *entry) {
  return native_function_is(r, method, bound_sequence_call) &&
         method.heap->length == 3 && method.heap->items[2].type == ZX_NUMBER &&
         method.heap->items[2].number == entry->core / CORE_KIND &&
         equal(method.heap->items[1], entry->name);
}

/* Whether the prototype still has the method where it was published. */
static int method_in_place(ZxRuntime *r, const ZxMethodEntry *entry) {
  if (r->prototypes.type != ZX_ARRAY) {
    return 1;
  }
  if (entry->prototypes == r->prototypes.heap) {
    return entry->slot < entry->fields->length &&
           method_intrinsic(r, entry->fields->items[entry->slot], entry);
  }
  return known_prototype(r, method_owners[entry->core / CORE_KIND]).type == ZX_VOID;
}

/* The method of a table that nothing has replaced, or nothing. */
static ZxValue table_method(ZxRuntime *r, ZxValue table, ZxValue name) {
  if (name.type != ZX_STRING || !zx_collection_kind(table) ||
      table.heap->items[1].type != ZX_VOID || table.heap->items[2].type != ZX_VOID) {
    return zx_void();
  }
  int kept = table_kept(r, table, name.heap, NULL);
  if (kept >= 0) {
    return (ZxValue){.type = ZX_FUNCTION,
                     .heap = r->texts.table_methods[table_place(table)][kept]};
  }
  const ZxMethodEntry *entry = method_find(r, value_kind(table), name);
  if (!entry || entry->core % CORE_KIND + CORE_TABLE == CORE_TABLE_SIZE ||
      r->prototypes.type != ZX_ARRAY || entry->prototypes != r->prototypes.heap ||
      !method_in_place(r, entry)) {
    return zx_void();
  }
  table_keep(r, table, entry, name.heap);
  return entry->fields->items[entry->slot];
}

/* Keep the receiver through the entire static inheritance chain. The holder
 * supplies the descriptor, while a getter observes the original receiver. */
static ZxValue function_get_as(ZxRuntime *r, ZxValue v, ZxValue key, ZxValue receiver) {
  while (v.type == ZX_FUNCTION) {
    if (is_exotic(v)) {
      ZxValue args[] = {v, key, receiver};
      return exotic_operation(r, ZX_OPERATION_GET, args, 3);
    }
    ZxValue fields = function_fields(r, v, 0);
    if (own_field(r, fields, key)) {
      return property_state(r, fields, key).flags & PROP_ACCESSOR
                 ? read_record_as(r, fields, key, receiver)
                 : raw_field(r, fields, key);
    }
    ZxValue own = function_member(r, v, key);
    if (own.type != ZX_VOID) {
      return own;
    }
    v = value_parent(r, v, key);
  }
  if (v.type == ZX_OBJECT) {
    return read_record_as(r, v, key, receiver);
  }
  return proxy_object(v) ? zx_get(r, v, key) : zx_void();
}

static ZxValue array_get_as(ZxRuntime *r, ZxValue array, ZxValue key,
                            ZxValue receiver) {
  size_t index;
  if (array_key(key, &index)) {
    return array_read_index(r, array, index, receiver);
  }
  if (key.type == ZX_NUMBER) {
    key = property_key(r, key);
  }
  if (named(key, "length")) {
    return zx_number(array_length(r, array));
  }
  while (array.type == ZX_ARRAY) {
    ZxValue fields = array_fields(r, array, 0);
    if (own_field(r, fields, key)) {
      return read_record_as(r, fields, key, receiver);
    }
    array = array_parent(r, array, key);
  }
  if (array.type == ZX_OBJECT) {
    return read_record_as(r, array, key, receiver);
  }
  if (array.type == ZX_VOID) {
    return object_member(r, receiver, key);
  }
  if (array.type == ZX_NULL) {
    return zx_void();
  }
  if (is_exotic(array)) {
    ZxValue params[] = {array, key, receiver};
    return exotic_operation(r, ZX_OPERATION_GET, params, 3);
  }
  return zx_get(r, array, key);
}

/* Read KEY where the search goes on after V. */
static ZxValue parent_get(ZxRuntime *r, ZxValue v, ZxValue key) {
  ZxValue parent = value_parent(r, v, key);
  return parent.type == ZX_OBJECT ? read_record_as(r, parent, key, v)
         : proxy_object(parent)   ? zx_get(r, parent, key)
                                  : zx_void();
}

static int shared_method(ZxRuntime *, ZxValue, ZxValue);

/* Reads NAME of a collection without fields of its own, remembering a method that its
 * parent has. */
static ZxValue table_member(ZxRuntime *r, ZxValue parent, ZxValue name, ZxValue table) {
  enum { KIND_TABLE = -1 };

  size_t slots = sizeof r->kind_methods / sizeof *r->kind_methods;
  size_t at = ((uintptr_t)parent.heap ^ (uintptr_t)name.heap) / 32 % slots;
  struct ZxKindMethod *known = &r->kind_methods[at];
  if (known->kind == KIND_TABLE && known->name == name.heap &&
      known->changes == r->parent_changes && known->parents == parent.heap) {
    return known->method;
  }
  if (!shared_method(r, parent, name)) {
    return zx_void();
  }
  ZxValue method = read_record_as(r, parent, name, table);
  *known = (struct ZxKindMethod){parent.heap, name.heap, r->parent_changes, method,
                                 KIND_TABLE};
  return method;
}

ZxValue zx_get(ZxRuntime *r, ZxValue v, ZxValue key) {
  if (v.type == ZX_OBJECT) {
    return read_record(r, v, property_key(r, key));
  }
  if (v.type == ZX_FUNCTION) {
    return function_get_as(r, v, property_key(r, key), v);
  }
  if (v.type == ZX_ARRAY) {
    if (key.type != ZX_NUMBER && key.type != ZX_STRING && !zx_is_symbol(key)) {
      key = property_key(r, key);
    }
    return array_get_as(r, v, key, v);
  }
  if (v.type == ZX_STRING && named(key, "length")) {
    return zx_number((double)v.heap->length);
  }
  if (v.type == ZX_STRING) {
    size_t i;
    if (array_key(key, &i)) {
      return i < v.heap->length ? string_span(r, v.heap->text + i, 1) : zx_void();
    }
  }
  if (v.type == ZX_BOOLEAN || v.type == ZX_STRING || v.type == ZX_NUMBER) {
    return parent_get(r, v, property_key(r, key));
  }
  if (v.type == ZX_USERDATA) {
    if (v.heap->fixed_words && named(key, "length") && view_length_fixed(r, v, key)) {
      return zx_number(v.heap->fixed_words);
    }
    if (key.type == ZX_STRING && zx_collection_kind(v) &&
        v.heap->items[1].type == ZX_OBJECT && v.heap->items[2].type == ZX_VOID) {
      ZxValue method = table_member(r, v.heap->items[1], key, v);
      if (method.type != ZX_VOID) {
        return method;
      }
    }
    ZxValue element = table_method(r, v, key);
    if (element.type != ZX_VOID) {
      return element;
    }
    if (typed_element(r, v, key, &element)) {
      return element;
    }
    if (key.type == ZX_NUMBER && typed_number_element(v, key, &element, false)) {
      return element;
    }
    /* Collection indexes are ordinary property names, just as in zx_set. */
    if (key.type == ZX_NUMBER && zx_collection_kind(v)) {
      key = property_key(r, key);
    }
    ZxValue fields = property_storage(r, v, 0);
    if (own_field(r, fields, key)) {
      return read_record_as(r, fields, key, v);
    }
    ZxValue name = property_key(r, key);
    /* What the host itself knows about its object comes first. */
    ZxValue parent;
    if (host_object(v) && r->host_method &&
        r->host_method(r, ZX_OPERATION_PARENT, &v, 1, &parent)) {
      ZxValue known = zx_is_symbol(key) ? zx_void() : zx_userdata_get(r, v, key);
      if (known.type != ZX_VOID) {
        return known;
      }
      if (parent.type == ZX_OBJECT && zx_has(r, parent, name)) {
        return read_record_as(r, parent, name, v);
      }
      return zx_is_symbol(key) ? zx_userdata_get(r, v, key) : known;
    }
    parent = value_parent(r, v, name);
    if (proxy_object(parent) && zx_has(r, parent, name)) {
      return parent_get(r, v, name);
    }
    /* A host's object gets the key as it is: its lists count by numbers. */
    return zx_is_symbol(v) || big_data(v) || zx_is_promise(v)
               ? zx_void()
               : zx_userdata_get(r, v, key);
  }
  property_error(r, "property access requires an object");
}

/* Whether adding KEY to RECORD, which lacks it, meets no parent that has it. */
static int key_is_free(ZxRuntime *r, ZxValue record, ZxValue key) {
  const ObjectIndex *info = record.heap->data;
  int kind = instance_kind(record);
  if (record.heap->builtin != kind || (info && (info->prototype.type != ZX_VOID ||
                                                info->fixed || info->iterator_kind))) {
    return 0;
  }
  const ZxHeap *parents = r->prototypes.type == ZX_ARRAY ? r->prototypes.heap : NULL;
  size_t slots = sizeof r->free_keys / sizeof *r->free_keys;
  struct ZxFreeKey *known =
      &r->free_keys[((size_t)kind ^ (uintptr_t)key.heap >> 5) % slots];
  if (known->name == key.heap && known->kind == kind && known->parents == parents &&
      known->changes == r->parent_changes) {
    return 1;
  }
  ZxValue parent = record_parent(r, record, key);
  while (parent.type == ZX_OBJECT) {
    info = parent.heap->data;
    if (!info || !info->shared || own_field(r, parent, key)) {
      return 0;
    }
    parent = record_parent(r, parent, key);
  }
  if (parent.type != ZX_NULL && parent.type != ZX_VOID) {
    return 0;
  }
  parents = r->prototypes.type == ZX_ARRAY ? r->prototypes.heap : NULL;
  *known = (struct ZxFreeKey){parents, key.heap, r->parent_changes, kind};
  return 1;
}

/* The names of a new record of KIND, or NULL unless its parents leave each of them to
 * the record. Runs nothing, so there are none before the first instance has made the
 * parents. */
static ZxNames *free_layout(ZxRuntime *r, int kind, const uint32_t *names,
                            size_t count) {
  size_t slots = sizeof r->free_layouts / sizeof *r->free_layouts;
  struct ZxFreeLayout *known =
      &r->free_layouts[((size_t)kind ^ (uintptr_t)names >> 2) % slots];
  if (known->names == names && known->kind == kind &&
      (!kind ||
       (known->changes == r->parent_changes && known->parents == r->prototypes.heap))) {
    return known->shared;
  }
  if (kind && (!image_parent(r, kind) || parent_slot(r, kind)->type != ZX_OBJECT)) {
    return NULL;
  }
  ZxHeap probe = {.type = ZX_OBJECT, .builtin = (int16_t)kind};
  ZxValue record = {.type = ZX_OBJECT, .heap = &probe}, keys[ZX_SHARED_FIELDS];
  for (size_t i = 0; i < count; i++) {
    keys[i] = r->program.strings[names[i]];
    if (kind && !key_is_free(r, record, keys[i])) {
      return NULL;
    }
  }
  ZxNames *shared = share_names(r, keys, count, true);
  *known =
      (struct ZxFreeLayout){r->prototypes.heap, names, r->parent_changes, kind, shared};
  return shared;
}

_Static_assert(offsetof(ZxClosureHeap, items) == offsetof(FixedHeap, items),
               "compiled code makes closures as it makes records");

/* Tells compiled code how to make more values like the new one. */
static void keep_shape(ZxRuntime *r, uint32_t slot, const ZxHeap *made,
                       const uint32_t *names, int kind) {
  const ZxHeapPage *page = ((const ZxSlotHeader *)made - 1)->page;
  if (page && made->length <= UINT16_MAX) {
    r->texts.shapes[slot % ZX_SHAPES] =
        (ZxShape){names, made->keys, &r->texts.runs[page->bucket],
                  ZX_SHAPE(kind, made->length), r->texts.round};
  }
}

ZxHeap *zx_new_record(ZxRuntime *r, int kind, const uint32_t *names, size_t count,
                      uint32_t slot) {
  bool few = count <= ZX_SHARED_FIELDS;
  if (kind || (few && count)) {
    ZxNames *shared = few ? free_layout(r, kind, names, count) : NULL;
    if (!shared) {
      return NULL;
    }
    if (count) {
      ZxHeap *record = shared_record(r, kind, shared);
      keep_shape(r, slot, record, names, kind);
      return record;
    }
  }
  ZxHeap *record = heap(r, ZX_OBJECT, count).heap;
  record->builtin = (int16_t)kind;
  for (size_t i = 0; i < count; i++) {
    record->keys[i] = r->program.strings[names[i]];
  }
  return record;
}

ZxHeap *zx_new_value(ZxRuntime *r, uint32_t what, const uint32_t *names,
                     uint32_t function, uint32_t slot) {
  int kind = (int16_t)what;
  size_t count = what >> 16;
  if (kind >= 0) {
    return zx_new_record(r, kind, names, count, slot);
  }
  ZxHeap *made = heap(r,
                      kind == ZX_LIST_KIND      ? ZX_ARRAY
                      : kind == ZX_CLOSURE_KIND ? ZX_FUNCTION
                                                : ZX_CELL,
                      count)
                     .heap;
  if (kind == ZX_CLOSURE_KIND) {
    made->function = function;
    made->builtin = ZX_HEAP_CLOSURE;
  }
  if (kind != ZX_LIST_KIND || inline_values(made)) {
    keep_shape(r, slot, made, NULL, kind);
  }
  return made;
}

void zx_set(ZxRuntime *r, ZxValue v, ZxValue key, ZxValue value) {
  if (v.type == ZX_OBJECT) {
    key = property_key(r, key);
    if (key.type != ZX_STRING && !zx_is_symbol(key)) {
      property_error(r, "property assignment requires an object");
    }
    ObjectIndex *info = v.heap->data;
    if (v.heap->builtin >= ZX_NUMBER_KINDS) {
      value = held_value(r, v, key, value);
    }
    if (!named(key, "__proto__")) {
      if (!info && r->prototypes.type == ZX_VOID && !r->program.parent_count) {
        put_field(r, v, key, value);
        return;
      }
      /* An index alone does not change the attributes of an existing field.
         Only additions need to check extensibility and inherited setters. */
      if (!info || (info->descriptors.type == ZX_VOID && !info->shared)) {
        size_t index = object_key(r, v.heap, key, NULL);
        if (index < v.heap->length) {
          v.heap->items[index] = value;
          return;
        }
        if (key.type == ZX_STRING && key_is_free(r, v, key)) {
          put_field(r, v, key, value);
          return;
        }
      }
    }
    if (!record_write(r, v, key, value, v)) {
      property_error(r, "cannot assign property");
    }
    return;
  }
  if (v.type == ZX_USERDATA && key.type == ZX_NUMBER && value.type == ZX_NUMBER &&
      typed_number_element(v, key, &value, true)) {
    return;
  }
  if ((v.type == ZX_FUNCTION && !is_exotic(v)) || zx_is_promise(v) ||
      buffer_or_data_view(v) || zx_collection_kind(v)) {
    if (!record_write(r, v, property_key(r, key), value, v)) {
      property_error(r, "cannot assign property");
    }
    return;
  }
  if (v.type == ZX_BOOLEAN || v.type == ZX_NUMBER || v.type == ZX_STRING ||
      zx_is_symbol(v) || big_data(v)) {
    key = property_key(r, key);
    size_t index;
    if ((v.type == ZX_STRING && (named(key, "length") ||
                                 (array_key(key, &index) && index < v.heap->length))) ||
        !record_write(r, value_parent(r, v, key), key, value, v)) {
      property_error(r, "cannot assign primitive property");
    }
    return;
  }
  if (v.type == ZX_FUNCTION && is_exotic(v)) {
    ZxValue args[] = {v, key, value};
    if (!zx_truth(exotic_operation(r, ZX_OPERATION_SET, args, 3))) {
      property_error(r, "proxy rejected assignment");
    }
    return;
  }
  if (host_object(v)) {
    ZxValue args[] = {v, key, value}, fields = property_storage(r, v, 0);
    if (fields.type == ZX_OBJECT) {
      ZxValue name = property_key(r, key);
      if (own_field(r, fields, name)) {
        if (!record_write(r, fields, name, value, v)) {
          property_error(r, "cannot assign property");
        }
        return;
      }
    }
    zx_call(r, v.heap->items[0], args, 3);
    return;
  }
  if (v.type == ZX_ARRAY) {
    if (!array_write(r, v, key, value)) {
      property_error(r, "cannot assign array property");
    }
    return;
  }
  property_error(r, "property assignment requires an object");
}

int zx_has(ZxRuntime *r, ZxValue v, ZxValue key) {
  if (is_exotic(v)) {
    ZxValue args[] = {v, key};
    return zx_truth(exotic_operation(r, ZX_OPERATION_HAS, args, 2));
  }
  if (v.type == ZX_FUNCTION) {
    key = property_key(r, key);
    if (own_field(r, function_fields(r, v, 0), key) ||
        function_member(r, v, key).type != ZX_VOID) {
      return 1;
    }
    ZxValue parent = value_parent(r, v, key);
    return proxy_object(parent) && zx_has(r, parent, key);
  }
  if (v.type == ZX_OBJECT) {
    key = property_key(r, key);
    for (;;) {
      if (object_key(r, v.heap, key, NULL) < v.heap->length) {
        return 1;
      }
      ZxValue parent = record_parent(r, v, key);
      if (parent.type == ZX_NULL ||
          (parent.type == ZX_VOID && v.heap->builtin == ZX_NULL_PROTOTYPE)) {
        return 0;
      }
      if (parent.type == ZX_VOID) {
        return named(key, "constructor");
      }
      if (parent.type != ZX_OBJECT) {
        return zx_has(r, parent, key);
      }
      v = parent;
    }
  }
  if (v.type == ZX_ARRAY) {
    size_t index;
    if (key.type != ZX_NUMBER || !array_key(key, &index)) {
      key = property_key(r, key);
    }
    if (named(key, "length")) {
      return 1;
    }
    if (array_key(key, &index)) {
      if (array_own_index(r, v, index)) {
        return 1;
      }
      ZxValue parent = array_parent(r, v, key);
      return proxy_object(parent) && zx_has(r, parent, key);
    }
    if (own_field(r, array_fields(r, v, 0), key)) {
      return 1;
    }
    ZxValue parent = array_parent(r, v, key);
    return parent.type == ZX_VOID ? named(key, "constructor")
                                  : proxy_object(parent) && zx_has(r, parent, key);
  }
  if (v.type == ZX_USERDATA) {
    ZxValue name = property_key(r, key);
    if (own_field(r, property_storage(r, v, 0), name)) {
      return 1;
    }
    double numeric;
    if (typed_array_object(v) && typed_index(r, name, &numeric)) {
      return typed_array_valid_index(v, numeric);
    }
    if (numeric_record_property(v, name)) {
      ZxValue parent = value_parent(r, v, name);
      return proxy_object(parent) && zx_has(r, parent, name);
    }
  }
  if (v.type == ZX_USERDATA) {
    return zx_get(r, v, key).type != ZX_VOID;
  }
  property_error(r, "right operand of in must be an object");
}

void zx_object_delete(ZxRuntime *r, ZxValue v, ZxValue key) {
  if (v.type != ZX_OBJECT) {
    property_error(r, "property deletion requires an object");
  }
  ZxHeap *object = v.heap;
  size_t index = object_key(r, object, key, NULL);
  if (index == object->length) {
    return;
  }
  zx_reserve_values(r, object, object->length);
  size_t bytes = (--object->length - index) * sizeof(ZxValue);
  note_parent_change(r, object);
  memmove(object->keys + index, object->keys + index + 1, bytes);
  memmove(object->items + index, object->items + index + 1, bytes);
  /* Moving dense slots invalidates the index, but descriptor and prototype
   * metadata survive an index rebuild. */
  ObjectIndex *info = object->data;
  if (info) {
    if (info->descriptors.type == ZX_OBJECT) {
      zx_object_delete(r, info->descriptors, key);
    }
    rebuild_object_index(r, object, object->length);
  }
}

static uint32_t uint32(double value) {
  return zx_to_uint32(value);
}

static double signed32(uint32_t value) {
  return zx_i32_signed(value);
}

ZxValue zx_binary(ZxRuntime *r, unsigned op, ZxValue a, ZxValue b) {
  return zx_eval_binary(r, op, a, b);
}

static _Noreturn void operand_error(ZxRuntime *r, unsigned op, ZxValue wrong) {
  static const char *const names[] = {
      "+",  "-", "*",  "/", "%", "**", "===", "!==", "<",
      "<=", ">", ">=", "&", "|", "^",  "<<",  ">>",  ">>>"};
  ZxValue kind = zx_call(r, zx_builtin(r, ZX_BUILTIN_TYPE_NAME), &wrong, 1);
  char name[24] = {0}, text[64];
  for (size_t i = 0; i < kind.heap->length && i + 1 < sizeof name; i++) {
    name[i] = (char)kind.heap->text[i];
  }
  snprintf(text, sizeof text, "%s on a value of type %s", names[op], name);
  zx_throw_error(r, ZX_BUILTIN_TYPE_ERROR, text);
}

ZxValue zx_binary_plain(ZxRuntime *r, unsigned op, ZxValue a, ZxValue b) {
  if (op == 6 || op == 7) {
    return zx_boolean(op == 6 ? equal(a, b) : !equal(a, b));
  }
  if (a.type == ZX_NUMBER && b.type == ZX_NUMBER) {
    double x = a.number, y = b.number;
    if (op == 4) {
      return zx_number(zx_number_remainder(x, y));
    }
    if (op == 5) {
      ZX_ONLY_WITH(ZX_PART_POWER);
      return zx_number(ziran_scalar(ZIRAN_POW, x, y));
    }
    if (op >= 12 && op <= 17) {
      return zx_number(zx_bitwise_number(op, x, y));
    }
  }
  if (a.type == ZX_STRING && b.type == ZX_STRING) {
    if (op == 0) {
      return zx_join_strings(r, a, b);
    }
    if (op >= 8 && op <= 11) {
      int c = zx_string_order(a, b);
      return zx_boolean(op == 8 ? c < 0 : op == 9 ? c <= 0 : op == 10 ? c > 0 : c >= 0);
    }
  }
  if (big_data(a) && big_data(b) && op <= 17) {
    return big_binary(r, op, a, b);
  }
  if (op > 17) {
    zx_error("invalid arithmetic selector");
  }
  operand_error(r, op, a.type == ZX_NUMBER ? b : a);
}

ZxValue zx_unary(ZxRuntime *r, unsigned op, ZxValue v) {
  if (op == 0) {
    return zx_boolean(!zx_truth(v));
  }
  if (big_data(v) && op != 2) {
    if (op == 1) {
      BigInt *result = big_copy(big_data(v));
      result->negative ^= 1;
      return big_value(r, result);
    }
    return big_binary(r, 14, v, zx_bigint_i64(r, -1));
  }
  if (v.type != ZX_NUMBER) {
    operand_error(r, op == 1 ? 1 : op == 2 ? 0 : 14, v);
  }
  return zx_number(op == 3   ? signed32(~uint32(v.number))
                   : op == 1 ? -v.number
                             : v.number);
}

ZxValue zx_builtin_number(ZxRuntime *, const ZxValue *, size_t);
static ZxValue shadow_method(ZxRuntime *, ZxValue, const ZxValue *, size_t);
static ZxValue shadow_constructor(ZxRuntime *, ZxValue, const ZxValue *, size_t);
static ZxValue shadow_call(ZxRuntime *, ZxValue, const ZxValue *, size_t);
static ZxValue shadow_construct(ZxRuntime *, ZxValue);
static ZxValue shadow_dispatch(ZxRuntime *, ZxValue, ZxValue, const ZxValue *, size_t);
static ZxValue shadow_invoke(ZxRuntime *, ZxValue, ZxValue, const ZxValue *, size_t);
static ZxValue shadow_intrinsic(ZxRuntime *);
static ZxValue shadow_link(ZxRuntime *, ZxValue, ZxValue, ZxValue);
#include "function_members.h"
ZxValue zx_parse_number(ZxValue, int, uint32_t);

#include "typed_array.h"
#include "atomics.h"
static ZxValue reflection_builtin(ZxRuntime *, int, const ZxValue *, size_t);
static ZxValue object_builtin(ZxRuntime *, int, const ZxValue *, size_t);
static ZxValue builtin_call(ZxRuntime *, int, const ZxValue *, size_t);
#include "zone_name.h"

static const char *zx_collection_name(int);

static const char *parent_name(int kind) {
  static const char *const names[] = {[PARENT_RECORD] = "Object",
                                      "Array",
                                      "Function",
                                      "AsyncFunction",
                                      "GeneratorFunction",
                                      "AsyncGeneratorFunction",
                                      "Boolean",
                                      "Number",
                                      "String",
                                      "BigInt",
                                      "Symbol",
                                      "Promise",
                                      "Iterator",
                                      "AsyncIterator",
                                      "Generator",
                                      "AsyncGenerator",
                                      "TypedArray"};
  if (kind >= PARENT_ERRORS) {
    return error_names[kind - PARENT_ERRORS];
  }
  if (kind > PARENT_VIEWS) {
    return zx_view_names[kind - PARENT_VIEWS];
  }
  if (kind >= PARENT_TABLES) {
    return zx_collection_name(kind - PARENT_TABLES);
  }
  return kind <= PARENT_VIEW ? names[kind] : NULL;
}

/* Intrinsics belong to a runtime. GetPrototypeOf and constructor.prototype
 * must share identities, including when a constructor is read repeatedly. */
static ZxValue intrinsic_prototype(ZxRuntime *r, int kind) {
  return image_parent(r, kind) ? parent_make(r, kind) : zx_null();
}

static ZxValue captured_parent_table(ZxRuntime *, ZxValue);

/* The parent with this name. Names other than those of the kinds have an empty one. */
static ZxValue named_prototype(ZxRuntime *r, ZxValue name) {
  ZxValue *others = parent_slot(r, PARENT_OTHERS);
  for (int kind = PARENT_RECORD; kind < PARENT_COUNT; kind++) {
    const char *known = parent_name(kind);
    if (known && named(name, known)) {
      return intrinsic_prototype(r, kind);
    }
  }
  if (others->type == ZX_VOID) {
    *others = zx_object(r, NULL, NULL, 0);
  }
  ZxValue prototype = raw_field(r, *others, name);
  if (prototype.type == ZX_VOID) {
    if (named(name, "ShadowRealmConstructor")) {
      return shadow_intrinsic(r);
    }
    prototype = zx_object(r, NULL, NULL, 0);
    put_field(r, *others, name, prototype);
  }
  return prototype;
}

/* The kind that decides about the parent of a value without one of its own, or 0. */
static ZX_RARE int kind_of(ZxRuntime *r, ZxValue value) {
  switch (value.type) {
  case ZX_OBJECT: {
    const ObjectIndex *info = value.heap->data;
    return instance_kind(value) ? instance_kind(value)
           : error_kind(value)  ? PARENT_ERRORS + error_kind(value) - ZX_BUILTIN_ERROR
           : info && info->iterator_kind ? PARENT_ITERATORS + info->iterator_kind
                                         : PARENT_RECORD;
  }
  case ZX_ARRAY:
    return PARENT_LIST;
  case ZX_FUNCTION:
    return async_function(r, value) ? PARENT_ASYNC_FUNCTION : PARENT_FUNCTION;
  case ZX_BOOLEAN:
    return PARENT_BOOLEAN;
  case ZX_NUMBER:
    return PARENT_NUMBER;
  case ZX_STRING:
    return PARENT_TEXT;
  default:
    return zx_is_symbol(value)    ? PARENT_SYMBOL
           : big_data(value)      ? PARENT_BIG
           : zx_is_promise(value) ? PARENT_AWAITABLE
           : as_view(value)       ? PARENT_VIEWS + as_view(value)->kind
           : as_buffer(value) ? PARENT_VIEWS + (zx_userdata_data(value, &buffer_class)
                                                    ? ZX_TA_BUFFER
                                                    : ZX_TA_SHARED_BUFFER)
           : zx_userdata_data(value, &data_view_class) ? PARENT_VIEWS + ZX_TA_DATA_VIEW
           : zx_collection_kind(value)
               ? PARENT_TABLES + zx_collection_kind(value) - ZX_BUILTIN_MAP
               : 0;
  }
}

/* The parent that a value itself has; null for none, or nothing when its kind decides.
 */
static ZxValue own_parent(ZxRuntime *r, ZxValue value) {
  if (value.type == ZX_OBJECT) {
    return value.heap->builtin == ZX_NULL_PROTOTYPE &&
                   parent_record(r, value).type == ZX_VOID
               ? zx_null()
               : parent_record(r, value);
  }
  if (value.type == ZX_USERDATA && value.heap->items[1].type != ZX_VOID) {
    return value.heap->items[1];
  }
#ifndef ZX_NO_ASYNC
  if (zx_is_promise(value)) {
    ZxValue parent = zx_awaitable_parent(r, value);
    if (parent.type != ZX_VOID) {
      return parent;
    }
  }
#endif
  if (value.type == ZX_FUNCTION || value.type == ZX_ARRAY) {
    ZxValue parent = explicit_parent(r, value);
    if (parent.type != ZX_VOID) {
      return parent;
    }
  }
  return zx_void();
}

/* Where a search for KEY goes on after VALUE. */
static ZxValue value_parent(ZxRuntime *r, ZxValue value, ZxValue key) {
  ZxValue parent = own_parent(r, value);
  return parent.type == ZX_VOID ? parent_search(r, kind_of(r, value), key) : parent;
}

static ZxValue object_prototype(ZxRuntime *r, ZxValue value) {
  if (value.type == ZX_VOID || value.type == ZX_NULL) {
    property_error(r, "cannot convert null or undefined to object");
  }
  ZxValue own;
  if (value.type == ZX_USERDATA && r->host_method &&
      r->host_method(r, ZX_OPERATION_PARENT, &value, 1, &own)) {
    return own;
  }
  own = own_parent(r, value);
  if (own.type != ZX_VOID) {
    return own;
  }
  /* The initializer of what a constructor makes can give the constructor a parent. */
  int made = value.type == ZX_FUNCTION ? constructor_kind(value.heap->builtin) : 0;
  ZxImageParent *parent = image_parent(r, made);
  if (parent && !parent->making) {
    parent_make(r, made);
    own = own_parent(r, value);
  }
  return own.type != ZX_VOID ? own : intrinsic_prototype(r, kind_of(r, value));
}

static ZxValue array_from(ZxRuntime *, const ZxValue *, size_t);
static ZxValue table_changes(const ZxValue *, size_t);
static uint32_t text_hash(ZxValue);
static ZxValue collection_iterator(ZxRuntime *, ZxValue, unsigned);

static ZxValue read_jsx_binding(ZxRuntime *r, ZxValue fn, const ZxValue *args,
                                size_t n) {
  (void)args;
  (void)n;
  ZxValue *state = fn.heap->items;
  if (state[2].type != ZX_VOID) {
    /* A closed dialog or hidden branch can delay the first read for many
       renders. Discard the old value and read its current dependencies. */
    bool current = state[2].number == r->jsx_generation;
    ZxValue initial = state[1];
    state[1] = state[2] = zx_void();
    if (current) {
      return initial;
    }
  }
  return zx_call(r, state[0], NULL, 0);
}

static ZxValue string_raw(ZxRuntime *, const ZxValue *, size_t);
static ZxValue create_realm(ZxRuntime *);
static int extensible(ZxRuntime *, ZxValue);
static int is_exotic(ZxValue);

/* A start and count, each truncated toward zero, clamped to LENGTH units or
   items exactly as UNITS clamps them. */
static size_t neutral_run(double from, double count, size_t length, size_t *taken) {
  from = trunc(from);
  count = trunc(count);
  size_t start = !(from > 0) ? 0 : from >= (double)length ? length : (size_t)from;
  *taken = !(count > 0)                        ? 0
           : count >= (double)(length - start) ? length - start
                                               : (size_t)count;
  return start;
}

/* Item operations take an array as stored: its logical length must be its
   dense storage, and a change needs an extensible array. No index property,
   getter or prototype is consulted. */
static ZxHeap *neutral_items(ZxRuntime *r, ZxValue value, int change) {
  if (value.type != ZX_ARRAY || array_length(r, value) != value.heap->length) {
    zx_error("item operations require an array with dense storage");
  }
  if (change && !extensible(r, value)) {
    zx_error("item operations cannot change a fixed array");
  }
  return value.heap;
}

/* The first index from FROM, or searching back the last, where NEEDLE's
   units occur in TEXT; -1 when there is none. */
static double units_find(ZxValue text, ZxValue needle, double from, int last) {
  size_t length = text.heap->length, width = needle.heap->length;
  if (width > length) {
    return -1;
  }
  size_t ignored, at = neutral_run(from, 0, length, &ignored);
  const uint16_t *haystack = text.heap->text, *units = needle.heap->text;
  if (last) {
    for (at = at > length - width ? length - width : at;; at--) {
      if (!memcmp(haystack + at, units, width * sizeof *units)) {
        return (double)at;
      }
      if (!at) {
        return -1;
      }
    }
  }
  for (; at + width <= length; at++) {
    if (!memcmp(haystack + at, units, width * sizeof *units)) {
      return (double)at;
    }
  }
  return -1;
}

#ifndef ZX_NO_ASYNC
static ZxValue import_call(ZxRuntime *, const ZxValue *, size_t);
#endif

/* Reflection of running code ---------------------------------------------- */

/* The frame LEVEL steps out from the one calling a reflection builtin. Only
   the running execution's frames are visible, so FIBER must be void. */
static ZxFrame *reflected_frame(ZxRuntime *r, ZxValue level, ZxValue fiber) {
  ZxFrame *frame = r->frame;
  if (fiber.type != ZX_VOID) {
#ifdef ZX_NO_ASYNC
    zx_error("fibers are not available in this runner");
#else
    frame = zx_fiber_value_frames(r, fiber);
#endif
  }
  if (level.type != ZX_NUMBER || !(level.number >= 0) ||
      trunc(level.number) != level.number) {
    zx_error("a frame level must be a whole number from 0");
  }
  for (double step = 0; frame && step < level.number; step++) {
    frame = frame->parent;
  }
  return frame;
}

/* The compiled function behind FN, decoded, or NULL for a host function. */
static ZxFunction *reflected_function(ZxRuntime *r, ZxValue fn) {
  if (fn.type != ZX_FUNCTION || fn.heap->builtin != ZX_HEAP_CLOSURE ||
      fn.heap->function >= r->program.function_count) {
    return NULL;
  }
  /* The source records belong to the body. */
  zx_ready_function(r, fn.heap->function);
  return &r->program.functions[fn.heap->function];
}

/* 0 for a host function, 1 for compiled code without source positions and 2
   for code with them. */
static double function_kind(ZxRuntime *r, ZxValue fn) {
  ZxFunction *f = reflected_function(r, fn);
  return !f ? 0 : f->debug_info ? 2 : 1;
}

/* A shared cell's value, or VALUE itself. */
static ZxValue cell_content(ZxValue value) {
  return value.type == ZX_CELL ? value.heap->items[0] : value;
}

/* The slot of the named local INDEX in FRAME's scope, with its name. Scopes
   are [line, position] and then [name, slot << 1 | in-locals] pairs. */
static ZxValue *frame_local_slot(ZxRuntime *r, ZxFrame *frame, ZxValue index,
                                 ZxValue *name) {
  if (frame && !frame->debug_scope) {
    /* Compiled code can enter a function before anything reads its records. */
    const ZxFunction *f = reflected_function(r, frame->closure);
    if (f) {
      frame->debug_scope = f->debug_scope;
      frame->debug_count = f->debug_scope_len;
    }
  }
  if (!frame || index.type != ZX_NUMBER || !(index.number >= 0) ||
      trunc(index.number) != index.number || frame->debug_count < 2 ||
      index.number >= (double)((frame->debug_count - 2) / 2)) {
    return NULL;
  }
  const uint32_t *entry = frame->debug_scope + 2 + (size_t)index.number * 2;
  if (entry[0] >= r->program.string_count) {
    return NULL;
  }
  *name = r->program.strings[entry[0]];
  uint32_t slot = entry[1] >> 1;
  return entry[1] & 1 ? zx_local(frame, slot) : zx_register(frame, slot);
}

/* Capture INDEX of the compiled closure FN and its name, or NULL. Function
   metadata is [first line, last line, capture name...]. */
static ZxValue *capture_slot(ZxRuntime *r, ZxValue fn, ZxValue index, ZxValue *name) {
  ZxFunction *f = reflected_function(r, fn);
  if (!f || index.type != ZX_NUMBER || !(index.number >= 0) ||
      trunc(index.number) != index.number || index.number >= (double)fn.heap->length) {
    return NULL;
  }
  size_t at = (size_t)index.number;
  *name = f->debug_info && at + 2 < f->debug_info_count &&
                  f->debug_info[at + 2] < r->program.string_count
              ? r->program.strings[f->debug_info[at + 2]]
              : zx_void();
  return &fn.heap->items[at];
}

static ZxValue code_reflection_builtin(ZxRuntime *r, int id, const ZxValue *args,
                                       size_t n) {
  ZxValue arg[4] = {zx_void(), zx_void(), zx_void(), zx_void()};
  for (size_t i = 0; i < n && i < 4; i++) {
    arg[i] = args[i];
  }
  switch (id) {
  case ZX_BUILTIN_FRAME_AT: {
    ZxFrame *frame = reflected_frame(r, arg[0], arg[1]);
    if (!frame) {
      return zx_void();
    }
    ZxValue items[] = {frame->closure, zx_number(frame->line),
                       zx_number(function_kind(r, frame->closure)),
                       zx_number(frame->native ? 1 : 0)};
    return zx_array(r, items, 4);
  }
  case ZX_BUILTIN_FUNCTION_INFO: {
    if (arg[0].type != ZX_FUNCTION) {
      return zx_void();
    }
    ZxFunction *f = reflected_function(r, arg[0]);
    if (!f) {
      ZxValue items[] = {zx_void(),    zx_number(-1), zx_number(-1), zx_number(0),
                         zx_number(0), zx_number(0),  zx_void(),     zx_number(0)};
      return zx_array(r, items, 8);
    }
    double first = f->debug_info ? f->debug_info[0] : f->source_line;
    double last = f->debug_info && f->debug_info_count > 1 ? f->debug_info[1] : first;
    const ZxModule *module = &r->program.modules[f->module];
    ZxValue items[] = {r->program.strings[module->source],
                       zx_number(first),
                       zx_number(last),
                       zx_number(f->debug_info ? 2 : 1),
                       zx_number(f->arity),
                       zx_number(f->captures),
                       f->name < r->program.string_count ? r->program.strings[f->name]
                                                         : zx_void(),
                       zx_number((uint32_t)(f - r->program.functions) == module->init)};
    return zx_array(r, items, 8);
  }
  case ZX_BUILTIN_FUNCTION_LINES: {
    ZxFunction *f = reflected_function(r, arg[0]);
    if (!f) {
      return zx_void();
    }
    size_t count = 0;
    for (uint32_t i = 0; i < f->length; i++) {
      count += f->code[i].op == ZX_OP_LINE && f->code[i].args[0];
    }
    ZxValue lines = zx_heap_value(r, ZX_ARRAY, count);
    count = 0;
    for (uint32_t i = 0; i < f->length; i++) {
      if (f->code[i].op == ZX_OP_LINE && f->code[i].args[0]) {
        lines.heap->items[count++] = zx_number(f->code[i].args[0]);
      }
    }
    return lines;
  }
  case ZX_BUILTIN_CAPTURE:
  case ZX_BUILTIN_FRAME_LOCAL: {
    ZxValue name = zx_void();
    ZxValue *slot =
        id == ZX_BUILTIN_CAPTURE
            ? capture_slot(r, arg[0], arg[1], &name)
            : frame_local_slot(r, reflected_frame(r, arg[0], arg[2]), arg[1], &name);
    if (!slot) {
      return zx_void();
    }
    /* An explicit identity request returns the shared cell as an opaque
     * value. Reading a capture normally still returns its name and contents. */
    if (id == ZX_BUILTIN_CAPTURE && n == 3 && arg[2].type == ZX_BOOLEAN &&
        arg[2].number) {
      return slot->type == ZX_CELL ? *slot : zx_void();
    }
    ZxValue items[] = {name, cell_content(*slot)};
    return zx_array(r, items, 2);
  }
  case ZX_BUILTIN_SET_CAPTURE: {
    ZxValue name;
    ZxValue *slot = capture_slot(r, arg[0], arg[1], &name);
    if (!slot || slot->type != ZX_CELL) {
      return zx_number(0);
    }
    if (n == 4) {
      ZxValue *source = capture_slot(r, arg[2], arg[3], &name);
      if (!source || source->type != ZX_CELL) {
        return zx_number(0);
      }
      *slot = *source;
      return zx_number(1);
    }
    slot->heap->items[0] = arg[2];
    return zx_number(1);
  }
  case ZX_BUILTIN_SET_FRAME_LOCAL: {
    ZxValue name;
    ZxValue *slot =
        frame_local_slot(r, reflected_frame(r, arg[0], arg[3]), arg[1], &name);
    if (!slot) {
      return zx_number(0);
    }
    if (slot->type == ZX_CELL) {
      slot->heap->items[0] = arg[2];
    } else {
      *slot = arg[2];
    }
    return zx_number(1);
  }
  default:
    zx_error("invalid value builtin");
  }
}

/* The collector ------------------------------------------------------------ */

static ZxValue collector_builtin(ZxRuntime *r, int id, const ZxValue *args, size_t n) {
  switch (id) {
  case ZX_BUILTIN_GC_COLLECT:
    zx_collect(r);
    return zx_void();
  case ZX_BUILTIN_GC_COUNT:
    return zx_number(
        ((double)r->heap_count * (double)sizeof(ZxHeap) + (double)r->allocation_bytes) /
        1024.0);
  case ZX_BUILTIN_GC_AUTOMATIC: {
    if (n != 1 || args[0].type != ZX_NUMBER ||
        (args[0].number != 0 && args[0].number != 1)) {
      zx_error("automatic collection takes 1 for on or 0 for off");
    }
    int was = !r->collection_paused;
    r->collection_paused = args[0].number == 0;
    if (r->collection_paused) {
      r->next_collection = SIZE_MAX;
      r->next_collection_bytes = 0;
    } else if (!was) {
      /* Collect at the next safepoint, which recomputes both limits. */
      r->next_collection = 0;
    }
    return zx_number(was);
  }
  default:
    zx_error("invalid value builtin");
  }
}

/* Fibers ------------------------------------------------------------------ */

/* Runners built without async tasks have no fiber stacks. */
static ZxValue fiber_builtin(ZxRuntime *r, int id, const ZxValue *args, size_t n) {
#ifdef ZX_NO_ASYNC
  (void)r;
  (void)id;
  (void)args;
  (void)n;
  zx_error("fibers are not available in this runner");
#else
  ZxValue first = n ? args[0] : zx_void();
  switch (id) {
  case ZX_BUILTIN_FIBER_NEW:
    return zx_fiber_value_new(r, first);
  case ZX_BUILTIN_FIBER_RESUME:
    return zx_fiber_value_resume(r, first, n > 1 ? args[1] : zx_void());
  case ZX_BUILTIN_FIBER_YIELD:
    return zx_fiber_value_yield(r, first);
  case ZX_BUILTIN_FIBER_STACK:
    return zx_fiber_value_stack(r, first, n == 2 ? args[1] : zx_void());
  case ZX_BUILTIN_FIBER_STATE:
    return zx_number(zx_fiber_value_state(first));
  case ZX_BUILTIN_FIBER_CURRENT:
    return zx_fiber_value_current();
  default:
    zx_error("invalid value builtin");
  }
#endif
}

/* Awaitables and jobs ----------------------------------------------------- */

static ZxValue awaitable_builtin(ZxRuntime *r, int id, const ZxValue *args, size_t n) {
#ifdef ZX_NO_ASYNC
  (void)r;
  (void)id;
  (void)args;
  (void)n;
  zx_error("awaitables are not available in this runner");
#else
  if (n != zx_builtin_arity(id)) {
    zx_error("an awaitable operation has the wrong number of operands");
  }
  switch (id) {
  case ZX_BUILTIN_AWAITABLE_NEW:
    return zx_promise_new(r);
  case ZX_BUILTIN_AWAITABLE_SETTLE:
    if (!zx_is_promise(args[0]) ||
        (args[2].type != ZX_NUMBER && args[2].type != ZX_BOOLEAN)) {
      zx_error("settling requires an awaitable, a value and whether it failed");
    }
    /* A Boolean and a Number keep their value in the same field. */
    return zx_number(zx_awaitable_settle(r, args[0], args[1], args[2].number != 0));
  case ZX_BUILTIN_AWAITABLE_REACT:
    if (!zx_is_promise(args[0]) || args[1].type != ZX_FUNCTION ||
        args[2].type != ZX_FUNCTION) {
      zx_error("a reaction requires an awaitable and two functions");
    }
    zx_awaitable_react(r, args[0], args[1], args[2], args[3]);
    return zx_void();
  case ZX_BUILTIN_AWAITABLE_PARENT:
    if (args[0].type != ZX_OBJECT && args[0].type != ZX_NULL) {
      zx_error("the parent of awaitables must be an object or null");
    }
    zx_awaitable_parent_set(r, args[0]);
    return zx_void();
  case ZX_BUILTIN_JOB_ENQUEUE:
    if (args[0].type != ZX_FUNCTION || args[1].type != ZX_ARRAY) {
      zx_error("a job requires a function and an array of arguments");
    }
    zx_async_call(r, args[0], args[1].heap->items, args[1].heap->length);
    return zx_void();
  case ZX_BUILTIN_TASK_FINISH:
    if (args[0].type != ZX_FUNCTION) {
      zx_error("a finish function is required");
    }
    zx_task_finish(r, args[0]);
    return zx_void();
  default:
    zx_error("invalid value builtin");
  }
#endif
}

/* Parts below this length are copied. */
enum { TEXT_PART_MIN = 128 };

/* LENGTH units of TEXT from START on. A long part uses the units of the text, unless
 * it is less than a quarter of the text that owns them: a small part must not keep a
 * large text alive. */
ZxValue zx_text_part(ZxRuntime *r, ZxValue text, size_t start, size_t length) {
  const uint16_t *units = text.heap->text + start;
  if (length == 1 && *units < 128 && !text.heap->builtin) {
    return string_span(r, units, 1);
  }
  if (length < TEXT_PART_MIN && !text.heap->builtin) {
    ZxValue few = small_text(r, length);
    copy_units(few.heap->text, units, length);
    return few;
  }
  ZxValue part;
  ZxTextRoom *room = text.heap->room;
  ZxHeap *owner = room && room->owner ? room->owner : text.heap;
  size_t kept =
      owner->room && owner->room->owner ? owner->room->capacity : owner->length;
  if (length >= TEXT_PART_MIN && length >= kept / 4) {
    size_t size = sizeof(ZxHeap) + sizeof(ZxTextRoom);
    ZxHeap *h = zx_heap_block(r, size, size);
    h->type = ZX_STRING;
    h->length = length;
    h->text = text.heap->text + start;
    h->room = (ZxTextRoom *)(h + 1);
    h->room->owner = owner;
    part = (ZxValue){ZX_STRING, .heap = h};
  } else {
    part = zx_string(r, units, length);
  }
  if (text.heap->builtin == ZX_HEAP_BYTES) {
    part.heap->builtin = ZX_HEAP_BYTES;
  }
  return part;
}

/* The place in a text of LENGTH units that an argument of slice or substring means. */
static size_t text_place(double at, size_t length, int from_end) {
  /* Compares before the conversion, which NaN and large numbers do not have. */
  if (at >= 0) {
    return at < (double)length ? (size_t)at : length;
  }
  return from_end && at <= -1 && at + (double)length > 0 ? length - (size_t)-at : 0;
}

int zx_text_cut(ZxRuntime *r, ZxValue *out, const ZxValue *text, const ZxValue *from,
                const ZxValue *to, uint32_t bit) {
  if (!(r->texts.methods & bit) || text->type != ZX_STRING || text->heap->builtin ||
      from->type != ZX_NUMBER || (to && to->type != ZX_NUMBER)) {
    return 0;
  }
  const ZxHeap *whole = text->heap;
  size_t length = whole->length;
  size_t start = text_place(from->number, length, bit == ZX_TEXT_SLICE);
  size_t end = to ? text_place(to->number, length, bit == ZX_TEXT_SLICE) : length;
  if (end < start && bit == ZX_TEXT_SPAN) {
    size_t first = end;
    end = start;
    start = first;
  }
  size_t taken = end > start ? end - start : 0;
  if (taken > 1 && taken < TEXT_PART_MIN && taken < length) {
    ZxValue few = small_text(r, taken);
    copy_units(few.heap->text, whole->text + start, taken);
    *out = few;
  } else {
    *out = taken == length ? zx_value_at(text)
                           : zx_text_part(r, zx_value_at(text), start, taken);
  }
  return 1;
}

/* Up to LIMIT code units of TEXT from FIRST, both clamped to the string. */
ZxValue zx_string_units(ZxRuntime *r, ZxValue text, double first, double limit) {
  size_t length = text.heap->length;
  double from = trunc(first), count = trunc(limit);
  size_t start = !(from > 0) ? 0 : from >= (double)length ? length : (size_t)from;
  size_t taken = !(count > 0)                        ? 0
                 : count >= (double)(length - start) ? length - start
                                                     : (size_t)count;
  if (taken == length) {
    return text;
  }
  /* Short byte runs share interned storage, so a parser taking one
     byte at a time allocates nothing for repeated bytes. */
  if (text.heap->builtin == ZX_HEAP_BYTES && taken <= ZX_SHORT_TEXT_LIMIT) {
    char bytes[ZX_SHORT_TEXT_LIMIT];
    for (size_t i = 0; i < taken; i++) {
      bytes[i] = (char)text.heap->text[start + i];
    }
    return zx_byte_string(r, bytes, taken);
  }
  return zx_text_part(r, text, start, taken);
}

/* Whether the call succeeded, and its result or error. */
static ZxValue protected_pair(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n,
                              ZxValue handler) {
  ZxRest rest = {.kind = ZX_REST_PAIR};
  ZxValue value;
  int ok = zx_protected_rest(r, fn, args, n, handler, &rest, &value);
  return zx_rest_end(r, &rest, ok, value);
}

static int has_parents(ZxValue v) {
  return v.type == ZX_OBJECT || v.type == ZX_ARRAY || v.type == ZX_FUNCTION ||
         v.type == ZX_USERDATA || v.type == ZX_PROMISE;
}

/* Whether PROTOTYPE is a parent of VALUE, or the parent of one. */
static int has_parent(ZxRuntime *r, ZxValue value, ZxValue prototype) {
  ZxValue live[] = {value, prototype};
  ZxRoots roots = {r->roots, live, 2};
  r->roots = &roots;
  int found = 0;
  while (!found && has_parents(live[0])) {
    live[0] = is_exotic(live[0]) ? exotic_operation(r, ZX_OPERATION_PARENT, live, 1)
                                 : object_prototype(r, live[0]);
    found = has_parents(live[0]) && live[0].heap == prototype.heap;
  }
  r->roots = roots.parent;
  return found;
}

static ZxValue builtin_call(ZxRuntime *r, int id, const ZxValue *args, size_t n) {
  if (id == ZX_BUILTIN_C_STREAM) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_C_STREAM);
    if (n != 2 || args[0].type != ZX_NUMBER || args[1].type != ZX_NUMBER) {
      zx_error("C standard streams require a stream and byte");
    }
    double stream = args[0].number, value = args[1].number;
    if (stream == 0) {
      /* The guest's stream keeps its own end-of-file state. Read again after
         an earlier end, which a terminal or a page can follow with more. */
#ifdef ZX_SINGLE_THREADED_STDIO
      /* Ask libc on each call since a host can start threads during execution. */
      if (__libc_single_threaded) {
        if (feof_unlocked(stdin) || ferror_unlocked(stdin)) {
          clearerr_unlocked(stdin);
        }
        return zx_number(getchar_unlocked());
      }
#endif
      clearerr(stdin);
      return zx_number(getchar());
    }
    if (stream != 1 && stream != 2 && stream != 3) {
      zx_error("invalid C standard stream");
    }
    FILE *file = stream == 1 ? stdout : stderr;
    if (value == -1) {
      return zx_number(stream == 1 && r->write ? 0 : fflush(file));
    }
    if (!(value >= 0 && value <= 255 && value == floor(value))) {
      zx_error("invalid C stream byte");
    }
    unsigned char byte = (unsigned char)value;
    if (stream == 1 && r->write) {
      r->write(r->host, (const char *)&byte, 1);
      return zx_number(byte);
    }
#ifdef __ANDROID__
    if (stream > 1) {
      zx_log_bytes((int)stream, (const char *)&byte, 1);
    }
#endif
    return zx_number(fputc(byte, file));
  }
  if (id == ZX_BUILTIN_FROM_CHAR_CODE && n == 1 && args[0].type == ZX_NUMBER &&
      args[0].number >= 0 && args[0].number <= UINT16_MAX) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_FROM_CHAR_CODE);
    uint16_t unit = (uint16_t)args[0].number;
    return string_span(r, &unit, 1);
  }
  /* Neutral value machinery for compatibility modules. Each entry wraps one
     engine primitive; language rules stay in the module. */
  if (id >= ZX_BUILTIN_SAME_VALUE && id < ZX_BUILTIN_COUNT) {
    switch (id) {

    case ZX_BUILTIN_SAME_VALUE:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_SAME_VALUE);
      return zx_number(n == 2 && storage_equal(args[0], args[1]));

    case ZX_BUILTIN_BYTES_OF: {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_BYTES_OF);
      if (!n || args[0].type != ZX_ARRAY) {
        zx_error("a byte string requires an array of byte values");
      }
      size_t length = args[0].heap->length;
      ZxValue result = zx_heap_value(r, ZX_STRING, length);
      for (size_t i = 0; i < length; i++) {
        ZxValue unit = args[0].heap->items[i];
        if (unit.type != ZX_NUMBER || unit.number < 0 || unit.number > 255 ||
            trunc(unit.number) != unit.number) {
          zx_error("byte strings take integers from 0 through 255");
        }
        result.heap->text[i] = (uint16_t)(unsigned char)unit.number;
      }
      result.heap->builtin = ZX_HEAP_BYTES;
      return result;
    }
    case ZX_BUILTIN_INVOKE_VALUES:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_INVOKE_VALUES);
      if (n != 2 || args[1].type != ZX_ARRAY) {
        zx_error("a dynamic call requires a function and an argument array");
      }
      return zx_call_values(r, args[0], args[1].heap->items, args[1].heap->length);
    case ZX_BUILTIN_VALUE_ID: {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_VALUE_ID);
      int identified =
          n && (args[0].type == ZX_ARRAY || args[0].type == ZX_OBJECT ||
                args[0].type == ZX_FUNCTION || args[0].type == ZX_USERDATA ||
                args[0].type == ZX_PROMISE || args[0].type == ZX_CELL);
      return zx_number(identified ? (double)((uint64_t)(uintptr_t)args[0].heap >> 4)
                                  : 0.0);
    }
    case ZX_BUILTIN_IS_CLOSURE:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_IS_CLOSURE);
      return zx_number(n && args[0].type == ZX_FUNCTION &&
                       args[0].heap->builtin == ZX_HEAP_CLOSURE);
    case ZX_BUILTIN_CALL_WITH_RECEIVER:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_CALL_WITH_RECEIVER);
      if (n != 3 || args[2].type != ZX_ARRAY) {
        zx_error("a receiver call requires a function, a receiver and arguments");
      }
      return zx_call_receiver(r, args[0], args[1], args[2].heap->items,
                              args[2].heap->length);
    case ZX_BUILTIN_PARAMETER_TYPE: {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_PARAMETER_TYPE);
      if (n != 2 || args[0].type != ZX_FUNCTION ||
          args[0].heap->builtin != ZX_HEAP_CLOSURE || args[1].type != ZX_NUMBER) {
        return zx_number(0);
      }
      const ZxFunction *f = &r->program.functions[args[0].heap->function];
      size_t index = (size_t)args[1].number;
      if (args[1].number < 0 || index >= f->arity) {
        return zx_number(-1);
      }
      return zx_number(f->parameters[index]);
    }
    case ZX_BUILTIN_RESULT_TYPE:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_RESULT_TYPE);
      if (n != 1) {
        zx_error("a result type requires one value");
      }
      return zx_number(args[0].type == ZX_FUNCTION &&
                               args[0].heap->builtin == ZX_HEAP_CLOSURE
                           ? r->program.functions[args[0].heap->function].result
                           : -1);
    case ZX_BUILTIN_VALUE_TYPE:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_VALUE_TYPE);
      return zx_number(n ? (double)args[0].type : 0.0);

    case ZX_BUILTIN_IS_BYTES:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_IS_BYTES);
      return zx_number(n && args[0].type == ZX_STRING &&
                       args[0].heap->builtin == ZX_HEAP_BYTES);

    case ZX_BUILTIN_USERDATA_STATE:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_USERDATA_STATE);
      return n && args[0].type == ZX_USERDATA &&
                     args[0].heap->items[0].type == ZX_OBJECT
                 ? args[0].heap->items[0]
                 : zx_void();
    case ZX_BUILTIN_IS_ACCESSOR:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_IS_ACCESSOR);
      return zx_number(n && args[0].type == ZX_USERDATA &&
                       args[0].heap->builtin == ZX_USERDATA_ACCESSOR);

    case ZX_BUILTIN_USERDATA_CLASS:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_USERDATA_CLASS);
      return n && args[0].type == ZX_USERDATA
                 ? zx_utf8(r, args[0].heap->userdata_class->name)
                 : zx_void();
    case ZX_BUILTIN_LENGTH_OF: {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_LENGTH_OF);
      if (n == 1 && args[0].type == ZX_STRING) {
        return zx_number((double)args[0].heap->length);
      }
      if (n == 1 && args[0].type == ZX_ARRAY) {
        return zx_number((double)array_length(r, args[0]));
      }
      NumericView *view = n == 1 ? as_view(args[0]) : NULL;
      if (!view) {
        zx_error("a length requires a string, an array or a numeric view");
      }
      return zx_number((double)view->length);
    }
    case ZX_BUILTIN_UNIT_AT: {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_UNIT_AT);
      if (n != 2 || args[0].type != ZX_STRING || args[1].type != ZX_NUMBER) {
        zx_error("a code unit requires a string and an index");
      }
      double index = trunc(args[1].number);
      return zx_number(index >= 0 && index < (double)args[0].heap->length
                           ? args[0].heap->text[(size_t)index]
                           : NAN);
    }
    case ZX_BUILTIN_UNITS: {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_UNITS);
      if (n != 3 || args[0].type != ZX_STRING || args[1].type != ZX_NUMBER ||
          args[2].type != ZX_NUMBER) {
        zx_error("a run of code units requires a string, a start and a count");
      }
      return zx_string_units(r, args[0], args[1].number, args[2].number);
    }
    case ZX_BUILTIN_JOIN:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_JOIN);
      if (n != 2) {
        zx_error("joining requires two strings");
      }
      return zx_join_strings(r, args[0], args[1]);
    case ZX_BUILTIN_UNIT_STRING: {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_UNIT_STRING);
      if (n != 1 || args[0].type != ZX_NUMBER || !(args[0].number >= 0) ||
          args[0].number > 0xffff || trunc(args[0].number) != args[0].number) {
        zx_error("a code unit string requires a unit from 0 through 65535");
      }
      ZxValue unit = heap(r, ZX_STRING, 1);
      unit.heap->text[0] = (uint16_t)args[0].number;
      return unit;
    }
    case ZX_BUILTIN_ITEMS_APPEND: {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_ITEMS_APPEND);
      if (n != 2) {
        zx_error("appending requires an array and a value");
      }
      ZxHeap *items = neutral_items(r, args[0], 1);
      if (items->length >= UINT32_MAX) {
        zx_error("invalid array length");
      }
      zx_reserve_values(r, items, items->length + 1);
      items->items[items->length++] = args[1];
      return zx_number((double)items->length);
    }
    case ZX_BUILTIN_ITEMS_SPLICE: {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_ITEMS_SPLICE);
      if (n != 4 || args[1].type != ZX_NUMBER || args[2].type != ZX_NUMBER ||
          (args[3].type != ZX_VOID && args[3].type != ZX_ARRAY)) {
        zx_error("a splice requires an array, a start, a count and inserted items");
      }
      ZxHeap *items = neutral_items(r, args[0], 1);
      ZxHeap *inserted = args[3].type == ZX_ARRAY ? neutral_items(r, args[3], 0) : NULL;
      size_t length = items->length, removed;
      size_t start = neutral_run(args[1].number, args[2].number, length, &removed);
      size_t count = inserted ? inserted->length : 0;
      if (count > UINT32_MAX - (length - removed)) {
        zx_error("invalid array length");
      }
      ZxValue result = heap(r, ZX_ARRAY, removed);
      for (size_t i = 0; i < removed; i++) {
        result.heap->items[i] = array_item(items, start + i);
      }
      /* Inserting an array into itself inserts its items before the change. */
      ZxValue *copy = NULL;
      if (inserted == items && count) {
        copy = allocate(count * sizeof *copy);
        for (size_t i = 0; i < count; i++) {
          copy[i] = array_item(items, i);
        }
      }
      size_t size = length - removed + count, tail = length - start - removed;
      zx_reserve_values(r, items, size);
      if (tail) {
        memmove(items->items + start + count, items->items + start + removed,
                tail * sizeof *items->items);
      }
      for (size_t i = 0; i < count; i++) {
        items->items[start + i] = copy ? copy[i] : array_item(inserted, i);
      }
      free(copy);
      items->length = size;
      return result;
    }
    case ZX_BUILTIN_ITEMS_RANGE: {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_ITEMS_RANGE);
      if (n != 3 || args[1].type != ZX_NUMBER || args[2].type != ZX_NUMBER) {
        zx_error("an item range requires an array, a start and a count");
      }
      ZxHeap *items = neutral_items(r, args[0], 0);
      size_t taken,
          start = neutral_run(args[1].number, args[2].number, items->length, &taken);
      ZxValue range = heap(r, ZX_ARRAY, taken);
      for (size_t i = 0; i < taken; i++) {
        range.heap->items[i] = array_item(items, start + i);
      }
      return range;
    }
    case ZX_BUILTIN_ITEMS_FIND: {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_ITEMS_FIND);
      if (n != 3 || args[2].type != ZX_NUMBER) {
        zx_error("an item search requires an array, a value and a start");
      }
      ZxHeap *items = neutral_items(r, args[0], 0);
      size_t ignored, at = neutral_run(args[2].number, 0, items->length, &ignored);
      for (; at < items->length; at++) {
        if (storage_equal(array_item(items, at), args[1])) {
          return zx_number((double)at);
        }
      }
      return zx_number(-1);
    }
    case ZX_BUILTIN_UNITS_FIND:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_UNITS_FIND);
      if (n != 4 || args[0].type != ZX_STRING || args[1].type != ZX_STRING ||
          args[2].type != ZX_NUMBER || args[3].type != ZX_NUMBER ||
          (args[3].number != 0 && args[3].number != 1)) {
        zx_error("a unit search requires a string, a needle, a start and 0 or 1");
      }
      return zx_number(
          units_find(args[0], args[1], args[2].number, args[3].number == 1));
    case ZX_BUILTIN_TEXT_HASH:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_TEXT_HASH);
      if (n != 1 || args[0].type != ZX_STRING) {
        zx_error("a text hash requires a string");
      }
      return zx_number(text_hash(args[0]));
    case ZX_BUILTIN_TABLE_CHANGES:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_TABLE_CHANGES);
      return table_changes(args, n);
    case ZX_BUILTIN_PROPERTY_GET:
    case ZX_BUILTIN_PROPERTY_SET:
    case ZX_BUILTIN_PROPERTY_HAS:
    case ZX_BUILTIN_PROPERTY_DEFINE:
    case ZX_BUILTIN_PROPERTY_DELETE:
    case ZX_BUILTIN_PROPERTY_KEYS:
    case ZX_BUILTIN_PARENT_SET:
    case ZX_BUILTIN_EXTENSIONS_PREVENT:
    case ZX_BUILTIN_CALL_THIS:
    case ZX_BUILTIN_CONSTRUCT:
    case ZX_BUILTIN_IS_CONSTRUCTOR:
      ZX_ONLY_BUILTINS(ZX_BUILTIN_PROPERTY_GET, ZX_BUILTIN_IS_CONSTRUCTOR);
      return reflection_builtin(r, id, args, n);
    case ZX_BUILTIN_EXOTIC_NEW:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_EXOTIC_NEW);
      return exotic_new(r, args, n);
    case ZX_BUILTIN_RECEIVER_FUNCTION:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_RECEIVER_FUNCTION);
      return receiver_function(r, args, n);
    case ZX_BUILTIN_EXOTIC_STATE:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_EXOTIC_STATE);
      if (n != 1) {
        zx_error("a delegating object's state takes one value");
      }
      return exotic_state(args[0]);
    case ZX_BUILTIN_STATE_SET:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_STATE_SET);
      return state_set(r, args, n);
    case ZX_BUILTIN_STATE_GET:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_STATE_GET);
      if (n != 2) {
        zx_error("a hidden state takes a value and a key");
      }
      return state_get(r, args[0], args[1]);
    case ZX_BUILTIN_STATE_NAME: {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_STATE_NAME);
      if (n != 1) {
        zx_error("STATE_NAME takes one value");
      }
      return state_name(args[0]);
    }
    case ZX_BUILTIN_EXOTIC_REVOKE:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_EXOTIC_REVOKE);
      if (n != 1) {
        zx_error("revoking a delegating object takes one value");
      }
      exotic_revoke(args[0]);
      return zx_void();
    case ZX_BUILTIN_OWN_KEYS: {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_OWN_KEYS);
      if (n != 1 || args[0].type != ZX_OBJECT || is_exotic(args[0])) {
        zx_error("own keys require a record");
      }
      /* Array-index keys first in ascending order, then the other keys in
         insertion order: the one record order every runner keeps. */
      return zx_object_names(r, args[0], 0);
    }
    case ZX_BUILTIN_HANDLE_CALL: {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_HANDLE_CALL);
      if (n != 2 || args[0].type != ZX_FUNCTION || args[1].type != ZX_FUNCTION) {
        zx_error("HandledCallArgumentError: expected a body and a handler function");
      }
      return protected_pair(r, args[0], NULL, 0, args[1]);
    }
    case ZX_BUILTIN_FRAME_AT:
    case ZX_BUILTIN_FUNCTION_INFO:
    case ZX_BUILTIN_FUNCTION_LINES:
    case ZX_BUILTIN_CAPTURE:
    case ZX_BUILTIN_SET_CAPTURE:
    case ZX_BUILTIN_FRAME_LOCAL:
    case ZX_BUILTIN_SET_FRAME_LOCAL:
      ZX_ONLY_BUILTINS(ZX_BUILTIN_FRAME_AT, ZX_BUILTIN_SET_FRAME_LOCAL);
      return code_reflection_builtin(r, id, args, n);
    case ZX_BUILTIN_GC_COLLECT:
    case ZX_BUILTIN_GC_COUNT:
    case ZX_BUILTIN_GC_AUTOMATIC:
      ZX_ONLY_BUILTINS(ZX_BUILTIN_GC_COLLECT, ZX_BUILTIN_GC_AUTOMATIC);
      return collector_builtin(r, id, args, n);
    case ZX_BUILTIN_FIBER_STACK:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_FIBER_STACK);
      return fiber_builtin(r, id, args, n);
    case ZX_BUILTIN_FIBER_NEW:
    case ZX_BUILTIN_FIBER_RESUME:
    case ZX_BUILTIN_FIBER_YIELD:
    case ZX_BUILTIN_FIBER_STATE:
    case ZX_BUILTIN_FIBER_CURRENT:
      ZX_ONLY_BUILTINS(ZX_BUILTIN_FIBER_NEW, ZX_BUILTIN_FIBER_CURRENT);
      return fiber_builtin(r, id, args, n);
    case ZX_BUILTIN_AWAITABLE_NEW:
    case ZX_BUILTIN_AWAITABLE_SETTLE:
    case ZX_BUILTIN_AWAITABLE_REACT:
    case ZX_BUILTIN_AWAITABLE_PARENT:
    case ZX_BUILTIN_JOB_ENQUEUE:
    case ZX_BUILTIN_TASK_FINISH:
      ZX_ONLY_BUILTINS(ZX_BUILTIN_AWAITABLE_NEW, ZX_BUILTIN_TASK_FINISH);
      return awaitable_builtin(r, id, args, n);
    case ZX_BUILTIN_BOXED_VALUE:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_BOXED_VALUE);
      if (n != 1 || args[0].type != ZX_OBJECT || !args[0].heap->data ||
          ((ObjectIndex *)args[0].heap->data)->boxed.type == ZX_VOID) {
        zx_error("BOXED_VALUE takes an object that wraps a plain value");
      }
      return ((ObjectIndex *)args[0].heap->data)->boxed;
    case ZX_BUILTIN_KEY_DESCRIPTION:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_KEY_DESCRIPTION);
      if (n != 1 || !zx_is_symbol(args[0])) {
        zx_error("KEY_DESCRIPTION takes a unique key");
      }
      return symbol_data(args[0])->description;
    case ZX_BUILTIN_LOCALE:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_LOCALE);
      return locale_call(r, args, n);
    case ZX_BUILTIN_ERROR_TEXT:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_ERROR_TEXT);
      if (n != 1 || args[0].type != ZX_FUNCTION) {
        zx_error("ERROR_TEXT takes a function");
      }
      zx_error_text_add(r, args[0]);
      return zx_void();
    case ZX_BUILTIN_DIGITS: {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_DIGITS);
      double radix = n == 2 && args[1].type == ZX_NUMBER ? args[1].number : 0;
      if (n != 2 || !big_data(args[0]) || radix != trunc(radix) || radix < 2 ||
          radix > 36) {
        zx_error("DIGITS takes a big integer and a radix from 2 to 36");
      }
      return big_text(r, big_data(args[0]), (unsigned)radix);
    }
    case ZX_BUILTIN_BIND: {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_BIND);
      if (n != 3 || args[0].type != ZX_FUNCTION || args[2].type != ZX_ARRAY) {
        zx_error("BIND takes a function, a receiver and an array");
      }
      ZxValue captures[] = {args[0], args[1],
                            zx_array(r, args[2].heap->items, args[2].heap->length)};
      return zx_native_closure(r, call_bound_function, captures, 3);
    }
    case ZX_BUILTIN_PATTERN_COMPILE:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_PATTERN_COMPILE);
      return zx_pattern_compile(r, args, n);
    case ZX_BUILTIN_PATTERN_MATCH:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_PATTERN_MATCH);
      return zx_pattern_match(r, args, n);
    case ZX_BUILTIN_METHOD_DEFINE:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_METHOD_DEFINE);
      return method_define(r, args, n);
    case ZX_BUILTIN_INSTANCE:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_INSTANCE);
      return instance_new(r, args, n);
    case ZX_BUILTIN_METHODS:
      ZX_ONLY_BUILTIN(ZX_BUILTIN_METHODS);
      return methods_of(r, args, n);
    default:
      zx_error("invalid value builtin");
    }
  }
  if (id == ZX_BUILTIN_STRING_RAW) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_STRING_RAW);
    return string_raw(r, args, n);
  }
  if (id == ZX_BUILTIN_TEMPLATE_OBJECT) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_TEMPLATE_OBJECT);
    if (n != 2 || args[0].type != ZX_ARRAY || args[1].type != ZX_ARRAY ||
        args[0].heap->length != args[1].heap->length) {
      zx_error("invalid template literal arrays");
    }
    zx_set(r, args[0], zx_utf8(r, "raw"), args[1]);
    args[0].heap->builtin = args[1].heap->builtin = ZX_TEMPLATE_ARRAY;
    return args[0];
  }
  if (id == ZX_BUILTIN_ATOMICS) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_ATOMICS);
    return atomics_namespace(r);
  }
#ifndef ZX_NO_ASYNC
  if (id == ZX_BUILTIN_DYNAMIC_IMPORT) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_DYNAMIC_IMPORT);
    return import_call(r, args, n);
  }
#endif
  if (id == ZX_BUILTIN_CREATE_REALM) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_CREATE_REALM);
    return create_realm(r);
  }
  if (id >= ZX_BUILTIN_OBJECT && id <= ZX_BUILTIN_DELETE) {
    ZX_ONLY_BUILTINS(ZX_BUILTIN_OBJECT, ZX_BUILTIN_DELETE);
    return reflection_builtin(r, id, args, n);
  }
  if (id == ZX_BUILTIN_FOR_IN_KEYS || id == ZX_BUILTIN_OBJECT_VALUES ||
      id == ZX_BUILTIN_OBJECT_ENTRIES || id == ZX_BUILTIN_OBJECT_ASSIGN) {
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_FOR_IN_KEYS) ||
               ZX_USES_BUILTIN(ZX_BUILTIN_OBJECT_VALUES) ||
               ZX_USES_BUILTIN(ZX_BUILTIN_OBJECT_ENTRIES) ||
               ZX_USES_BUILTIN(ZX_BUILTIN_OBJECT_ASSIGN));
    return object_builtin(r, id, args, n);
  }
  if (id == ZX_BUILTIN_ITERATOR_OPEN) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_ITERATOR_OPEN);
    return iterator_of(r, n ? args[0] : zx_void(), 0);
  }
  if (id == ZX_BUILTIN_JSX_BINDING) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_JSX_BINDING);
    if (n != 2 || args[0].type != ZX_FUNCTION) {
      zx_error("invalid JSX binding");
    }
    ZxValue state[] = {args[0], args[1], zx_number(r->jsx_generation)};
    return zx_native_closure(r, read_jsx_binding, state, 3);
  }
  if (id >= ZX_BUILTIN_SYMBOL && id <= ZX_BUILTIN_WELL_KNOWN_SYMBOL) {
    ZX_ONLY_BUILTINS(ZX_BUILTIN_SYMBOL, ZX_BUILTIN_WELL_KNOWN_SYMBOL);
    return symbol_builtin(r, id, args, n);
  }
  if (ZX_ERROR_CONSTRUCTOR(id)) {
    ZX_ONLY_BUILTINS(ZX_BUILTIN_ERROR, ZX_BUILTIN_SUPPRESSED_ERROR);
    return error_new(r, id, args, n);
  }
  if (id == ZX_BUILTIN_IS_ERROR) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_IS_ERROR);
    int kind = n ? error_kind(args[0]) : 0;
    int target =
        n > 1 && args[1].type == ZX_FUNCTION ? args[1].heap->builtin : ZX_BUILTIN_ERROR;
    return zx_boolean(kind && (target == ZX_BUILTIN_ERROR || kind == target));
  }
  if (id == ZX_BUILTIN_PRIVATE_RECEIVER) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_PRIVATE_RECEIVER);
    if (n != 1) {
      zx_error("private initialization requires a receiver");
    }
    ZxValue ignored;
    host_answers(r, ZX_HOST_CHECK_ATTACHMENT, args, n, &ignored);
    return zx_void();
  }
  if (id == ZX_BUILTIN_GET_PROTOTYPE_OF) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_GET_PROTOTYPE_OF);
    ZxValue target = n ? args[0] : zx_void();
    if (target.type == ZX_VOID || target.type == ZX_NULL) {
      property_error(r, "cannot get the prototype of null or undefined");
    }
    if (is_exotic(target)) {
      return exotic_operation(r, ZX_OPERATION_PARENT, args, n);
    }
    return object_prototype(r, target);
  }
  if (id == ZX_BUILTIN_PROTOTYPE && (n == 3 || n == 4) &&
      named(args[0], "ShadowRealm")) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_PROTOTYPE);
    ZX_ONLY_WITH(ZX_PART_REALM);
    return shadow_link(r, args[1], args[2], n == 4 ? args[3] : zx_void());
  }
  if (id == ZX_BUILTIN_PROTOTYPE && (n == 2 || n == 3) &&
      named(args[0], "PropertyKey")) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_PROTOTYPE);
    if (n == 3 && (args[2].type == ZX_NULL || args[2].type == ZX_VOID)) {
      property_error(r, "cannot convert null or undefined to object");
    }
    return property_key(r, args[1]);
  }
  if (id == ZX_BUILTIN_PROTOTYPE && n == 3 && named(args[0], "Instance")) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_PROTOTYPE);
    return zx_boolean(has_parent(r, args[1], args[2]));
  }
  if (id == ZX_BUILTIN_PROTOTYPE && n == 2 && named(args[0], "ClassPrototype")) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_PROTOTYPE);
    if (args[1].type == ZX_NULL) {
      return args[1];
    }
    if (!is_constructor(r, args[1])) {
      property_error(r, "class extends value is not a constructor");
    }
    ZxValue prototype = zx_get(r, args[1], zx_utf8(r, "prototype"));
    if (prototype.type != ZX_NULL && !proxy_object(prototype)) {
      property_error(r, "class extends value has an invalid prototype");
    }
    return prototype;
  }
  if (id == ZX_BUILTIN_PROTOTYPE && n == 2 && args[0].type == ZX_STRING &&
      args[1].type == ZX_FUNCTION) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_PROTOTYPE);
    ZxValue table = captured_parent_table(r, args[1]);
    return table.type == ZX_OBJECT ? raw_field(r, table, args[0]) : zx_void();
  }
  if (id == ZX_BUILTIN_PROTOTYPE && n == 1 && args[0].type == ZX_STRING) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_PROTOTYPE);
    return named_prototype(r, args[0]);
  }
  if (id == ZX_BUILTIN_PROTOTYPE && n == 1 && args[0].type == ZX_NUMBER) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_PROTOTYPE);
    int kind =
        args[0].number >= 0 && args[0].number <= INT16_MAX ? (int)args[0].number : 0;
    return image_parent(r, kind) ? parent_make(r, kind) : zx_null();
  }
  if (id >= ZX_BUILTIN_MAP && id <= ZX_BUILTIN_FINALIZATION_REGISTRY) {
    ZX_ONLY_BUILTINS(ZX_BUILTIN_MAP, ZX_BUILTIN_FINALIZATION_REGISTRY);
    property_error(r, "collection constructor requires new");
  }
  if (id == ZX_BUILTIN_ARRAY && n == 1 && args[0].type == ZX_NUMBER) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_ARRAY);
    size_t length = checked_array_length(r, args[0]);
    if (length > 1048576) {
      ZxValue result = zx_array(r, NULL, 0);
      resize_array(r, result, length);
      return result;
    }
    ZxValue result = heap(r, ZX_ARRAY, length);
    for (size_t i = 0; i < length; i++) {
      result.heap->items[i] = array_hole();
    }
    return result;
  }
  if (id == ZX_BUILTIN_ARRAY_OF || id == ZX_BUILTIN_ARRAY) {
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_ARRAY_OF) ||
               ZX_USES_BUILTIN(ZX_BUILTIN_ARRAY));
    return zx_array(r, args, n);
  }
  if (id == ZX_BUILTIN_ARRAY_FROM) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_ARRAY_FROM);
    return array_from(r, args, n);
  }
  if (id == ZX_BUILTIN_PROTECT) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_PROTECT);
    if (!n || args[0].type != ZX_FUNCTION) {
      zx_error("protected call requires a function");
    }
    return protected_pair(r, args[0], args + 1, n - 1, zx_void());
  }
#ifndef ZX_NO_ASYNC
  if (id == ZX_BUILTIN_ASYNC_GET || id == ZX_BUILTIN_ASYNC_RUN ||
      id == ZX_BUILTIN_DELAY || id == ZX_BUILTIN_AWAITABLE_INFO ||
      id == ZX_BUILTIN_TASK_AWAITABLE) {
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_ASYNC_GET) ||
               ZX_USES_BUILTIN(ZX_BUILTIN_ASYNC_RUN) ||
               ZX_USES_BUILTIN(ZX_BUILTIN_DELAY) ||
               ZX_USES_BUILTIN(ZX_BUILTIN_AWAITABLE_INFO) ||
               ZX_USES_BUILTIN(ZX_BUILTIN_TASK_AWAITABLE));
    return zx_promise_builtin(r, id, args, n);
  }
#endif
  if (id == ZX_BUILTIN_NUMERIC_ARRAY) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_NUMERIC_ARRAY);
    return numeric_constructor(r, args, n);
  }
  if (id == ZX_BUILTIN_C_TERMINATE) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_C_TERMINATE);
    if (n != 2 || args[0].type != ZX_NUMBER || args[1].type != ZX_NUMBER ||
        !(args[0].number >= INT32_MIN && args[0].number <= UINT32_MAX) ||
        args[0].number != (int64_t)args[0].number) {
      zx_error("C termination requires an exit status and mode");
    }
#if defined(__ANDROID__) || defined(ZX_PORTABLE)
    zx_error("C process termination requires a command-line host");
#else
    if (args[1].number == 2) {
#ifdef __EMSCRIPTEN__
      _Exit(134); /* The status that a shell reports after abort(). */
#else
      abort();
#endif
    }
    /* Typed i32 results carry unsigned bits in a number. Decode the signed
       C int before converting to the host status, including INT32_MIN. */
    int status = (int)(args[0].number > INT32_MAX ? args[0].number - 4294967296.0
                                                  : args[0].number);
    if (args[1].number == 1) {
      _Exit(status);
    }
    zx_exit(status);
#endif
  }
  if (id == ZX_BUILTIN_C_ENVIRONMENT || id == ZX_BUILTIN_C_SYSTEM) {
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_C_ENVIRONMENT) ||
               ZX_USES_BUILTIN(ZX_BUILTIN_C_SYSTEM));
    if (n != 1 || (args[0].type != ZX_STRING &&
                   !(id == ZX_BUILTIN_C_SYSTEM && args[0].type == ZX_NULL))) {
      zx_error("invalid C environment or command argument");
    }
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__) || defined(ZX_PORTABLE)
    if (id == ZX_BUILTIN_C_ENVIRONMENT) {
      return zx_void();
    }
    return zx_number(args[0].type == ZX_NULL ? 0 : -1);
#else
    char *text = args[0].type == ZX_STRING ? zx_to_utf8(r, args[0]) : NULL;
    ZxValue result;
    if (id == ZX_BUILTIN_C_ENVIRONMENT) {
      const char *value = getenv(text);
      result = value ? zx_utf8(r, value) : zx_void();
    } else {
      fflush(stdout);
      result = zx_number(system(text));
    }
    free(text);
    return result;
#endif
  }
  if (id == ZX_BUILTIN_C_CLOCK) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_C_CLOCK);
    clock_t ticks = clock();
    return zx_number(
        ticks == (clock_t)-1 ? -1 : floor((double)ticks * 1e6 / CLOCKS_PER_SEC));
  }
  if (id == ZX_BUILTIN_PRINT) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_PRINT);
    for (size_t i = 0; i < n; i++) {
      size_t length;
      char *s = zx_to_utf8_bytes(r, args[i], &length);
      if (i) {
        if (r->write) {
          r->write(r->host, " ", 1);
        } else {
          putchar(' ');
        }
      }
      if (r->write) {
        r->write(r->host, s, length);
      } else {
        fwrite(s, 1, length, stdout);
      }
      free(s);
    }
    if (r->write) {
      r->write(r->host, "\n", 1);
    } else {
      /* Each line is out when the call returns, as in Node, so a running app's
       * log and the lines before a crash are kept. */
      putchar('\n');
      fflush(stdout);
    }
    return zx_void();
  }
  if (id == ZX_BUILTIN_SIGNAL) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_SIGNAL);
    if (n != 1) {
      zx_error("signal needs one argument");
    }
    ZxValue key = zx_utf8(r, "value");
    return zx_object(r, &key, args, 1);
  }
  if (id >= ZX_BUILTIN_ENCODE_URI && id <= ZX_BUILTIN_DECODE_COMPONENT) {
    ZX_ONLY_BUILTINS(ZX_BUILTIN_ENCODE_URI, ZX_BUILTIN_DECODE_COMPONENT);
    return uri_builtin(r, id, n ? args[0] : zx_void());
  }
  if (id == ZX_BUILTIN_BOOLEAN) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_BOOLEAN);
    return zx_boolean(n && zx_truth(args[0]));
  }
  if (id == ZX_BUILTIN_FUNCTION_WRAP) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_FUNCTION_WRAP);
    if (n != 4 || args[0].type != ZX_FUNCTION ||
        args[0].heap->builtin != ZX_HEAP_CLOSURE || args[3].type != ZX_NUMBER ||
        r->program.functions[args[0].heap->function].arity <
            (unsigned)(zx_truth(args[1]) + zx_truth(args[2]))) {
      zx_error("invalid function metadata");
    }
    return zx_native_closure(r, call_wrapped_function, args, n);
  }
  if (id == ZX_BUILTIN_BOXED_IS) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_BOXED_IS);
    double kind = n == 2 && args[1].type == ZX_NUMBER ? args[1].number : 0;
    if (kind != 2 && kind != ZX_BUILTIN_NUMBER && kind != ZX_BUILTIN_BIGINT &&
        kind != ZX_BUILTIN_SYMBOL && kind != ZX_BUILTIN_BOOLEAN) {
      zx_error("a boxed test takes a value and the kind of a plain value");
    }
    if (args[0].type != ZX_OBJECT || !args[0].heap->data) {
      return zx_boolean(0);
    }
    ZxValue boxed = ((ObjectIndex *)args[0].heap->data)->boxed;
    if (boxed.type == ZX_USERDATA) {
      return zx_boolean(kind ==
                        (zx_is_symbol(boxed) ? ZX_BUILTIN_SYMBOL : ZX_BUILTIN_BIGINT));
    }
    return zx_boolean(boxed.type == (kind == 2                    ? ZX_STRING
                                     : kind == ZX_BUILTIN_NUMBER  ? ZX_NUMBER
                                     : kind == ZX_BUILTIN_BOOLEAN ? ZX_BOOLEAN
                                                                  : ZX_USERDATA));
  }
  if (id == ZX_BUILTIN_STRING) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_STRING);
    if (!n) {
      return zx_utf8(r, "");
    }
    /* String() is an explicit text boundary. Dynamic calls retain byte
       strings; text conversion decodes their UTF-8 with replacement. An object
       that converts to a symbol has no text, unlike the symbol itself. */
    return zx_is_symbol(args[0]) ? symbol_text(r, args[0])
                                 : zx_text(r, ordinary_primitive(r, args[0], 1));
  }
  if (id == ZX_BUILTIN_BIGINT) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_BIGINT);
    ZxValue value = n ? args[0] : zx_void();
    if (value.type == ZX_NUMBER &&
        (!isfinite(value.number) || trunc(value.number) != value.number)) {
      numeric_range_error(r, "BigInt requires an integer");
    }
    return big_convert(r, value);
  }
  if (id == ZX_BUILTIN_BIGINT_AS_INT_N || id == ZX_BUILTIN_BIGINT_AS_UINT_N) {
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_BIGINT_AS_INT_N) ||
               ZX_USES_BUILTIN(ZX_BUILTIN_BIGINT_AS_UINT_N));
    if (n != 2 || args[0].type != ZX_NUMBER || args[0].number < 0 ||
        args[0].number > 9007199254740991.0 || !big_data(args[1])) {
      zx_error("an integer is cut to a number of bits");
    }
    return big_truncate(r, zx_number(trunc(args[0].number)), args[1],
                        id == ZX_BUILTIN_BIGINT_AS_INT_N);
  }
  if (id == ZX_BUILTIN_NUMBER) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_NUMBER);
    ZxValue value = n ? ordinary_primitive(r, args[0], 0) : zx_number(0);
    const BigInt *integer = big_data(value);
    if (integer) {
      return zx_number(big_number(integer));
    }
    return zx_number(property_number(r, value));
  }
  if (id >= ZX_BUILTIN_IS_FINITE && id <= ZX_BUILTIN_IS_SAFE_INTEGER) {
    ZX_ONLY_BUILTINS(ZX_BUILTIN_IS_FINITE, ZX_BUILTIN_IS_SAFE_INTEGER);
    if (!n || args[0].type != ZX_NUMBER) {
      return zx_boolean(0);
    }
    double value = args[0].number;
    if (id == ZX_BUILTIN_IS_NAN) {
      return zx_boolean(isnan(value));
    }
    if (id == ZX_BUILTIN_IS_FINITE) {
      return zx_boolean(isfinite(value));
    }
    return zx_boolean(
        isfinite(value) && trunc(value) == value &&
        (id == ZX_BUILTIN_IS_INTEGER || fabs(value) <= 9007199254740991.0));
  }
  if (id == ZX_BUILTIN_PARSE_INT || id == ZX_BUILTIN_PARSE_FLOAT) {
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_PARSE_INT) ||
               ZX_USES_BUILTIN(ZX_BUILTIN_PARSE_FLOAT));
    if (!n) {
      return zx_number(NAN);
    }
    ZxValue text = zx_text(r, args[0]);
    ZxRoots roots = {r->roots, &text, 1};
    r->roots = &roots;
    uint32_t radix =
        id == ZX_BUILTIN_PARSE_INT && n > 1 ? uint32(property_number(r, args[1])) : 0;
    r->roots = roots.parent;
    return zx_parse_number(text, id == ZX_BUILTIN_PARSE_INT, radix);
  }
  if (id == ZX_BUILTIN_RANDOM) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_RANDOM);
    if (n) {
      zx_error("numeric primitive has invalid arity");
    }
    uint64_t bits;
    if (!r->random_bytes ||
        !r->random_bytes(r->host, (unsigned char *)&bits, sizeof bits)) {
      zx_error("random source is unavailable");
    }
    return zx_number((double)(bits >> 11) * 0x1p-53);
  }
  if (id == ZX_BUILTIN_TODAY) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_TODAY);
    if (n) {
      zx_error("today takes no arguments");
    }
    return zx_number(floor((r->now ? r->now(r->host) : (double)time(NULL)) / 86400));
  }
  if (id == ZX_BUILTIN_ELEMENT) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_ELEMENT);
    if (n != 3) {
      zx_error("invalid JSX call");
    }
    ZxValue keys[3] = {zx_utf8(r, "tag"), zx_utf8(r, "props"), zx_utf8(r, "children")};
    return zx_object(r, keys, args, 3);
  }
  if ((unsigned)id < sizeof numeric_operations && numeric_operations[id]) {
    if (id <= ZX_BUILTIN_MAXIMUM) {
      ZX_ONLY_BUILTINS(ZX_BUILTIN_FLOOR, ZX_BUILTIN_MAXIMUM);
    } else if (id <= ZX_BUILTIN_COS) {
      ZX_ONLY_BUILTINS(ZX_BUILTIN_SIN, ZX_BUILTIN_COS);
    } else if (id <= ZX_BUILTIN_HYPOT) {
      ZX_ONLY_BUILTINS(ZX_BUILTIN_TAN, ZX_BUILTIN_HYPOT);
    } else {
      ZX_ONLY_BUILTINS(ZX_BUILTIN_ACOSH, ZX_BUILTIN_IMUL);
    }
    return zx_math(numeric_operations[id] - 1, args, n);
  }
  if (id == ZX_BUILTIN_READ_DATA || id == ZX_BUILTIN_WRITE_DATA) {
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_READ_DATA) ||
               ZX_USES_BUILTIN(ZX_BUILTIN_WRITE_DATA));
    if (n != 3 || args[0].type != ZX_STRING || args[1].type != ZX_STRING ||
        (args[2].type != ZX_STRING && args[2].type != ZX_NUMBER)) {
      zx_error("data access requires a namespace, key and scalar value");
    }
    if (args[2].type == ZX_NUMBER &&
        (!isfinite(args[2].number) || args[2].number < INT_MIN ||
         args[2].number > INT_MAX || trunc(args[2].number) != args[2].number)) {
      zx_error("stored number must be a signed 32-bit integer");
    }
    if ((id == ZX_BUILTIN_READ_DATA && !r->read_data) ||
        (id == ZX_BUILTIN_WRITE_DATA && !r->write_data)) {
      zx_error("data host is unavailable");
    }
    char *ns = zx_to_utf8(r, args[0]), *key = zx_to_utf8(r, args[1]);
    ZxValue result = zx_void();
    if (id == ZX_BUILTIN_READ_DATA) {
      result = r->read_data(r, ns, key, args[2]);
      if (result.type != args[2].type) {
        zx_error("data host returned the wrong type");
      }
      if (result.type == ZX_NUMBER &&
          (!isfinite(result.number) || result.number < INT_MIN ||
           result.number > INT_MAX || trunc(result.number) != result.number)) {
        zx_error("stored number must be a signed 32-bit integer");
      }
    } else {
      r->write_data(r, ns, key, args[2]);
    }
    free(ns);
    free(key);
    return result;
  }
  if (id == ZX_BUILTIN_STYLESHEET) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_STYLESHEET);
    if (n != 1 || args[0].type != ZX_STRING) {
      zx_error("invalid stylesheet");
    }
    if (r->styles.type == ZX_VOID) {
      r->styles = zx_array(r, NULL, 0);
    }
    zx_set(r, r->styles, zx_number((double)r->styles.heap->length), args[0]);
    return zx_void();
  }
  if (id == ZX_BUILTIN_NOW) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_NOW);
    if (r->now) {
      return zx_number(floor(r->now(r->host) * 1000));
    }
    struct timespec time;
#ifdef ZX_PORTABLE
    if (timespec_get(&time, TIME_UTC) != TIME_UTC) {
#else
    if (clock_gettime(CLOCK_REALTIME, &time)) {
#endif
      zx_error("cannot read the clock");
    }
    return zx_number((double)time.tv_sec * 1000 + time.tv_nsec / 1000000);
  }

  if (id == ZX_BUILTIN_TYPE_NAME) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_TYPE_NAME);
    if (n != 1) {
      zx_error("typeof requires one value");
    }
    if (big_data(args[0])) {
      return zx_utf8(r, "bigint");
    }
    if (zx_is_symbol(args[0])) {
      return zx_utf8(r, "symbol");
    }
    if (args[0].type == ZX_USERDATA || args[0].type == ZX_PROMISE) {
      return zx_utf8(r, zx_truth(args[0]) ? "object" : "undefined");
    }
    static const char *names[] = {"undefined", "number", "boolean",  "string",
                                  "object",    "object", "function", "object"};
    if (args[0].type > ZX_NULL) {
      zx_error("invalid typeof value");
    }
    return zx_utf8(r, names[args[0].type]);
  }
  if (id == ZX_BUILTIN_IS_ARRAY) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_IS_ARRAY);
    ZxValue item = n ? args[0] : zx_void();
    return zx_boolean(is_array_object(r, item));
  }
  if (id == ZX_BUILTIN_OBJECT_KEYS) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_OBJECT_KEYS);
    if (n != 1) {
      zx_error("Object.keys requires one argument");
    }
    if (is_exotic(args[0])) {
      return exotic_own_keys(r, args[0], 0, 0);
    }
    return args[0].type == ZX_OBJECT ? zx_object_keys(r, args[0])
                                     : object_builtin(r, id, args, n);
  }
  if (id == ZX_BUILTIN_FROM_CHAR_CODE || id == ZX_BUILTIN_FROM_CODE_POINT) {
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_FROM_CHAR_CODE) ||
               ZX_USES_BUILTIN(ZX_BUILTIN_FROM_CODE_POINT));
    if (n > SIZE_MAX / 2) {
      zx_error("string size overflow");
    }
    ZxValue result =
        allocate_heap(r, ZX_STRING, id == ZX_BUILTIN_FROM_CHAR_CODE ? n : 2 * n, true);
    ZxRoots roots = {r->roots, &result, 1};
    r->roots = &roots;
    uint16_t *out = result.heap->text;
    for (size_t i = 0; i < n; i++) {
      double code = property_number(r, args[i]);
      if (id == ZX_BUILTIN_FROM_CODE_POINT &&
          !(code >= 0 && code <= 0x10ffff && trunc(code) == code)) {
        ZxValue message = zx_utf8(r, "invalid Unicode code point");
        zx_throw(r, error_new(r, ZX_BUILTIN_RANGE_ERROR, &message, 1));
      }
      if (id == ZX_BUILTIN_FROM_CHAR_CODE) {
        double wrapped = isfinite(code) ? fmod(trunc(code), 65536) : 0;
        *out++ = (uint16_t)(wrapped < 0 ? wrapped + 65536 : wrapped);
      } else if (code <= 0xffff) {
        *out++ = (uint16_t)code;
      } else {
        uint32_t offset = (uint32_t)code - 0x10000;
        *out++ = 0xd800 + (offset >> 10);
        *out++ = 0xdc00 + (offset & 0x3ff);
      }
    }
    result.heap->length = (size_t)(out - result.heap->text);
    *out = 0;
    r->roots = roots.parent;
    return result;
  }
  if (id == ZX_BUILTIN_LOCAL_TIME) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_LOCAL_TIME);
    if (!n || n > 2 || args[0].type != ZX_NUMBER) {
      zx_error("localTime requires a valid epoch timestamp in seconds");
    }
    struct tm local;
    zx_local_time(args[0].number, &local);
    static const char *const names[] = {"year",   "month",  "day",   "hour",
                                        "minute", "second", "offset"};

    enum { OFFSET = 6, PARTS };

    double parts[PARTS] = {local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
                           local.tm_hour,        local.tm_min,     local.tm_sec};
    if (n == 2 && args[1].type != ZX_VOID) {
      if (named(args[1], "zone")) {
        if (r->zone_name) {
          return r->zone_name(r, args[0].number * 1000);
        }
        char zone[64] = {0};
        zone_label(args[0].number * 1000, &local, zone, sizeof zone);
        return zx_utf8(r, zone);
      }
      for (int i = 0; i < PARTS; i++) {
        if (named(args[1], names[i])) {
          return zx_number(i == OFFSET
                               ? -(double)local_offset(args[0].number, &local) / 60
                               : parts[i]);
        }
      }
      zx_error("localTime has no part of that name");
    }
    parts[OFFSET] = -(double)local_offset(args[0].number, &local) / 60;
    ZxValue keys[PARTS], values[PARTS];
    for (int i = 0; i < PARTS; i++) {
      keys[i] = zx_utf8(r, names[i]);
      values[i] = zx_number(parts[i]);
    }
    return zx_object(r, keys, values, PARTS);
  }
  if (id == ZX_BUILTIN_RANDOM_ID) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_RANDOM_ID);
    if (n) {
      zx_error("randomId takes no arguments");
    }
    unsigned char bytes[16];
    if (!r->random_bytes || !r->random_bytes(r->host, bytes, sizeof bytes)) {
      zx_error("random source is unavailable");
    }
    const char *digits = "0123456789abcdef";
    char result[33];
    for (int i = 0; i < 16; i++) {
      result[i * 2] = digits[bytes[i] >> 4];
      result[i * 2 + 1] = digits[bytes[i] & 15];
    }
    result[32] = 0;
    return zx_utf8(r, result);
  }
  if (id == ZX_BUILTIN_VIEWPORT) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_VIEWPORT);
    if (n) {
      zx_error("viewport takes no arguments");
    }
    if (!r->viewport) {
      zx_error("viewport host is unavailable");
    }
    return r->viewport(r);
  }
  if (id == ZX_BUILTIN_BOUNDS) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_BOUNDS);
    if (n != 1 || args[0].type != ZX_STRING) {
      zx_error("bounds requires an element ID");
    }
    if (!r->bounds) {
      zx_error("bounds host is unavailable");
    }
    char *id = zx_to_utf8(r, args[0]);
    ZxValue box = r->bounds(r, id);
    free(id);
    return box;
  }
  if (id == ZX_BUILTIN_DROPPED) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_DROPPED);
    if (n) {
      zx_error("droppedFiles takes no arguments");
    }
    return r->dropped ? r->dropped(r) : zx_array(r, NULL, 0);
  }
  if (id == ZX_BUILTIN_REQUEST_CLOSE || id == ZX_BUILTIN_CLOSE) {
    if (n) {
      zx_error("window close takes no arguments");
    }
    return zx_boolean(r->window_close && r->window_close(r, id == ZX_BUILTIN_CLOSE));
  }
  if (id == ZX_BUILTIN_MONITOR_BOUNDS) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_MONITOR_BOUNDS);
    if (n) {
      zx_error("monitorBounds takes no arguments");
    }
    return r->monitor_bounds ? r->monitor_bounds(r) : zx_void();
  }
  if (id == ZX_BUILTIN_WINDOW_BOUNDS) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_WINDOW_BOUNDS);
    if (n != 4) {
      zx_error("setWindowBounds requires x, y, width and height");
    }
    for (size_t i = 0; i < n; i++) {
      if (args[i].type != ZX_NUMBER || !isfinite(args[i].number) ||
          args[i].number != trunc(args[i].number) || args[i].number < -32768 ||
          args[i].number > (i < 2 ? 32767 : 65535) || (i >= 2 && args[i].number <= 0)) {
        zx_error("setWindowBounds requires valid integer desktop bounds");
      }
    }
    return zx_boolean(r->window_bounds &&
                      r->window_bounds(r, (int)args[0].number, (int)args[1].number,
                                       (int)args[2].number, (int)args[3].number));
  }
  if (id == ZX_BUILTIN_FOCUS) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_FOCUS);
    if (n < 1 || n > 2 || args[0].type != ZX_STRING ||
        (n == 2 && args[1].type != ZX_NUMBER)) {
      zx_error("focus requires an element ID and optional caret");
    }
    if (!r->focus) {
      zx_error("focus host is unavailable");
    }
    char *id = zx_to_utf8(r, args[0]);
    r->focus(r, id, n == 2 ? (int)args[1].number : 0, n == 2);
    free(id);
    return zx_void();
  }
  if (id == ZX_BUILTIN_UI_CAPABILITIES) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_UI_CAPABILITIES);
    if (n) {
      zx_error("uiCapabilities takes no arguments");
    }
    ZxValue keys[] = {zx_utf8(r, "bounds"), zx_utf8(r, "viewport"),
                      zx_utf8(r, "focus")};
    ZxValue values[] = {zx_boolean(r->bounds != NULL), zx_boolean(r->viewport != NULL),
                        zx_boolean(r->focus != NULL)};
    return zx_object(r, keys, values, 3);
  }
  if (id == ZX_BUILTIN_DOCUMENT) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_DOCUMENT);
    /* A DOM host replaces this binding when attached. Host-free programs
     * must be able to test for a document before touching document APIs. */
    return zx_void();
  }
  if (id == ZX_BUILTIN_QUERY_SELECTOR || id == ZX_BUILTIN_ELEMENT_BY_ID ||
      id == ZX_BUILTIN_DOM_PARSER || id == ZX_BUILTIN_PARSE_HTML_UNSAFE) {
    zx_error("document access requires a DOM host");
  }
  if (id == ZX_BUILTIN_HOST_LOCALE) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_HOST_LOCALE);
    if (n) {
      zx_error("hostLocale takes no arguments");
    }
    const char *locale = r->locale;
    if (!locale) {
      static const char *const names[] = {"LC_ALL", "LC_MESSAGES", "LANG"};
      for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        const char *value = getenv(names[i]);
        if (value && *value) {
          locale = value;
          break;
        }
      }
    }
    return zx_utf8(r, locale ? locale : "");
  }
  zx_error("unknown host function %d", id);
}

static ZxStackChunk *stack_chunk(size_t count, size_t least) {
  size_t capacity = count > least ? count : least;
  if (capacity > (SIZE_MAX - sizeof(ZxStackChunk)) / sizeof(ZxValue)) {
    zx_error("out of memory");
  }
  /* Each frame initializes its own live values, including on chunk reuse.
     Leave unused capacity untouched for programs with shallow stacks. */
  ZxStackChunk *chunk = malloc(sizeof *chunk + capacity * sizeof(ZxValue));
  if (!chunk) {
    zx_error("out of memory");
  }
  *chunk = (ZxStackChunk){.capacity = capacity};
  return chunk;
}

#ifdef ZX_RESUMABLE
/* The values of all the calls of one task or coroutine. */
enum { ZX_STACK_LIMIT = 1 << 20 };
#endif

static ZxValue *stack_room(ZxRuntime *r, size_t count) {
  ZxStackChunk *chunk = r->stack;
  if (chunk->capacity - chunk->used < count) {
    if (!chunk->next || chunk->next->capacity < count) {
      size_t growth = chunk->capacity < 2048 ? chunk->capacity * 2 : 4096;
      ZxStackChunk *fresh = stack_chunk(count, growth);
      /* Later chunks are inactive. Replace an undersized spare so a series
         of gradually larger calls does not retain every earlier buffer. */
      if (chunk->next) {
        fresh->next = chunk->next->next;
        free(chunk->next);
      }
      chunk->next = fresh;
#ifdef ZX_RESUMABLE
      /* Frames that wait take no part of the C stack, so its limit does not count them.
       */
      size_t total = 0;
      for (ZxStackChunk *c = r->stack_base; c; c = c->next) {
        total += c->capacity;
      }
      if (total > ZX_STACK_LIMIT) {
        zx_depth_error(r);
      }
#endif
    }
    chunk = chunk->next;
    chunk->used = 0;
    r->stack = chunk;
  }
  ZxValue *values = &chunk->values[chunk->used];
  chunk->used += count;
  return values;
}

static ZxValue *stack_take(ZxRuntime *r, size_t count) {
  return memset(stack_room(r, count), 0, count * sizeof(ZxValue));
}

void zx_stack_dispose(ZxStackChunk *chunk) {
  while (chunk) {
    ZxStackChunk *next = chunk->next;
    free(chunk);
    chunk = next;
  }
}

static void ensure_stack(ZxRuntime *r, size_t count) {
  if (!r->stack) {
    if (!r->stack_base) {
      /* A loop whose frame ends a chunk takes the next one at every call, so give the
         program itself more than each of its fibers. */
      r->stack_base = stack_chunk(count, r->fibers ? 128 : 1024);
    }
    r->stack = r->stack_base;
    r->stack->used = 0;
  }
}

ZxValue *zx_stack_values(ZxRuntime *r, size_t count) {
  ensure_stack(r, count);
  return stack_take(r, count);
}

ZxValue *zx_stack_room(ZxRuntime *r, size_t count) {
  ensure_stack(r, count);
  return stack_room(r, count);
}

ZxFrame zx_frame(ZxRuntime *r, ZxValue closure, const ZxValue *args, size_t n) {
  ZxFunction *f = &r->program.functions[closure.heap->function];
  zx_ready_function(r, closure.heap->function);
  return zx_native_frame(r, closure, args, n, f->registers);
}

ZxFrame zx_native_frame(ZxRuntime *r, ZxValue closure, const ZxValue *args, size_t n,
                        uint32_t registers) {
  ZxFunction *f = &r->program.functions[closure.heap->function];
  /* A compiled body enters without decoding, but here its locals are counted. */
  zx_ready_function(r, closure.heap->function);
  if (n < f->arity) {
    zx_error("function argument count mismatch");
  }
  if (++r->depth > ZX_CALL_DEPTH || (!zx_stack_fits(r, &f) && !zx_stack_measure(r))) {
    zx_depth_error(r);
  }
  ensure_stack(r, (size_t)registers + f->locals);
  zx_raise_runtime(r);
  ZxFrame frame = {.parent = r->frame,
                   .closure = closure,
                   .nregisters = registers,
                   .nlocals = f->locals,
                   .stack = r->stack,
                   .stack_used = r->stack->used};
  frame.registers = stack_take(r, (size_t)registers + f->locals);
  frame.locals = frame.registers + registers;
#ifdef ZX_RESUMABLE
  zx_frame_begin(r, &frame, args, n);
#endif
  if (f->arity) {
    memcpy(frame.locals, args, f->arity * sizeof *args);
  }
  for (size_t i = 0; i < f->arity; i++) {
    if (!zx_parameter_matches(f->parameters[i], args + i)) {
      zx_error("function argument type mismatch");
    }
  }
  zx_debug_enter(r, &frame, f);
  return frame;
}

ZxValue zx_return(ZxRuntime *r, ZxFrame *f, ZxValue v) {
  zx_leave_frame(r, f);
  return v;
}

ZxValue *zx_register(ZxFrame *f, uint32_t i) {
  return zx_frame_register(f, i);
}

void zx_clear_registers(ZxFrame *frame, uint32_t first, uint32_t count) {
  if (first > frame->nregisters || count > frame->nregisters - first) {
    zx_error("bad register");
  }
  memset(frame->registers + first, 0, count * sizeof(ZxValue));
}

ZxValue zx_local_cell(ZxRuntime *r, ZxFrame *frame, uint32_t index) {
  ZxValue *slot = zx_frame_local_slot(frame, index);
  if (slot->type != ZX_BOXED_LOCAL) {
    *slot = zx_cell(r, *slot);
    slot->type = ZX_BOXED_LOCAL;
  }
  return (ZxValue){ZX_CELL, .heap = slot->heap};
}

ZxValue zx_capture_cell(ZxValue closure, uint32_t index) {
  if (index >= closure.heap->length) {
    zx_error("bad capture");
  }
  return closure.heap->items[index];
}

void zx_local_new(ZxRuntime *r, ZxFrame *frame, uint32_t index, ZxValue value) {
  (void)r;
  *zx_frame_local_slot(frame, index) = value;
}

ZxValue *zx_local(ZxFrame *f, uint32_t i) {
  return zx_frame_local(f, i);
}

ZxValue *zx_capture(ZxFrame *f, uint32_t i) {
  return zx_frame_capture(f, i);
}

ZxValue *zx_global(ZxRuntime *r, uint32_t m, uint32_t i) {
  return zx_module_slot(r, m, i);
}

/* A direct target has no environment. Keep one private closure per target so
   recursive calls and callbacks see a normal, permanently rooted frame owner.
   Runtime-created functions cannot introduce direct edges into the image. */
ZxValue zx_direct_closure(ZxRuntime *r, uint32_t id) {
  if (!r->direct_functions.heap) {
    r->direct_functions = heap(r, ZX_ARRAY, r->program.function_count);
  }
  if (id >= r->direct_functions.heap->length) {
    zx_error("invalid direct call");
  }
  ZxValue *fn = &r->direct_functions.heap->items[id];
  if (!fn->heap) {
    *fn = zx_closure(r, id, NULL, 0);
  }
  return *fn;
}

/* Whether the call that this builtin makes is the last thing it does. */
static int passes_on(int builtin) {
  switch (builtin) {
  case ZX_BUILTIN_PROTECT:
  case ZX_BUILTIN_HANDLE_CALL:
  case ZX_BUILTIN_FIBER_YIELD:
  case ZX_BUILTIN_INVOKE_VALUES:
  case ZX_BUILTIN_CALL_WITH_RECEIVER:
  case ZX_BUILTIN_CALL_THIS:
    return 1;
  default:
    return 0;
  }
}

ZxValue zx_call_builtin(ZxRuntime *r, unsigned id, const ZxValue *args, size_t n) {
  int last = zx_was_last(r);
  return builtin_call(zx_pass_last(r, last && passes_on(id)), id, args, n);
}

ZxValue zx_call_direct(ZxRuntime *r, uint32_t id, const ZxValue *args, size_t n) {
  int last = zx_was_last(r);
  zx_heap_safepoint(r);
  ZxValue closure = zx_direct_closure(r, id);
  return zx_call_values(zx_pass_last(r, last), closure, args, n);
}

ZxValue zx_call(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  ZxValue result = zx_call_values(r, fn, args, n);
  /* Byte strings preserve their raw representation across calls.
     Decoding here destroys arbitrary binary data before the next consumer
     can inspect it. Text decoding belongs at an explicit text boundary. */
  return result;
}

static ZxValue run_closure(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n,
                           ZxFunction *f) {
#if !defined(ZX_NO_INTERPRETER) && !defined(ZIRAN_NATIVE)
  ZxValue result;
  if (r->steps && r->steps->kept && !f->native &&
      __atomic_load_n(&f->body, __ATOMIC_ACQUIRE) &&
      zx_kept_call(r, fn, args, n, &result)) {
    return result;
  }
#endif
  /* A compiled body knows its frame size or decodes the function itself. */
#ifndef ZX_NO_INTERPRETER
  if (f->native == zx_interpret) {
    zx_ready_function(r, fn.heap->function);
  }
#endif
  if (f->native) {
    return f->native(r, fn, args, n);
  }
  zx_ready_function(r, fn.heap->function);
#ifdef ZX_NO_INTERPRETER
  /* A compiler works with program data and native value services. Loading a
   * library for linking must never execute a function from that library. */
  zx_error("cannot execute an image in a compiler-only runtime");
#elif !defined(ZIRAN_NATIVE)
  return zx_interpret(r, fn, args, n);
#else
  /* Installed applications load as portable images. A parent compiled ahead
     of time still interprets such a child; its own functions stay compiled. */
  if (r->interpreted) {
    return zx_interpret(r, fn, args, n);
  }
  zx_error("missing compiled function");
#endif
}

static ZxValue call_closure(ZxRuntime *, ZxValue fn, const ZxValue *args, size_t n);

/* A parameter without an argument is undefined. */
static ZxValue call_with_missing(ZxRuntime *r, ZxValue fn, const ZxValue *args,
                                 size_t n, size_t arity) {
  ZxScratch scratch;
  ZxValue *all = zx_scratch_begin(r, &scratch, arity);
  for (size_t i = 0; i < arity; i++) {
    all[i] = i < n ? args[i] : zx_void();
  }
  ZxValue result = call_closure(r, fn, all, arity);
  zx_scratch_end(r, &scratch);
  return result;
}

static ZxValue call_closure(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  uint32_t index = fn.heap->function;
  ZxFunction *f = &r->program.functions[index];
  if (n < f->arity) {
    return call_with_missing(r, fn, args, n, f->arity);
  }
#ifdef ZIRAN_POSIX_RUNNER
  if (zx_execution_profile) {
    zx_count_entry(r, index, f->native != NULL);
    ZxModuleSpan *span = zx_module_enter(r, index, f->native ? "aot" : "interpreted");
    ZxValue result = run_closure(r, fn, args, n, f);
    zx_module_leave(span);
    return result;
  }
#endif
  return run_closure(r, fn, args, n, f);
}

/* Calls a closure body directly, bypassing the promise gate in
   zx_call_values; async task bodies start here. */
ZxValue zx_closure_body_call(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  return call_closure(r, fn, args, n);
}

ZxValue zx_call_values(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  /* Service handles follow the builtin range. Closures and native functions
     have negative IDs. */
  if (fn.type == ZX_FUNCTION && (unsigned)fn.heap->builtin < ZX_BUILTIN_COUNT) {
    return zx_call_builtin(r, fn.heap->builtin, args, n);
  }
  int last = zx_was_last(r);
  if (fn.type != ZX_FUNCTION) {
    if (fn.type == ZX_USERDATA && fn.heap->userdata_class->call) {
      return fn.heap->userdata_class->call(r, fn, args, n);
    }
    property_error(r, "value is not callable");
  }
#ifndef ZX_NO_ASYNC
  /* A direct async call runs until its first await before returning. */
  if (fn.heap->builtin == ZX_HEAP_CLOSURE &&
      r->program.functions[fn.heap->function].result == ZX_RESULT_ASYNC) {
    return zx_async_start(zx_pass_last(r, last), fn, args, n);
  }
#else
  /* Web builds admit no async functions, so this byte never appears; fail
     loudly if it ever does instead of calling the closure without a task. */
  if (fn.heap->builtin == ZX_HEAP_CLOSURE &&
      r->program.functions[fn.heap->function].result == ZX_RESULT_ASYNC) {
    zx_error("async functions are not available in this build");
  }
#endif
  if (fn.heap->builtin == ZX_VALUE_SERVICE) {
    ZX_ONLY_OPERATION(ZX_OP_VALUE_SERVICE);
    if (n != 1) {
      zx_error("value service requires one request");
    }
    return r->call_value_service ? r->call_value_service(r, fn.heap->items[0], args[0])
                                 : zx_void();
  }
  if (fn.heap->builtin == ZX_BUILTIN_COUNT) {
    ZX_ONLY_OPERATION(ZX_OP_SERVICE);
    if (n != 1 || args[0].type != ZX_STRING) {
      zx_error("service requires one string request");
    }
    ZxValue result =
        r->call_service ? r->call_service(r, fn.heap->items[0], args[0]) : zx_void();
#ifndef ZX_PORTABLE
    if (result.type == ZX_VOID && !r->explicit_services) {
      result = zx_apps_service(r, fn.heap->items[0], args[0]);
    }
#endif
    if (result.type != ZX_STRING && result.type != ZX_VOID) {
      zx_error("service returned a non-string response");
    }
    return result;
  }
  if (fn.heap->builtin == ZX_HEAP_NATIVE) {
    last = last && (native_function_is(r, fn, call_wrapped_function) ||
                    native_function_is(r, fn, call_bound_function));
    return zx_native_call(zx_pass_last(r, last), fn, args, n);
  }
  return zx_call_sync_closure(zx_pass_last(r, last), fn, args, n);
}

/* Callers have already established a synchronous closure. */
ZxValue zx_call_sync_closure(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  return call_closure(r, fn, args, n);
}

static long integer(ZxRuntime *r, ZxValue v) {
  v = zx_number(property_number(r, v));
  if (isnan(v.number)) {
    return 0;
  }
  if (v.number >= (double)LONG_MAX) {
    return LONG_MAX;
  }
  if (v.number <= (double)LONG_MIN) {
    return LONG_MIN;
  }
  return (long)v.number;
}

#include "string_methods.h"
#include "uri.h"

/* Each join converts each member once. Circular references contribute an
 * empty field, while nested arrays use their own comma separator. */
typedef struct JoinPath {
  const ZxHeap *array;
  const struct JoinPath *parent;
} JoinPath;

static size_t array_like_length(ZxRuntime *, ZxValue);
static ZxValue array_like_item(ZxRuntime *, ZxValue, size_t);

static ZxValue join_elements(ZxRuntime *r, ZxValue array, ZxValue separator,
                             const JoinPath *parent) {
  unsigned depth = 0;
  for (const JoinPath *p = parent; p; p = p->parent) {
    if (p->array == array.heap) {
      return zx_utf8(r, "");
    }
    if (++depth > 256) {
      numeric_range_error(r, "array nesting too deep to join");
    }
  }
  JoinPath path = {array.heap, parent};
  size_t count = array_like_length(r, array);
  if (separator.type == ZX_VOID) {
    separator = zx_utf8(r, ",");
  } else {
    separator = zx_text(r, separator);
  }
  if (!count) {
    return zx_utf8(r, "");
  }
  size_t width = separator.heap->length;
  if (width && (count - 1) > ZX_STRING_LIMIT / width) {
    numeric_range_error(r, "invalid string length");
  }
  size_t length = (count - 1) * width;
  ZxValue fields = heap(r, ZX_ARRAY, count);
  ZxValue live[] = {array, separator, fields, zx_void()};
  ZxRoots roots = {r->roots, live, 4};
  r->roots = &roots;
  for (size_t i = 0; i < count; i++) {
    ZxValue value = live[3] = array_like_item(r, array, i);
    if (value.type == ZX_NULL || value.type == ZX_VOID) {
      continue;
    }
    ZxValue text = value.type == ZX_ARRAY ? join_elements(r, value, zx_void(), &path)
                                          : zx_text(r, value);
    if (text.heap->length > ZX_STRING_LIMIT - length) {
      numeric_range_error(r, "invalid string length");
    }
    fields.heap->items[i] = text;
    length += text.heap->length;
  }
  ZxValue result = allocate_heap(r, ZX_STRING, length, true);
  uint16_t *cursor = result.heap->text;
  for (size_t i = 0; i < count; i++) {
    if (i && width) {
      memcpy(cursor, separator.heap->text, width * sizeof *cursor);
      cursor += width;
    }
    ZxHeap *field = fields.heap->items[i].heap;
    if (field) {
      memcpy(cursor, field->text, field->length * sizeof *cursor);
      cursor += field->length;
    }
  }
  r->roots = roots.parent;
  return result;
}

static ZxValue array_join(ZxRuntime *r, ZxValue array, ZxValue separator) {
  return join_elements(r, array, separator, NULL);
}

/* String.raw also accepts ordinary calls with an array-like raw property.
 * Coerce in evaluation order, interleaving only available substitutions. */
static ZxValue string_raw(ZxRuntime *r, const ZxValue *args, size_t n) {
  if (!n || args[0].type == ZX_VOID || args[0].type == ZX_NULL) {
    property_error(r, "String.raw requires a template object");
  }
  ZxValue live[] = {zx_get(r, args[0], zx_utf8(r, "raw")), zx_array(r, NULL, 0)};
  ZxRoots roots = {r->roots, live, 2};
  r->roots = &roots;
  if (live[0].type == ZX_VOID || live[0].type == ZX_NULL) {
    property_error(r, "missing raw template strings");
  }
  ZxValue length = zx_get(r, live[0], zx_utf8(r, "length"));
  double count = floor(property_number(r, length));
  if (count > UINT32_MAX) {
    numeric_range_error(r, "template is too long");
  }
  for (size_t i = 0; i < count; i++) {
    if (i && i < n) {
      ZxValue sub = args[i];
      if (sub.type == ZX_VOID || sub.type == ZX_NULL) {
        sub = zx_text(r, sub);
      }
      zx_set(r, live[1], zx_number(live[1].heap->length), sub);
    }
    ZxValue part = zx_get(r, live[0], zx_number(i));
    zx_set(r, live[1], zx_number(live[1].heap->length), zx_text(r, part));
  }
  ZxValue result = array_join(r, live[1], zx_utf8(r, ""));
  r->roots = roots.parent;
  return result;
}

ZxValue zx_call_this(ZxRuntime *r, ZxValue fn, ZxValue receiver, const ZxValue *args,
                     size_t n) {
  int kept = n && fn.type == ZX_FUNCTION ? table_kept(r, receiver, NULL, fn.heap) : -1;
  if (kept >= 0) {
    return table_apply(r, (unsigned)kept, receiver, args[0],
                       n > 1 ? args[1] : zx_void());
  }
  return native_function_is(r, fn, bound_sequence_call)
             ? call_sequence_method(r, fn, receiver, args, n)
             : invoke_with_receiver(r, fn, receiver, args, n);
}

ZxValue zx_call_receiver(ZxRuntime *r, ZxValue fn, ZxValue receiver,
                         const ZxValue *args, size_t n) {
  return invoke_with_context(r, fn, receiver, args, n, zx_void(), 1);
}

#include "array_methods.h"
#include "collections.h"
#include "iterators.h"
#include "object_ops.h"
#include "reflection.h"
#include "value_tree.h"
#include "realm.h"
#include "shadow_realm.h"
#include "module_import.h"

#include "locale_data.h"

/* Whether PARENT, or one after it that the image names too, holds NAME as a value. Then
 * parent_changes tells when the search can end elsewhere. */
static int shared_method(ZxRuntime *r, ZxValue parent, ZxValue name) {
  while (parent.type == ZX_OBJECT && parent.heap->data) {
    const ObjectIndex *info = parent.heap->data;
    if (!info->shared) {
      return 0;
    }
    if (object_key(r, parent.heap, name, NULL) < parent.heap->length) {
      return !(property_state(r, parent, name).flags & PROP_ACCESSOR);
    }
    parent = parent_record(r, parent);
  }
  return 0;
}

ZxValue zx_kind_method(ZxRuntime *r, ZxValue record, ZxValue name) {
  int kind = instance_kind(record);
  /* A record with data can have a parent of its own. */
  if (!kind || record.heap->data || name.type != ZX_STRING ||
      object_key(r, record.heap, name, NULL) < record.heap->length) {
    return read_member(r, record, property_key(r, name), record, 1);
  }
  size_t slots = sizeof r->kind_methods / sizeof *r->kind_methods;
  size_t at = ((size_t)kind ^ (uintptr_t)name.heap >> 5) % slots;
  struct ZxKindMethod *known = &r->kind_methods[at];
  if (known->kind == kind && known->name == name.heap &&
      known->changes == r->parent_changes && known->parents == r->prototypes.heap) {
    return known->method;
  }
  ZxValue method = read_member(r, record, name, record, 1);
  if (r->prototypes.type == ZX_ARRAY && shared_method(r, *parent_slot(r, kind), name)) {
    *known = (struct ZxKindMethod){r->prototypes.heap, name.heap, r->parent_changes,
                                   method, kind};
  }
  return method;
}

ZxValue zx_receiver_body(ZxRuntime *r, ZxValue fn) {
  if (!native_function_is(r, fn, call_wrapped_function)) {
    return zx_void();
  }
  const ZxValue *saved = fn.heap->items;
  return saved[1].type == ZX_NUMBER && saved[1].number == 1 && !zx_truth(saved[2])
             ? saved[0]
             : zx_void();
}

ZxValue zx_known_method(ZxRuntime *r, ZxValue record, ZxValue name) {
  int kind = instance_kind(record);
  if (!kind || record.heap->data ||
      object_key(r, record.heap, name, NULL) < record.heap->length) {
    return zx_void();
  }
  size_t slots = sizeof r->kind_methods / sizeof *r->kind_methods;
  size_t at = ((size_t)kind ^ (uintptr_t)name.heap >> 5) % slots;
  const struct ZxKindMethod *known = &r->kind_methods[at];
  return known->kind == kind && known->name == name.heap &&
                 known->changes == r->parent_changes &&
                 known->parents == r->prototypes.heap
             ? zx_receiver_body(r, known->method)
             : zx_void();
}

/* Calls BODY, whose first parameter is the receiver. It can change what ARGS views. */
static ZxValue call_receiver_body(ZxRuntime *r, int last, ZxValue body,
                                  ZxValue receiver, const ZxValue *args, size_t n) {
  ZxValue values[4] = {receiver};
  for (size_t i = 0; i < n; i++) {
    values[i + 1] = args[i];
  }
  ZxRoots roots = {r->roots, values, n + 1};
  r->roots = &roots;
  ZxValue result = zx_call(zx_pass_last(r, last), body, values, n + 1);
  r->roots = roots.parent;
  return result;
}

ZxValue zx_method(ZxRuntime *r, ZxValue v, ZxValue name, const ZxValue *args,
                  size_t n) {
  int last = zx_was_last(r);
  if (v.type == ZX_OBJECT) {
    ZxValue method = zx_kind_method(r, v, name);
    if (method.type == ZX_FUNCTION) {
      ZxValue body = zx_receiver_body(r, method);
      if (body.type == ZX_FUNCTION && n < 4 &&
          r->program.functions[body.heap->function].arity == n + 1) {
        return call_receiver_body(r, last, body, v, args, n);
      }
      /* Only a wrapped function uses its receiver. */
      return method.heap->builtin == ZX_HEAP_CLOSURE
                 ? zx_call(zx_pass_last(r, last), method, args, n)
                 : invoke_with_receiver(zx_pass_last(r, last), method, v, args, n);
    }
    property_error(r, "object method must be callable");
  }
  const ZxMethodEntry *entry = method_find(r, value_kind(v), name);
  if (entry) {
    /* Sparse entries share storage with named fields. Only an override or
     * an explicit parent can displace a registered method on this list. */
    if ((v.type == ZX_ARRAY &&
         (v.heap->array_prototype ||
          (v.heap->data && (explicit_parent(r, v).type != ZX_VOID ||
                            own_field(r, array_fields(r, v, 0), name))))) ||
        (v.type == ZX_USERDATA &&
         (typed_array_object(v) ? view_overrides(r, v, name) : table_overrides(v))) ||
        !method_in_place(r, entry)) {
      ZxValue method = zx_get(r, v, name);
      if (!method_intrinsic(r, method, entry)) {
        return invoke_with_receiver(zx_pass_last(r, last), method, v, args, n);
      }
    } else if (v.type == ZX_STRING) {
      r->texts.methods |= text_direct(entry->core);
      if (entry->core >= CORE_TEXT_INDEX && entry->core <= CORE_TEXT_ENDS) {
        r->texts.searches |= 1u << (entry->core - CORE_TEXT_INDEX);
      }
    } else if (v.type == ZX_USERDATA) {
      table_keep(r, v, entry, name.heap);
    }
    return method_apply(r, entry, v, args, n);
  }
  return zx_method_intrinsic(r, v, name, args, n);
}

/* The items of an array for the operation of BIT, which compiled code then does in
 * place, with room for one more, or NULL where a program can see more of it than its
 * result. */
ZxValue *zx_list_room(ZxRuntime *r, ZxHeap *list, ZxHeap *name, uint32_t bit) {
  if (list->builtin || list->data || list->array_prototype ||
      list->length >= INT32_MAX) {
    return NULL;
  }
  if (!(r->texts.methods & bit)) {
    if (!plain_array_chain(r)) {
      return NULL;
    }
    if (bit != ZX_LIST_APPEND) {
      const ZxMethodEntry *entry =
          method_find(r, value_kind((ZxValue){.type = ZX_ARRAY, .heap = list}),
                      (ZxValue){.type = ZX_STRING, .heap = name});
      if (!entry ||
          entry->core != (bit == ZX_LIST_PUSH ? CORE_ARRAY_PUSH : CORE_ARRAY_POP) ||
          !method_in_place(r, entry)) {
        return NULL;
      }
    }
    ZxValue parent = known_prototype(r, PARENT_LIST);
    if (parent.type == ZX_ARRAY) {
      /* Every change of the parent counts from now on. */
      object_info(r, array_fields(r, parent, 1))->shared = 1;
    }
    r->texts.methods |= bit;
  }
  if (bit != ZX_LIST_POP) {
    zx_reserve_values(r, list, list->length + 1);
  }
  return list->items;
}

/* Borrowed intrinsic functions bypass a later replacement of their name. */
static ZxValue zx_method_intrinsic(ZxRuntime *r, ZxValue v, ZxValue name,
                                   const ZxValue *args, size_t n) {
  /* A method on Object.prototype, which a language module defines. */
  ZxValue root =
      sequence_method_name(r, v, name) ? zx_void() : known_prototype(r, PARENT_RECORD);
  if (root.type == ZX_OBJECT && own_field(r, root, name)) {
    ZxValue method = zx_get(r, v, name);
    if (method.type != ZX_FUNCTION) {
      property_error(r, "object method must be callable");
    }
    return invoke_with_receiver(r, method, v, args, n);
  }
  if (v.type == ZX_OBJECT || v.type == ZX_ARRAY || v.type == ZX_NUMBER ||
      v.type == ZX_BOOLEAN || v.type == ZX_STRING || v.type == ZX_USERDATA ||
      v.type == ZX_PROMISE || v.type == ZX_FUNCTION) {
    ZxValue method = zx_get(r, v, name);
    if (method.type == ZX_FUNCTION && !sequence_method_name(r, v, name)) {
      return invoke_with_receiver(r, method, v, args, n);
    }
  }
  property_error(r, "unsupported method");
}

#include "tracing.h"

static void trace_pending(ZxRuntime *r, Tracer *t, ZxValue *cleanup) {
  Collection *weak_collections = NULL;
  do {
    while (t->chain) {
      ZxHeap *heap = trace_next(t);
      if (heap->type == ZX_USERDATA && heap->userdata_class->trace) {
        heap->userdata_class->trace(heap->data, mark);
        if (heap->userdata_class->trace == collection_trace) {
          Collection *c = heap->data;
          if (c->kind >= ZX_BUILTIN_WEAK_MAP) {
            c->weak_next = weak_collections;
            weak_collections = c;
          }
        }
      }
#ifdef ZX_TRACE_HELPERS
      if (!t->crew) {
        t->seen += heap->type == ZX_ARRAY ? heap->length : 0;
        if (t->seen >= TRACE_ALONE) {
          trace_call(r, t);
          t->seen = 0;
        }
      }
#endif
      trace_heap(r, t, heap);
#ifdef ZX_TRACE_HELPERS
      if (t->crew && t->seen % 32 == 0 && t->chain) {
        trace_give(t);
      }
#endif
    }
#ifdef ZX_TRACE_HELPERS
    if (t->crew && trace_wait(r, t)) {
      continue;
    }
#endif
    collection_mark_values(weak_collections, mark);
    if (!t->chain) {
      break;
    }
  } while (1);
#ifdef ZX_TRACE_HELPERS
  trace_dismiss(t);
#endif
  collection_clear_weak(r, weak_collections, cleanup);
}

/* The most bytes that live values can add to the budget until the next collection. */
enum { ZX_ALLOWANCE = 16 * 1024 * 1024 };

/* Prepares a live value for the next collection. Returns ALLOWANCE plus a part of the
   storage outside the value's header. */
static size_t survive(ZxRuntime *r, ZxHeap *h, size_t allowance) {
  if (allowance < ZX_ALLOWANCE) {
    size_t extra = 0;
    if (h->type == ZX_ARRAY) {
      extra = h->length * sizeof(ZxValue) / 4;
    } else if (h->type == ZX_STRING) {
      ZxHeap *owner = h->room ? h->room->owner : NULL;
      size_t units = !owner ? h->length : owner == h ? h->room->capacity : 0;
      extra = units * sizeof(uint16_t) / 4;
    } else if (h->type == ZX_OBJECT) {
      extra = h->length * (shared_names(h) ? 1 : 2) * sizeof(ZxValue) / 4;
    } else if (h->type == ZX_USERDATA && h->userdata_class == &buffer_class) {
      NumericBuffer *buffer = h->data;
      if (!buffer->detached && !buffer->linear) {
        extra = buffer->size / 2;
      }
    }
    allowance += extra < ZX_ALLOWANCE - allowance ? extra : ZX_ALLOWANCE - allowance;
  }
  if (h->type == ZX_STRING && h->builtin == ZX_HEAP_BYTES && intern_length(h->length)) {
    unsigned index = byte_slot(NULL, h->text, h->length, NULL, 0);
    r->interned_bytes[index].survivor = h;
  }
  h->mark = NULL;
  return allowance;
}

/* A step looks at about SWEEP_STEP places of values and follows SWEEP_BYTES of new
   values, so the memory of dead values cannot grow with the program. The first step
   comes at once and finishes a small heap. */
enum { SWEEP_STEP = 4096, SWEEP_FIRST = 4 * SWEEP_STEP, SWEEP_BYTES = 16 * 1024 };

static void collection_stage(ZxRuntime *r, int stage) {
  if (r->collecting) {
    r->collecting(r, stage);
  }
}

/* Frees the values of PAGE without a mark. Returns how many places it looked at. */
static size_t sweep_page(ZxRuntime *r, ZxHeapPage *page) {
  size_t allowance = r->sweep.allowance, looked = ZX_PAGE_WORDS;
  ZxHeapPool *pool = r->heap_pool;
  unsigned live = 0;
  /* Runs have returned their unused slots. If every allocated slot was
     traced in place, there are no links to clear or dead values to free. */
  if (page->traced && page->traced == page->live && !page->owns) {
    live = page->traced;
    size_t extra = page->fields * sizeof(ZxValue) / 4;
    allowance += extra < ZX_ALLOWANCE - allowance ? extra : ZX_ALLOWANCE - allowance;
  } else {
    unsigned marked = 0;
    for (int i = 0; i < ZX_PAGE_WORDS; i++) {
      marked |= page->marked[i];
    }
    if (marked || page->owns) {
      int owns = 0;
      looked += page->used;
      for (unsigned i = 0; i < page->used; i++) {
        ZxHeap *h = zx_page_slot(page, i);
        if (zx_page_has(page->marked, zx_page_bit(page, h))) {
          allowance = survive(r, h, allowance);
          owns |= page->owns && owns_memory(h);
          live++;
        } else if (page->owns && h->type) {
          release_contents(h);
          h->type = 0;
        }
      }
      page->owns = owns;
    }
  }
  r->sweep.allowance = allowance;
  page->traced = page->fields = 0;
  r->heap_count -= page->live - live;
  page->live = live;
  page->next = NULL;
  page->prev = NULL;
  if (!live) {
    if (pool->spares < ZX_SPARE_PAGES) {
      page->next_page = pool->spare;
      pool->spare = page;
      pool->spares++;
    } else {
      free(page);
    }
    return looked;
  }
  zx_page_keep_marks(page);
  page->free = live == page->count ? page->count : zx_page_free(page, 0);
  if (live < page->count) {
    zx_page_add(pool, page);
  }
  page->next_page = pool->pages;
  pool->pages = page;
  return looked;
}

/* Mark immutable image text in small slices between sweeps. No mutable
   value can move behind the cursor. All other roots and weak edges are
   traced together as before. A forced collection takes the remaining suffix. */
enum { LITERAL_STEP = 1024, LITERAL_MIN = 4096 };

static void schedule_literals(ZxRuntime *r) {
  size_t limit = r->literals.limit;
  if (r->literals.count >= LITERAL_MIN && r->literals.marked < r->literals.count &&
      r->heap_count < limit && limit - r->heap_count > LITERAL_STEP) {
    limit = r->heap_count + LITERAL_STEP;
  }
  r->next_collection = limit;
}

static void mark_literals(ZxRuntime *r) {
  uint32_t at = r->literals.marked, left = r->literals.count - at;
  uint32_t count = left < LITERAL_STEP ? left : LITERAL_STEP;
  Tracer tracer = {0};
  collection_stage(r, 0);
  mark_values(&tracer, r->program.strings + at, count);
  r->literals.marked += count;
  schedule_literals(r);
  collection_stage(r, 1);
}

/* The limits that make the next safepoint call the collector. */
static void collection_limits(ZxRuntime *r) {
  if (r->collection_paused) {
    r->next_collection = SIZE_MAX;
    r->next_collection_bytes = 0;
    return;
  }
  if (r->sweep.active) {
    r->next_collection = SIZE_MAX;
    r->next_collection_bytes = r->allocation_bytes + SWEEP_BYTES;
    return;
  }
  /* Count each backing buffer once, independently of how many views share it.
     Keep the count threshold proportional even when bytes are the tighter limit. */
  size_t allowance = r->sweep.allowance;
  uint64_t live_bytes = (uint64_t)r->heap_count * sizeof(ZxHeap) + allowance;
  r->next_collection_bytes =
      zx_collection_budget(live_bytes, r->allocation_bytes, SIZE_MAX);
  uint64_t widened_count =
      (uint64_t)r->heap_count * 4 + 4096 + allowance / sizeof(ZxHeap);
  r->literals.limit =
      widened_count > (uint64_t)SIZE_MAX ? SIZE_MAX : (size_t)widened_count;
  schedule_literals(r);
}

/* Frees values without a mark until it has looked at PLACES. Each value leaves the
   list first, because a finalizer may run anything. */
static void sweep(ZxRuntime *r, size_t places) {
  if (!r->sweep.active) {
    return;
  }
  collection_stage(r, 0);
  size_t looked = 0;
  for (ZxHeap *h; looked < places && (h = r->sweep.blocks); looked += 8) {
    r->sweep.blocks = h->next;
    if (h->mark) {
      r->sweep.allowance = survive(r, h, r->sweep.allowance);
      h->next = r->heap;
      r->heap = h;
    } else {
      r->heap_count--;
      release(r, h);
    }
  }
  for (ZxHeapPage *page; looked < places && (page = r->sweep.pages);) {
    r->sweep.pages = page->next_page;
    looked += sweep_page(r, page);
  }
  r->sweep.active = r->sweep.blocks || r->sweep.pages;
  if (!r->sweep.active) {
    r->sweep.kept = r->heap_count;
  }
  collection_limits(r);
  collection_stage(r, 2);
}

/* Marks what is alive and frees the rest until it has looked at PLACES. */
static void collect(ZxRuntime *r, size_t places) {
#ifdef ZIRAN_POSIX_RUNNER
  ZxHeapProfile *profile = zx_heap_profile;
  int measuring = profile && profile->runtime == r;
  uint64_t start = measuring ? zx_profile_now() : 0;
#endif
  /* The marks of the last collection say what it has yet to free. */
  sweep(r, SIZE_MAX);
  collection_stage(r, 0);
  Tracer tracer = {0}, *outer = tracing, *t = &tracer;
  tracing = t;
#ifdef ZX_TRACE_HELPERS
  TraceCrew crew;
  tracer.room = &crew;
  if (r->sweep.kept >= TRACE_ALONE) {
    trace_call(r, t);
  }
#endif
  r->names_round++;
  r->texts.round++;
  uint32_t first = r->literals.marked;
  r->literals.marked = 0;
  if (first < r->program.string_count) {
    trace_shared(r, t, r->program.strings + first, r->program.string_count - first);
  }
  for (uint32_t i = 0; i < r->program.resource_count; i++) {
    mark(r->program.resources[i].value);
  }
  for (uint32_t m = 0; m < r->program.module_count; m++) {
    mark_values(t, r->program.modules[m].globals, r->program.modules[m].slots);
  }
  for (size_t i = 0; i < sizeof r->texts.letters / sizeof *r->texts.letters; i++) {
    mark((ZxValue){ZX_STRING, .heap = r->texts.letters[i]});
  }
  mark(r->root);
  mark(r->retained);
  mark(r->styles);
  mark(r->prototypes);
  mark(r->chosen_parents);
  memset(r->kind_methods, 0, sizeof r->kind_methods);
  memset(r->free_keys, 0, sizeof r->free_keys);
  memset(r->free_layouts, 0, sizeof r->free_layouts);
  methods_mark(r, mark);
  mark(r->active_realm);
  mark(r->symbol_registry);
  mark(r->describers);
  mark(r->thrown);
  mark(r->well_known_symbols);
#ifndef ZX_NO_ASYNC
  zx_fiber_values_mark(mark);
#endif
  mark(r->atomics);
  mark(r->atomic_waiters);
  mark_values(t, r->builtins, ZX_BUILTIN_COUNT);
  zx_memory_mark(&r->memory, mark);
  zx_natives_mark(r, mark);
  mark(r->empty_pack);
  mark(r->direct_functions);
#ifndef ZX_NO_ASYNC
  if (r->async) {
    zx_async_mark(r, mark);
  }
#endif
  for (ZxFrame *f = r->frame; f; f = f->parent) {
    mark(f->closure);
    mark_values(t, f->locals, f->nlocals);
    mark_values(t, f->registers, f->nregisters);
#ifdef ZX_RESUMABLE
    mark(f->copied);
#endif
  }
  for (ZxRoots *roots = r->roots; roots; roots = roots->parent) {
    mark_values(t, roots->values, roots->count);
  }
  ZxValue cleanup = zx_void();
  trace_pending(r, t, &cleanup);
  if (cleanup.heap) {
    zx_heap_mark(cleanup.heap, cleanup.heap);
  }
  tracing = outer;
  memset(r->interned_bytes, 0, sizeof r->interned_bytes);
  memset(r->short_ascii, 0, sizeof r->short_ascii);
  /* Following weak references may have made values, so not earlier. */
  zx_runs_end(r);
#ifdef ZIRAN_POSIX_RUNNER
  if (measuring) {
    zx_profile_allocations(profile, r);
  }
#endif
  sweep_names(r);
  /* New values go to new pages until a step has looked at the old ones. */
  r->sweep.blocks = r->heap;
  r->heap = NULL;
  ZxHeapPool *pool = r->heap_pool;
  if (pool) {
    r->sweep.pages = pool->pages;
    pool->pages = NULL;
    memset(pool->available, 0, sizeof pool->available);
  }
  r->sweep.allowance = 0;
  r->sweep.active = 1;
  r->allocation_bytes = 0;
  collection_stage(r, 1);
  sweep(r, places);
#ifdef ZIRAN_POSIX_RUNNER
  if (measuring) {
    uint64_t elapsed = zx_profile_now() - start;
    profile->live = r->heap_count;
    profile->collections++;
    profile->pause += elapsed;
    if (elapsed > profile->max_pause) {
      profile->max_pause = elapsed;
    }
  }
#endif
  ZxRoots cleanup_root = {r->roots, &cleanup, 1};
  r->roots = &cleanup_root;
  collection_cleanup(r, cleanup);
  r->roots = cleanup_root.parent;
}

void zx_collect(ZxRuntime *r) {
  collect(r, SIZE_MAX);
}

void zx_collect_step(ZxRuntime *r) {
  /* A limit of 0 asks for a new collection. */
  if (r->sweep.active && r->next_collection) {
    sweep(r, SWEEP_STEP);
  } else if (r->next_collection && r->heap_count > r->next_collection &&
             r->heap_count <= r->literals.limit &&
             r->literals.marked < r->literals.count &&
             r->allocation_bytes < r->next_collection_bytes) {
    mark_literals(r);
  } else {
    collect(r, SWEEP_FIRST);
  }
}

void zx_collect_rest(ZxRuntime *r) {
  sweep(r, SIZE_MAX);
}

void zx_safepoint(ZxRuntime *r) {
  zx_heap_safepoint(r);
}

void zx_release_operands(ZxFunction *f, uint32_t first, uint32_t end) {
  if (f->packed_operands) {
    return;
  }
  for (uint32_t j = first; j < end; j++) {
    free(f->code[j].args);
  }
}

void zx_dispose_function(ZxFunction *f) {
  zx_release_operands(f, 0, f->length);
  free(f->code);
  free(f->code_lines);
  free(f->debug_info);
  free(f->debug_scope);
  if (!f->shared_signature) {
    free(f->parameters);
    free(f->signature);
  }
  free(f->types);
}

void zx_clear_trace_sites(ZxRuntime *r) {
  for (size_t i = 0; i < sizeof r->trace_sites / sizeof *r->trace_sites; i++) {
#ifdef ZX_TRACE_LLVM
    zx_jit_retire(r, i);
#endif
    free(r->trace_sites[i]);
    r->trace_sites[i] = NULL;
  }
}

static void drop_blocks(ZxHeap *h) {
  for (ZxHeap *next; h; h = next) {
    next = h->next;
    release(NULL, h);
  }
}

static void drop_pages(ZxHeapPage *page) {
  for (ZxHeapPage *next; page; page = next) {
    next = page->next_page;
    for (unsigned i = 0; page->owns && i < page->used; i++) {
      ZxHeap *h = zx_page_slot(page, i);
      if (h->type) {
        release_contents(h);
      }
    }
    free(page);
  }
}

/* Ends what runs outside the values of the program. */
static void close_hosts(ZxRuntime *r) {
#ifndef ZX_NO_ASYNC
  zx_async_dispose(r);
#endif
  if (r->close_services) {
    r->close_services(r);
  }
  if (r->close_data) {
    r->close_data(r);
  }
#ifndef ZX_PORTABLE
  if (r->apps_host || r->live_app) {
    zx_apps_dispose(r);
  }
#endif
  if (r->close_locale) {
    r->close_locale(r);
  }
}

void zx_dispose(ZxRuntime *r) {
  close_hosts(r);
  zx_clear_trace_sites(r);
  for (uint32_t i = 0; i < r->program.function_count; i++) {
    zx_dispose_function(&r->program.functions[i]);
  }
  free(r->methods);
  free(r->program.functions);
  for (uint32_t i = 0; i < r->program.module_count; i++) {
    free(r->program.modules[i].exports);
    free(r->program.modules[i].globals);
    free(r->program.modules[i].types);
  }
  free(r->program.modules);
  free(r->program.descriptors);
  free(r->program.descriptor_strings);
  for (uint32_t i = 0; i < r->program.parent_count; i++) {
    free(r->program.parents[i].names);
  }
  free(r->program.parents);
  free(r->program.parent_index);
  free(r->program.strings);
  for (uint32_t i = 0; i < r->program.resource_count; i++) {
    free(r->program.resources[i].mime);
    if (i >= r->program.borrowed_resources) {
      free(r->program.resources[i].bytes);
    }
  }
  free(r->program.resources);
  /* Release the resident image mapping and the retained decode tables. */
  zx_image_release(&r->program);
  drop_blocks(r->heap);
  drop_blocks(r->sweep.blocks);
  zx_runs_end(r);
  ZxHeapPool *pool = r->heap_pool;
  drop_pages(pool ? pool->pages : NULL);
  drop_pages(r->sweep.pages);
  for (ZxHeapPage *page = pool ? pool->spare : NULL, *next; page; page = next) {
    next = page->next_page;
    free(page);
  }
  for (ZxNames *names = r->names, *next; names; names = next) {
    next = names->next;
    free(names);
  }
  zx_memory_dispose(&r->memory);
  free(r->numbered);
  r->numbered = NULL;
  zx_heap_drop(r->spare_string);
  free(r->heap_pool);
  zx_natives_dispose(r);
  zx_stack_dispose(r->stack_base);
  zx_steps_dispose(r);
  memset(r, 0, sizeof *r);
}

#if defined(__SANITIZE_ADDRESS__) || defined(__has_feature)
#if defined(__SANITIZE_ADDRESS__) || __has_feature(address_sanitizer)
#define ZX_CHECKS_LEAKS
#endif
#endif

#ifndef ZX_CHECKS_LEAKS
/* Closes the host's object that H can hold, and leaves the rest as it is. */
static void finish_value(ZxHeap *h) {
  if (h->type == ZX_USERDATA && h->userdata_class->finalize && h->data) {
    h->userdata_class->finalize(h->data);
  }
}

static void finish_pages(ZxHeapPage *page) {
  for (; page; page = page->next_page) {
    for (unsigned i = 0; page->owns && i < page->used; i++) {
      finish_value(zx_page_slot(page, i));
    }
  }
}
#endif

void zx_finish(ZxRuntime *r) {
#ifdef ZX_CHECKS_LEAKS
  zx_dispose(r);
#else
  close_hosts(r);
  for (ZxHeap *h = r->heap; h; h = h->next) {
    finish_value(h);
  }
  for (ZxHeap *h = r->sweep.blocks; h; h = h->next) {
    finish_value(h);
  }
  zx_runs_end(r); /* The blocks that no value has taken yet get their empty heads. */
  finish_pages(r->heap_pool ? r->heap_pool->pages : NULL);
  finish_pages(r->sweep.pages);
#endif
}

/* Protocol arrays carry [tag, value, mark]; 5 means a caught value. */
#define ZX_TRY_MARK 0x7A595452u

#ifdef ZX_NO_ASYNC
/* Web builds admit no await expressions, so this instruction never runs; it
   exists so the opcode table links without the async runtime. */
ZxValue zx_await_unavailable(ZxRuntime *r, ZxValue value) {
  (void)r;
  (void)value;
  zx_error("await needs the native runtime");
}
#endif

/* Spread entries carry a trailing kind. False stores one item, true expands
   an array, and undefined leaves a hole. Object entries additionally
   name their key, which is empty for spread entries. */

/* Lowered TypeScript generators expose next() without an iterator method.
   Spread accepts them as for...of does; other values open as iterables. */
static ZxValue spread_open(ZxRuntime *r, ZxValue value) {
  if (!proxy_object(value)) {
    return iterator_open(r, value, 1);
  }
  ZxRoots roots = {r->roots, &value, 1};
  r->roots = &roots;
  ZxValue open = well_known_get(r, value, "iterator");
  if (!(open.type == ZX_VOID && parentless_items(r, &value)) &&
      ((open.type != ZX_VOID && open.type != ZX_NULL) ||
       read_field(r, value, "next").type != ZX_FUNCTION)) {
    value = iterator_invoke(r, value, open);
  }
  ZxValue result = iterator_direct(r, value);
  r->roots = roots.parent;
  return result;
}

/* Spread expands any iterable. Arrays and strings take the direct path. Any
   other expanded value is first collected through its iterator, which throws
   a TypeError when the value is not iterable. Returns the replacement
   entries, rooted by the caller, or void when no entry needed collecting. */
static ZxValue spread_iterables(ZxRuntime *r, const ZxValue **entries, size_t count) {
  ZxValue copy = zx_void();
  for (size_t i = 0; i + 1 < count; i += 2) {
    const ZxValue *at = *entries;
    if (!zx_truth(at[i + 1]) || at[i].type == ZX_ARRAY || at[i].type == ZX_STRING) {
      continue;
    }
    if (copy.type == ZX_VOID) {
      copy = zx_array(r, at, count);
      *entries = copy.heap->items;
    }
    ZxValue live[] = {copy, zx_void(), zx_array(r, NULL, 0), zx_void()};
    ZxRoots roots = {r->roots, live, 4};
    r->roots = &roots;
    live[1] = spread_open(r, copy.heap->items[i]);
    while (iterator_read(r, live[1], &live[3])) {
      zx_set(r, live[2], zx_number(live[2].heap->length), live[3]);
    }
    copy.heap->items[i] = live[2];
    *entries = copy.heap->items;
    r->roots = roots.parent;
  }
  return copy;
}

static size_t spread_count(ZxRuntime *r, const ZxValue *entries, size_t count) {
  if (count % 2) {
    zx_error("invalid spread operands");
  }
  size_t total = 0;
  for (size_t i = 0; i < count; i += 2) {
    size_t n = 1;
    if (zx_truth(entries[i + 1])) {
      if (entries[i].type == ZX_STRING) {
        const ZxHeap *s = entries[i].heap;
        n = 0;
        for (size_t j = 0; j < s->length; n++) {
          j += zx_text_pair_at(s->text, s->length, j) ? 2 : 1;
        }
      } else if (entries[i].type == ZX_ARRAY) {
        n = entries[i].heap->length;
      } else {
        property_error(r, "spread requires an iterable");
      }
    }
    if (n > SIZE_MAX / sizeof(ZxValue) - total) {
      zx_error("spread size overflow");
    }
    total += n;
  }
  return total;
}

static void spread_into(ZxRuntime *r, ZxValue *out, const ZxValue *entries,
                        size_t count) {
  for (size_t i = 0; i < count; i += 2) {
    if (zx_truth(entries[i + 1]) && entries[i].type == ZX_STRING) {
      const ZxHeap *s = entries[i].heap;
      for (size_t j = 0; j < s->length;) {
        size_t width = zx_text_pair_at(s->text, s->length, j) ? 2 : 1;
        *out++ = string_span(r, s->text + j, width);
        j += width;
      }
    } else if (zx_truth(entries[i + 1])) {
      const ZxHeap *array = entries[i].heap;
      for (size_t j = 0; j < array->length; j++) {
        *out++ = array_item(array, j);
      }
    } else {
      *out++ = entries[i + 1].type == ZX_VOID ? array_hole() : entries[i];
    }
  }
}

ZxValue zx_spread_array(ZxRuntime *r, const ZxValue *entries, size_t count) {
  /* A single array spread already has its final length. This includes the
     fresh argument array a bound C callback receives. Copy by value so the
     array is independent, holes become undefined and pack tags stay private. */
  if (count == 2 && entries[0].type == ZX_ARRAY && zx_truth(entries[1])) {
    const ZxHeap *source = entries[0].heap;
    ZxValue result = heap(r, ZX_ARRAY, source->length);
    for (size_t i = 0; i < source->length; i++) {
      result.heap->items[i] = array_item(source, i);
    }
    return result;
  }
  ZxValue live[] = {spread_iterables(r, &entries, count), zx_void()};
  ZxRoots roots = {r->roots, live, 2};
  r->roots = &roots;
  live[1] = heap(r, ZX_ARRAY, spread_count(r, entries, count));
  spread_into(r, live[1].heap->items, entries, count);
  r->roots = roots.parent;
  return live[1];
}

ZxValue zx_spread_object(ZxRuntime *r, const ZxValue *entries, size_t count) {
  ZxValue out = zx_object(r, NULL, NULL, 0);
  ZxRoots roots = {r->roots, &out, 1};
  r->roots = &roots;
  for (size_t i = 0; i + 2 < count; i += 3) {
    /* All entries define own data properties on a fresh literal. Bypass
     * inherited setters, including Object.prototype.__proto__. */
    if (!zx_truth(entries[i])) {
      put_field(r, out, property_key(r, entries[i + 1]), entries[i + 2]);
      continue;
    }
    ZxValue source = entries[i + 1];
    if (source.type == ZX_VOID || source.type == ZX_NULL) {
      continue;
    }
    /* CopyDataProperties snapshots the keys, but each descriptor and value
     * is read in turn. Earlier getters may delete or hide later properties. */
    ZxValue keys = all_keys(r, source);
    ZxRoots spread = {r->roots, &keys, 1};
    r->roots = &spread;
    for (size_t j = 0; j < keys.heap->length; j++) {
      ZxValue key = keys.heap->items[j];
      if (enumerable_own(r, source, key)) {
        size_t index;
        ZxValue lookup =
            as_view(source) && array_key(key, &index) ? zx_number(index) : key;
        put_field(r, out, key, zx_get(r, source, lookup));
      }
    }
    r->roots = spread.parent;
  }
  r->roots = roots.parent;
  return out;
}

static ZxValue invoke_spread(ZxRuntime *r, ZxValue target, const ZxValue *method,
                             const ZxValue *entries, size_t count) {
  int last = zx_was_last(r);
  ZxValue collected = spread_iterables(r, &entries, count);
  ZxRoots kept = {r->roots, &collected, 1};
  r->roots = &kept;
  size_t n = spread_count(r, entries, count);
  /* Missing closure parameters are the zeroed (void) slots at the end. */
  if (!method && target.type == ZX_FUNCTION &&
      target.heap->builtin == ZX_HEAP_CLOSURE) {
    size_t arity = r->program.functions[target.heap->function].arity;
    if (n < arity) {
      n = arity;
    }
  }
  ZxScratch scratch;
  ZxValue *args = zx_scratch_begin(r, &scratch, n);
  spread_into(r, args, entries, count);
  (void)zx_pass_last(r, last);
  ZxValue result = method ? zx_method(r, target, *method, args, n)
                          : zx_call_values(r, target, args, n);
  /* The argument vector is rooted above the collected iterables. Unwind
   * in reverse order so callbacks see both and neither outlives this call. */
  zx_scratch_end(r, &scratch);
  r->roots = kept.parent;
  return result;
}

ZxValue zx_call_spread(ZxRuntime *r, ZxValue fn, const ZxValue *entries, size_t count) {
  return invoke_spread(r, fn, NULL, entries, count);
}

ZxValue zx_method_spread(ZxRuntime *r, ZxValue object, ZxValue name,
                         const ZxValue *entries, size_t count) {
  return invoke_spread(r, object, &name, entries, count);
}

/* try/catch/finally. BODY, CATCHER and FINISHER are zero-argument closures;
   the catcher receives the thrown value. The result is a [tag, value, mark]
   protocol array: 0 the body value, 5 the catcher value, and 2 return, 3 break
   and 4 continue transfers that cross the try boundary. An error that remains
   after the finisher is thrown; one from the finisher replaces any outcome
   before it. */

static int transfer(ZxValue array) {
  return array.type == ZX_ARRAY && array.heap->length == 3 &&
         array.heap->items[2].type == ZX_NUMBER &&
         array.heap->items[2].number == (double)ZX_TRY_MARK;
}

ZxValue zx_try_call(ZxRuntime *r, ZxValue body, ZxValue catcher, ZxValue finisher) {
  int last = zx_was_last(r);
  ZxRest rest = {ZX_REST_TRY, ZX_TRY_BODY, 1, 0, zx_void(), catcher, finisher, NULL};
  /* The outcome so far must survive a collection in the catcher or finisher. */
  ZxRoots roots = {r->roots, &rest.value, 1};
  r->roots = &roots;
  do {
    ZxValue value;
    int ok = zx_protected_rest(zx_pass_last(r, last), body, &rest.value,
                               rest.stage == ZX_TRY_CATCHER, zx_void(), &rest, &value);
    body = zx_rest_next(&rest, ok, value);
  } while (body.type == ZX_FUNCTION);
  r->roots = roots.parent;
  return zx_rest_end(r, &rest, 1, zx_void());
}

ZxValue zx_rest_next(ZxRest *rest, int ok, ZxValue value) {
  int ended = rest->stage;
  if (rest->kind != ZX_REST_TRY) {
    return zx_void();
  }
  if (ended != ZX_TRY_FINISHER || !ok) {
    rest->ok = ok;
    rest->value = value;
  }
  if (ended == ZX_TRY_BODY && !ok && rest->catcher.type == ZX_FUNCTION) {
    rest->stage = ZX_TRY_CATCHER;
    rest->tag = 5;
    return rest->catcher;
  }
  rest->stage = ZX_TRY_FINISHER;
  return ended == ZX_TRY_FINISHER ? zx_void() : rest->finisher;
}

ZxValue zx_rest_end(ZxRuntime *r, ZxRest *rest, int ok, ZxValue value) {
  if (rest->kind == ZX_REST_PAIR) {
    ZxValue pair[] = {zx_boolean(ok), value};
    return zx_array(r, pair, 2);
  }
  if (rest->kind == ZX_REST_TRY) {
    ok = rest->ok;
    value = rest->value;
  }
  if (!ok) {
    zx_throw(r, value);
  }
  if (rest->kind == ZX_REST_THEN) {
    return rest->then(r, rest->value);
  }
  if (transfer(value)) {
    return value;
  }
  ZxValue items[3] = {zx_number(rest->tag), value, zx_number((double)ZX_TRY_MARK)};
  return zx_array(r, items, 3);
}

int zx_try_result(ZxValue array, ZxValue *value) {
  if (!transfer(array)) {
    return -1;
  }
  if (value) {
    *value = array.heap->items[1];
  }
  return (int)array.heap->items[0].number;
}
