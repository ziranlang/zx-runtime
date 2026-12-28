/* String operations use UTF-16 code units, as the TS frontend does. */
#include "string_case.h"

static size_t string_position(ZxRuntime *r, const ZxValue *args, size_t n, size_t index,
                              size_t initial, size_t length) {
  if (index >= n || args[index].type == ZX_VOID) {
    return initial;
  }
  long value = integer(r, args[index]);
  return value < 0 ? 0 : (size_t)value > length ? length : (size_t)value;
}

static ZxValue string_trim(ZxRuntime *r, ZxValue value, int left, int right) {
  const uint16_t *text = value.heap->text;
  size_t start = 0, end = value.heap->length;
  while (left && start < end && string_space(text[start])) {
    ++start;
  }
  while (right && end > start && string_space(text[end - 1])) {
    --end;
  }
  return !start && end == value.heap->length && value.heap->builtin != ZX_HEAP_BYTES
             ? value
             : string_span(r, text + start, end - start);
}

#if defined(__GNUC__) && defined(__SSE2__) && (defined(__x86_64__) || defined(__i386__))
#define ZX_SEARCH_SSE2 1
#elif defined(__GNUC__) && defined(__ARM_NEON) &&                                      \
    __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define ZX_SEARCH_NEON 1
#endif

#if defined(ZX_SEARCH_SSE2) || defined(ZX_SEARCH_NEON)
typedef uint16_t ZxSearchWords __attribute__((vector_size(16)));

static inline ZxSearchWords search_broadcast(uint16_t unit) {
#ifdef ZX_SEARCH_NEON
  return (ZxSearchWords){unit, unit, unit, unit, unit, unit, unit, unit};
#else
  ZxSearchWords words;
  __asm__("movd %1, %0\n\t"
          "pshuflw $0, %0, %0\n\t"
          "pshufd $0, %0, %0"
          : "=x"(words)
          : "r"((unsigned)unit));
  return words;
#endif
}

static inline size_t search_candidates(const uint16_t *block, const uint16_t *needle,
                                       size_t width, unsigned mask, int reverse,
                                       unsigned bits_per_word) {
  while (mask) {
    unsigned bit = reverse ? 31u - __builtin_clz(mask) : (unsigned)__builtin_ctz(mask);
    size_t lane = bit / bits_per_word;
    if (width <= 2 ||
        !memcmp(block + lane + 1, needle + 1, (width - 2) * sizeof *block)) {
      return lane;
    }
    mask &= ~(1u << bit);
  }
  return SIZE_MAX;
}

#ifdef ZX_LINUX_TEXT_SSE2
/* AVX-512BW compares 32 possible starts directly into a bit mask. Check
   the CPU and OS vector support before entering this function. */
#include <immintrin.h>

__attribute__((target("avx512bw"))) static size_t
search_wide(const uint16_t *text, const uint16_t *needle, size_t width, size_t begin,
            size_t count, int reverse) {
  const __m512i first = _mm512_set1_epi16(needle[0]);
  const __m512i last = _mm512_set1_epi16(needle[width - 1]);
  while (count >= 32) {
    size_t base = reverse ? begin + count - 32 : begin;
    const uint16_t *block = text + base;
    unsigned mask = _mm512_cmpeq_epi16_mask(_mm512_loadu_si512(block), first);
    mask &= _mm512_cmpeq_epi16_mask(_mm512_loadu_si512(block + width - 1), last);
    if (mask) {
      size_t lane = search_candidates(block, needle, width, mask, reverse, 1);
      if (lane != SIZE_MAX) {
        return base + lane;
      }
    }
    count -= 32;
    if (!reverse) {
      begin += 32;
    }
  }
  return SIZE_MAX;
}

#endif

/* Each lane represents one legal starting position, including the last one.
   The endpoint load therefore ends at or before the final code unit. */
static inline size_t search_blocks(const uint16_t *text, const uint16_t *needle,
                                   size_t width, size_t begin, size_t count,
                                   int reverse) {
#ifdef ZX_LINUX_TEXT_SSE2
  if (count >= 32 && __builtin_cpu_supports("avx512bw")) {
    size_t found = search_wide(text, needle, width, begin, count, reverse);
    if (found != SIZE_MAX) {
      return found;
    }
    if (!reverse) {
      begin += count - count % 32;
    }
    count %= 32;
  }
#endif
  ZxSearchWords first = search_broadcast(needle[0]);
  ZxSearchWords last = search_broadcast(needle[width - 1]);
  while (count >= 8) {
    size_t base = reverse ? begin + count - 8 : begin;
    const uint16_t *block = text + base;
    unsigned mask;
#ifdef ZX_SEARCH_NEON
    /* Narrow each endpoint match to a byte, then retain the middle byte
       of each pair. Each source lane now occupies one nibble. */
    const uint16_t *end = block + width - 1;
#ifdef __aarch64__
    __asm__("ldr q0, [%1]\n\tldr q1, [%2]\n\t"
            "cmeq v0.8h, v0.8h, %3.8h\n\tcmeq v1.8h, v1.8h, %4.8h\n\t"
            "and v0.16b, v0.16b, v1.16b\n\txtn v0.8b, v0.8h\n\t"
            "shrn v0.8b, v0.8h, #4\n\tfmov %w0, s0"
            : "=r"(mask)
            : "r"(block), "r"(end), "w"(first), "w"(last),
              "m"(*(const uint16_t(*)[8])block), "m"(*(const uint16_t(*)[8])end)
            : "v0", "v1");
#else
    __asm__("vld1.16 {d0,d1}, [%1]\n\tvld1.16 {d2,d3}, [%2]\n\t"
            "vceq.i16 q0, q0, %q3\n\tvceq.i16 q1, q1, %q4\n\t"
            "vand q0, q0, q1\n\tvmovn.i16 d0, q0\n\t"
            "vshrn.i16 d0, q0, #4\n\tvmov %0, s0"
            : "=r"(mask)
            : "r"(block), "r"(end), "w"(first), "w"(last),
              "m"(*(const uint16_t(*)[8])block), "m"(*(const uint16_t(*)[8])end)
            : "q0", "q1");
#endif
    mask &= 0x11111111u;
    const unsigned bits = 4;
#else
    __asm__("movdqu %1, %%xmm0\n\t"
            "movdqu %2, %%xmm1\n\t"
            "pcmpeqw %3, %%xmm0\n\t"
            "pcmpeqw %4, %%xmm1\n\t"
            "pand %%xmm1, %%xmm0\n\t"
            "pmovmskb %%xmm0, %0"
            : "=r"(mask)
            : "m"(*(const uint16_t(*)[8])block),
              "m"(*(const uint16_t(*)[8])(block + width - 1)), "x"(first), "x"(last)
            : "xmm0", "xmm1");
    /* Each matching word sets two bits. Keep one and visit in search order. */
    mask &= 0x5555;
    const unsigned bits = 2;
#endif
    if (mask) {
      size_t lane = search_candidates(block, needle, width, mask, reverse, bits);
      if (lane != SIZE_MAX) {
        return base + lane;
      }
    }
    count -= 8;
    if (!reverse) {
      begin += 8;
    }
  }
  return SIZE_MAX;
}
#endif

/* JavaScript searches UTF-16 code units. */
static size_t string_find_units(const ZxHeap *s, const ZxHeap *part, size_t start) {
  size_t n = part->length;
  if (!n) {
    return start;
  }
  if (n > s->length - start) {
    return SIZE_MAX;
  }
  const uint64_t ones = UINT64_C(0x0001000100010001), first = part->text[0] * ones;
  size_t last = s->length - n;
#if defined(ZX_SEARCH_SSE2) || defined(ZX_SEARCH_NEON)
  size_t count = last - start + 1;
  if (count >= 8) {
    size_t found = search_blocks(s->text, part->text, n, start, count, 0);
    if (found != SIZE_MAX) {
      return found;
    }
    start += count - count % 8;
  }
#endif
  while (start <= last) {
    /* Pass over four units at a time that all differ from the first one. */
    for (uint64_t four; last - start >= 4; start += 4) {
      memcpy(&four, s->text + start, sizeof four);
      four ^= first;
      if ((four - ones) & ~four & ones << 15) {
        break;
      }
    }
    if (s->text[start] == part->text[0] &&
        (n == 1 || !memcmp(s->text + start, part->text, n * sizeof(uint16_t)))) {
      return start;
    }
    ++start;
  }
  return SIZE_MAX;
}

/* A nonempty literal delimiter consumes the whole match. Save short rows'
   boundaries on the stack and allocate the final dense array exactly once.
   Longer rows rescan only the portion beyond the saved boundaries. */
static ZxValue string_fields(ZxRuntime *r, ZxValue value, ZxValue delimiter,
                             size_t limit) {
  const ZxHeap *s = value.heap, *part = delimiter.heap;
  size_t ends[8], start = 0, count = 0;
  while (count < limit) {
    size_t at = string_find_units(s, part, start);
    if (count < sizeof ends / sizeof *ends) {
      ends[count] = at;
    }
    ++count;
    if (at == SIZE_MAX) {
      break;
    }
    start = at + part->length;
  }
  ZxValue result = heap(r, ZX_ARRAY, count);
  start = 0;
  for (size_t i = 0; i < count; ++i) {
    size_t at =
        i < sizeof ends / sizeof *ends ? ends[i] : string_find_units(s, part, start);
    size_t end = at == SIZE_MAX ? s->length : at;
    result.heap->items[i] = !start && at == SIZE_MAX && s->builtin != ZX_HEAP_BYTES
                                ? value
                                : string_span(r, s->text + start, end - start);
    if (at == SIZE_MAX) {
      break;
    }
    start = at + part->length;
  }
  return result;
}

/* Limit constructed strings before multiplying a repetition count or allocating
 * a guest-controlled amount of memory. Lengths are UTF-16 code units. */
#define ZX_STRING_LIMIT ((size_t)0x1fffffe8)
#include "string_replace.h"

static ZxValue string_fill(ZxRuntime *r, ZxValue value, ZxValue fill, size_t count,
                           int start) {
  size_t length = value.heap->length, width = fill.heap->length;
  if (!count || !width) {
    return value;
  }
  if (length > ZX_STRING_LIMIT || count > ZX_STRING_LIMIT - length) {
    numeric_range_error(r, "invalid string length");
  }
  ZxValue result = allocate_heap(r, ZX_STRING, length + count, true);
  memcpy(result.heap->text + (start ? count : 0), value.heap->text,
         length * sizeof(uint16_t));
  uint16_t *out = result.heap->text + (start ? 0 : length);
  size_t used = count < width ? count : width;
  memcpy(out, fill.heap->text, used * sizeof *out);
  while (used < count) {
    size_t n = count - used < used ? count - used : used;
    memcpy(out + used, out, n * sizeof *out);
    used += n;
  }
  return result;
}

typedef struct {
  const uint16_t *text;
  size_t length;
} TextPart;

/* The arguments are texts or values that have one text in every language. */
static ZxValue string_concat(ZxRuntime *r, ZxValue value, const ZxValue *args,
                             size_t count) {
  enum { FEW = 8 };

  struct {
    TextPart part;
    uint16_t units[ZX_NUMBER_UNITS];
  } few[FEW], *parts = count > FEW ? allocate(count * sizeof *parts) : few;

  size_t total = value.heap->length;
  /* The first part that is not empty may be a text that grows by each call. */
  size_t next = 0;
  for (size_t i = 0; i < count; i++) {
    TextPart *part = &parts[i].part;
    if (args[i].type == ZX_STRING) {
      *part = (TextPart){args[i].heap->text, args[i].heap->length};
      if (!total) {
        value = args[i];
        next = i + 1;
      }
    } else if (args[i].type == ZX_NUMBER) {
      *part = (TextPart){parts[i].units, number_units(args[i].number, parts[i].units)};
    } else {
      const char *name = args[i].type == ZX_NULL      ? "null"
                         : args[i].type != ZX_BOOLEAN ? "undefined"
                         : args[i].number             ? "true"
                                                      : "false";
      *part = (TextPart){parts[i].units, strlen(name)};
      for (size_t j = 0; j < part->length; j++) {
        parts[i].units[j] = (unsigned char)name[j];
      }
    }
    if (total > ZX_STRING_LIMIT || part->length > ZX_STRING_LIMIT - total) {
      if (parts != few) {
        free(parts);
      }
      numeric_range_error(r, "invalid string length");
    }
    total += part->length;
  }
  ZxValue result = value;
  if (total != value.heap->length || value.heap->builtin == ZX_HEAP_BYTES) {
    result = extended_text(r, value, total);
    uint16_t *out = result.heap->text + value.heap->length;
    for (size_t i = next; i < count; i++) {
      copy_units(out, parts[i].part.text, parts[i].part.length);
      out += parts[i].part.length;
    }
  }
  if (parts != few) {
    free(parts);
  }
  return result;
}

int zx_text_concat(ZxRuntime *r, ZxValue *out, ZxValue value, const ZxValue *registers,
                   const uint32_t *words, size_t count) {
  enum { SHORT = 128, FEW = 8 };

  if (count > FEW || value.type != ZX_STRING || !(r->texts.methods & ZX_TEXT_CONCAT)) {
    return 0;
  }
  /* A short text is measured, then written in place. A longer one may share units. */
  uint16_t other[ZX_NUMBER_UNITS]; /* The number at OTHERS, not a whole one. */
  size_t others = FEW, units[FEW], used = value.heap->length, i = 0;
  for (; i < count && used <= SHORT; i++) {
    const ZxValue *part = registers + words[i];
    if (part->type == ZX_NUMBER) {
      units[i] = whole_digits(part->number);
      if (!units[i]) {
        if (others != FEW) {
          break;
        }
        others = i;
        units[i] = number_units(part->number, other);
      }
    } else if (part->type == ZX_STRING && !part->heap->builtin) {
      units[i] = part->heap->length;
    } else {
      break;
    }
    used += units[i];
  }
  if (i == count && used <= SHORT && !value.heap->builtin) {
    ZxValue text = small_text(r, used);
    uint16_t *to = text.heap->text;
    copy_units(to, value.heap->text, value.heap->length);
    to += value.heap->length;
    for (i = 0; i < count; to += units[i++]) {
      const ZxValue *part = registers + words[i];
      if (part->type == ZX_STRING) {
        copy_units(to, part->heap->text, units[i]);
      } else if (i != others) {
        write_digits((uint32_t)part->number, units[i], to);
      } else {
        copy_units(to, other, units[i]);
      }
    }
    *out = text;
    return 1;
  }
  ZxValue args[FEW];
  for (i = 0; i < count; i++) {
    args[i] = zx_value_at(registers + words[i]);
    if (args[i].type != ZX_STRING && args[i].type != ZX_NUMBER) {
      return 0;
    }
  }
  *out = string_concat(r, value, args, count);
  return 1;
}

ZxValue zx_well_formed(ZxRuntime *r, ZxValue value, int repair) {
  ZxValue result = value;
  const uint16_t *text = value.heap->text;
  size_t length = value.heap->length;
  for (size_t i = 0; i < length; i++) {
    if (zx_text_pair_at(text, length, i)) {
      i++;
    } else if (text[i] >= 0xd800 && text[i] <= 0xdfff) {
      if (!repair) {
        return zx_boolean(0);
      }
      if (result.heap == value.heap) {
        result = zx_string(r, text, length);
      }
      result.heap->text[i] = 0xfffd;
    }
  }
  return repair ? result : zx_boolean(1);
}

/* An omitted position. */
static int text_absent(const ZxValue *args, size_t n, size_t index) {
  return index >= n || args[index].type == ZX_VOID;
}

/* Up to two positions counted from either end, clamped to the text. */
static size_t text_offset(ZxRuntime *r, const ZxValue *args, size_t n, size_t index,
                          size_t initial, size_t length) {
  if (text_absent(args, n, index)) {
    return initial;
  }
  long value = integer(r, args[index]);
  if (value < 0) {
    value += (long)length;
  }
  return value < 0 ? 0 : (size_t)value > length ? length : (size_t)value;
}

static size_t text_last_index(const ZxHeap *s, const ZxHeap *part, size_t from) {
  size_t width = part->length;
  if (width > s->length) {
    return SIZE_MAX;
  }
  size_t at = from > s->length - width ? s->length - width : from;
#if defined(ZX_SEARCH_SSE2) || defined(ZX_SEARCH_NEON)
  if (width && at >= 7) {
    size_t found = search_blocks(s->text, part->text, width, 0, at + 1, 1);
    size_t tail = (at + 1) % 8;
    if (found != SIZE_MAX || !tail) {
      return found;
    }
    at = tail - 1;
  }
#endif
  do {
    if (!memcmp(s->text + at, part->text, width * sizeof *s->text)) {
      return at;
    }
  } while (at--);
  return SIZE_MAX;
}

static ZxValue text_split(ZxRuntime *r, ZxValue value, ZxValue delimiter,
                          uint32_t limit) {
  size_t length = value.heap->length;
  if (!limit) {
    return heap(r, ZX_ARRAY, 0);
  }
  if (delimiter.type == ZX_VOID) {
    return zx_array(r, &value, 1);
  }
  if (delimiter.heap->length) {
    return string_fields(r, value, delimiter, limit);
  }
  size_t count = length < limit ? length : limit;
  ZxValue result = heap(r, ZX_ARRAY, count);
  for (size_t at = 0; at < count; ++at) {
    result.heap->items[at] = string_span(r, value.heap->text + at, 1);
  }
  return result;
}

/* A language tag's subtags: letters and digits, the first one letters only. */
static int text_language(const ZxHeap *tag) {
  size_t start = 0;
  for (size_t i = 0; i <= tag->length; i++) {
    unsigned unit = i < tag->length ? tag->text[i] : '-';
    unsigned letter = unit | 32;
    if (unit == '-') {
      if (i == start || i - start > 8 || (!start && (i < 2 || i == 4))) {
        return 0;
      }
      start = i + 1;
    } else if (!(letter >= 'a' && letter <= 'z') &&
               !(start && unit >= '0' && unit <= '9')) {
      return 0;
    }
  }
  return 1;
}

/* How many leading operands of each core operation are texts, and which follow
 * as numbers. An operand of another type belongs to the source language. */
static int text_operands(unsigned core, const ZxValue *args, size_t n) {
  size_t numbers = 0;
  switch (core) {
  case CORE_TEXT_AT:
  case CORE_TEXT_CHAR:
  case CORE_TEXT_UNIT:
  case CORE_TEXT_POINT:
  case CORE_TEXT_REPEAT:
    numbers = 1;
    break;
  case CORE_TEXT_SLICE:
  case CORE_TEXT_SPAN:
  case CORE_TEXT_COUNT:
    numbers = 2;
    break;
  case CORE_TEXT_PAD_START:
  case CORE_TEXT_PAD_END:
    return (text_absent(args, n, 0) || args[0].type == ZX_NUMBER) &&
           (text_absent(args, n, 1) || args[1].type == ZX_STRING);
  case CORE_TEXT_INDEX:
  case CORE_TEXT_LAST_INDEX:
  case CORE_TEXT_INCLUDES:
  case CORE_TEXT_STARTS:
  case CORE_TEXT_ENDS:
    return n && args[0].type == ZX_STRING &&
           (text_absent(args, n, 1) || args[1].type == ZX_NUMBER);
  case CORE_TEXT_SPLIT:
    return (text_absent(args, n, 0) || args[0].type == ZX_STRING) &&
           (text_absent(args, n, 1) || args[1].type == ZX_NUMBER);
  case CORE_TEXT_REPLACE:
  case CORE_TEXT_REPLACE_ALL:
    return n > 1 && args[0].type == ZX_STRING &&
           (args[1].type == ZX_STRING || args[1].type == ZX_FUNCTION);
  case CORE_TEXT_LANGUAGE_LOWER:
  case CORE_TEXT_LANGUAGE_UPPER:
    return text_absent(args, n, 0) ||
           (args[0].type == ZX_STRING && text_language(args[0].heap));
  case CORE_TEXT_CONCAT:
    /* Numbers, booleans, null and undefined have one text in every language. */
    for (size_t i = 0; i < n; i++) {
      if (args[i].type != ZX_STRING && args[i].type != ZX_NUMBER &&
          args[i].type != ZX_BOOLEAN && args[i].type != ZX_VOID &&
          args[i].type != ZX_NULL) {
        return 0;
      }
    }
    return 1;
  case CORE_TEXT_NONE:
  case CORE_TEXT_MATCH:
  case CORE_TEXT_MATCH_ALL:
  case CORE_TEXT_SEARCH:
    return 0;
  }
  for (size_t i = 0; i < numbers && i < n; i++) {
    if (args[i].type != ZX_NUMBER && args[i].type != ZX_VOID) {
      return 0;
    }
  }
  return 1;
}

/* The bit that lets compiled code do CORE without a call. */
static uint32_t text_direct(unsigned core) {
  return core == CORE_TEXT_UNIT     ? ZX_TEXT_UNIT
         : core == CORE_TEXT_CHAR   ? ZX_TEXT_LETTER
         : core == CORE_TEXT_AT     ? ZX_TEXT_AT
         : core == CORE_TEXT_POINT  ? ZX_TEXT_POINT
         : core == CORE_TEXT_SLICE  ? ZX_TEXT_SLICE
         : core == CORE_TEXT_SPAN   ? ZX_TEXT_SPAN
         : core == CORE_TEXT_CONCAT ? ZX_TEXT_CONCAT
                                    : 0;
}

static int text_core(ZxRuntime *r, unsigned core, ZxValue value, const ZxValue *args,
                     size_t n, ZxValue *out) {
  if (!text_operands(core, args, n)) {
    return 0;
  }
  size_t length = value.heap->length;
  const uint16_t *text = value.heap->text;
  switch (core) {
  case CORE_TEXT_SELF:
    *out = value;
    return 1;
  case CORE_TEXT_UNIT:
  case CORE_TEXT_CHAR: {
    ZX_ONLY_METHODS(CORE_TEXT_UNIT, CORE_TEXT_CHAR);
    long at = text_absent(args, n, 0) ? 0 : integer(r, args[0]);
    int inside = at >= 0 && (size_t)at < length;
    *out = core == CORE_TEXT_UNIT ? zx_number(inside ? text[at] : NAN)
           : inside               ? string_span(r, text + at, 1)
                                  : zx_utf8(r, "");
    return 1;
  }
  case CORE_TEXT_AT:
  case CORE_TEXT_POINT: {
    ZX_ONLY_METHODS(CORE_TEXT_POINT, CORE_TEXT_AT);
    long index = text_absent(args, n, 0) ? 0 : integer(r, args[0]);
    if (core == CORE_TEXT_AT && index < 0 && length <= LONG_MAX) {
      index += (long)length;
    }
    size_t at = (size_t)index;
    *out = index < 0 || at >= length ? zx_void()
           : core == CORE_TEXT_AT    ? string_span(r, text + at, 1)
                                     : zx_number(zx_text_next_point(text, length, &at));
    return 1;
  }
  case CORE_TEXT_SLICE: {
    ZX_ONLY_METHOD(CORE_TEXT_SLICE);
    size_t start = text_offset(r, args, n, 0, 0, length);
    size_t end = text_offset(r, args, n, 1, length, length);
    *out = string_span(r, text + start, end > start ? end - start : 0);
    return 1;
  }
  case CORE_TEXT_SPAN: {
    ZX_ONLY_METHOD(CORE_TEXT_SPAN);
    size_t start = string_position(r, args, n, 0, 0, length);
    size_t end = string_position(r, args, n, 1, length, length);
    size_t first = start < end ? start : end;
    *out = string_span(r, text + first, start < end ? end - start : start - end);
    return 1;
  }
  case CORE_TEXT_COUNT: {
    ZX_ONLY_METHOD(CORE_TEXT_COUNT);
    size_t start = text_offset(r, args, n, 0, 0, length);
    size_t rest = length - start;
    *out = string_span(r, text + start, string_position(r, args, n, 1, rest, rest));
    return 1;
  }
  case CORE_TEXT_INDEX:
  case CORE_TEXT_INCLUDES: {
    ZX_ONLY_IF(ZX_USES_METHOD(CORE_TEXT_INDEX) || ZX_USES_METHOD(CORE_TEXT_INCLUDES));
    size_t from = string_position(r, args, n, 1, 0, length);
    size_t found = string_find_units(value.heap, args[0].heap, from);
    *out = core == CORE_TEXT_INCLUDES
               ? zx_boolean(found != SIZE_MAX)
               : zx_number(found == SIZE_MAX ? -1 : (double)found);
    return 1;
  }
  case CORE_TEXT_LAST_INDEX: {
    ZX_ONLY_METHOD(CORE_TEXT_LAST_INDEX);
    double position = text_absent(args, n, 1) ? NAN : args[1].number;
    size_t from = isnan(position) || position >= (double)length ? length
                  : position <= 0                               ? 0
                                                                : (size_t)position;
    size_t found = text_last_index(value.heap, args[0].heap, from);
    *out = zx_number(found == SIZE_MAX ? -1 : (double)found);
    return 1;
  }
  case CORE_TEXT_STARTS:
  case CORE_TEXT_ENDS: {
    ZX_ONLY_METHODS(CORE_TEXT_STARTS, CORE_TEXT_ENDS);
    int end = core == CORE_TEXT_ENDS;
    size_t count = args[0].heap->length;
    size_t position = string_position(r, args, n, 1, end ? length : 0, length);
    int fits = end ? count <= position : count <= length - position;
    size_t offset = end && fits ? position - count : position;
    *out = zx_boolean(fits &&
                      !memcmp(text + offset, args[0].heap->text, count * sizeof *text));
    return 1;
  }
  case CORE_TEXT_CONCAT:
    ZX_ONLY_METHOD(CORE_TEXT_CONCAT);
    *out = string_concat(r, value, args, n);
    return 1;
  case CORE_TEXT_REPEAT: {
    ZX_ONLY_METHOD(CORE_TEXT_REPEAT);
    long count = text_absent(args, n, 0) ? 0 : integer(r, args[0]);
    if (count < 0 || (n && isinf(args[0].number)) ||
        (length && (size_t)count > ZX_STRING_LIMIT / length)) {
      numeric_range_error(r, "invalid repetition count");
    }
    *out = string_fill(r, zx_utf8(r, ""), value, length * (size_t)count, 0);
    return 1;
  }
  case CORE_TEXT_PAD_START:
  case CORE_TEXT_PAD_END: {
    ZX_ONLY_METHODS(CORE_TEXT_PAD_START, CORE_TEXT_PAD_END);
    long width = text_absent(args, n, 0) ? 0 : integer(r, args[0]);
    *out =
        width <= 0 || (size_t)width <= length
            ? value
            : string_fill(r, value, text_absent(args, n, 1) ? zx_utf8(r, " ") : args[1],
                          (size_t)width - length, core == CORE_TEXT_PAD_START);
    return 1;
  }
  case CORE_TEXT_REPLACE:
  case CORE_TEXT_REPLACE_ALL:
    ZX_ONLY_METHODS(CORE_TEXT_REPLACE, CORE_TEXT_REPLACE_ALL);
    *out = string_replace(r, value, args[0], args[1], core == CORE_TEXT_REPLACE_ALL);
    return 1;
  case CORE_TEXT_SPLIT:
    ZX_ONLY_METHOD(CORE_TEXT_SPLIT);
    *out = text_split(r, value, n ? args[0] : zx_void(),
                      text_absent(args, n, 1) ? UINT32_MAX : uint32(args[1].number));
    return 1;
  case CORE_TEXT_LOWER:
  case CORE_TEXT_UPPER:
    ZX_ONLY_METHODS(CORE_TEXT_LOWER, CORE_TEXT_UPPER);
    *out = string_case(r, value, core == CORE_TEXT_UPPER, CASE_DEFAULT);
    return 1;
  case CORE_TEXT_LANGUAGE_LOWER:
  case CORE_TEXT_LANGUAGE_UPPER:
    ZX_ONLY_METHODS(CORE_TEXT_LANGUAGE_LOWER, CORE_TEXT_LANGUAGE_UPPER);
    *out = string_case(r, value, core == CORE_TEXT_LANGUAGE_UPPER,
                       case_language(n ? args[0] : zx_void()));
    return 1;
  case CORE_TEXT_TRIM:
  case CORE_TEXT_TRIM_START:
  case CORE_TEXT_TRIM_END:
    ZX_ONLY_METHODS(CORE_TEXT_TRIM, CORE_TEXT_TRIM_END);
    *out =
        string_trim(r, value, core != CORE_TEXT_TRIM_END, core != CORE_TEXT_TRIM_START);
    return 1;
  case CORE_TEXT_IS_WELL_FORMED:
  case CORE_TEXT_WELL_FORMED:
    ZX_ONLY_METHODS(CORE_TEXT_IS_WELL_FORMED, CORE_TEXT_WELL_FORMED);
    *out = zx_well_formed(r, value, core == CORE_TEXT_WELL_FORMED);
    return 1;
  default:
    return 0;
  }
}

int zx_text_search(ZxRuntime *r, unsigned search, ZxValue *out, const ZxValue *text,
                   const ZxValue *part, const ZxValue *at) {
  _Static_assert(CORE_TEXT_ENDS - CORE_TEXT_INDEX == ZX_SEARCH_ENDS &&
                     CORE_TEXT_LAST_INDEX - CORE_TEXT_INDEX == ZX_SEARCH_LAST_INDEX &&
                     CORE_TEXT_INCLUDES - CORE_TEXT_INDEX == ZX_SEARCH_INCLUDES &&
                     CORE_TEXT_STARTS - CORE_TEXT_INDEX == ZX_SEARCH_STARTS,
                 "the searches follow the core operations");
  if (!(r->texts.searches >> search & 1) || text->type != ZX_STRING ||
      text->heap->builtin || part->type != ZX_STRING || (at && at->type != ZX_NUMBER)) {
    return 0;
  }
  if (!at && search == ZX_SEARCH_INDEX) {
    size_t found = string_find_units(text->heap, part->heap, 0);
    *out = zx_number(found == SIZE_MAX ? -1 : (double)found);
    return 1;
  }
  ZxValue args[2] = {zx_value_at(part), at ? zx_value_at(at) : zx_void()};
  return text_core(r, CORE_TEXT_INDEX + search, zx_value_at(text), args, at ? 2 : 1,
                   out);
}

ZxValue zx_text_case(ZxRuntime *r, ZxValue text, int upper) {
  return string_case(r, text, upper, CASE_DEFAULT);
}
