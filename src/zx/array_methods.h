/* Dense arrays in the ZX runtimes. Keep callback output and sort buffers in the
 * root set because a guest callback can trigger collection or resize its input. */
static long array_offset(ZxRuntime *r, const ZxValue *args, size_t n, size_t index,
                         long fallback) {
  return index < n && args[index].type != ZX_VOID ? integer(r, args[index]) : fallback;
}

static size_t array_bound(long i, size_t length) {
  if (i < 0) {
    size_t distance = (size_t)(-(i + 1)) + 1;
    return distance > length ? 0 : length - distance;
  }
  return (size_t)i > length ? length : (size_t)i;
}

static ZxValue slice_buffer(ZxRuntime *r, ZxValue value, size_t first, size_t length) {
  NumericBuffer *source = as_buffer(value);
  ZxValue ctor = zx_get(r, value, zx_utf8(r, "constructor"));
  ZxRoots roots = {r->roots, &ctor, 1};
  r->roots = &roots;
  if (ctor.type != ZX_VOID) {
    if (!proxy_object(ctor)) {
      property_error(r, "invalid buffer constructor");
    }
    ctor = well_known_get(r, ctor, "species");
  }
  ZxValue result;
  if (ctor.type == ZX_VOID || ctor.type == ZX_NULL) {
    result = allocate_buffer(r, length, length, 0, source->shareable);
  } else {
    ZxValue size = zx_number(length);
    ZxValue params[] = {ctor, zx_array(r, &size, 1)};
    result = construct_value(r, params[0], params[1], params[0]);
  }
  r->roots = roots.parent;
  NumericBuffer *dest = as_buffer(result);
  if (!dest || dest->immutable || dest->shareable != source->shareable ||
      dest->detached || dest->size < length || dest == source || source->detached ||
      (dest->shared && dest->shared == source->shared)) {
    property_error(r, "invalid ArrayBuffer slice result");
  }
  /* Species construction can resize the source before copying. */
  if (first < source->size) {
    size_t available = source->size - first;
    unsigned char *from = source->shared ? source->shared->data : source->bytes;
    unsigned char *to = dest->shared ? dest->shared->data : dest->bytes;
    memcpy(to, from + first, length < available ? length : available);
  }
  return result;
}

static ZxValue buffer_method(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  ZxValue value = fn.heap->items[0], key = fn.heap->items[1];
  NumericBuffer *b = as_buffer(value);
  if (b->detached) {
    property_error(r, "detached ArrayBuffer");
  }
  size_t size = b->size;
  if (named(key, "slice")) {
    size_t first = array_bound(array_offset(r, args, n, 0, 0), size);
    size_t last = array_bound(array_offset(r, args, n, 1, (long)size), size);
    size_t length = last > first ? last - first : 0;
    return slice_buffer(r, value, first, length);
  }
  int resize = named(key, "resize") || named(key, "grow");
  if (resize ? !b->resizable : !zx_buffer_transferable(value)) {
    property_error(r, "invalid buffer operation");
  }
  double input = n && args[0].type != ZX_VOID ? trunc(property_number(r, args[0]))
                 : resize                     ? 0
                                              : (double)size;
  if (isnan(input)) {
    input = 0;
  }
  if (b->detached) {
    property_error(r, "detached ArrayBuffer");
  }
  size = b->size;
  unsigned char *bytes = b->shared ? b->shared->data : b->bytes;
  int immutable = named(key, "transferToImmutable");
  int variable = b->resizable && !immutable && !named(key, "transferToFixedLength");
  if (input < 0 || input > UINT32_MAX || (variable && input > b->maximum) ||
      (b->shareable && input < size)) {
    ZxValue msg = zx_utf8(r, "invalid buffer length");
    zx_throw(r, error_new(r, ZX_BUILTIN_RANGE_ERROR, &msg, 1));
  }
  size_t length = (size_t)input;
  if (resize) {
    if (length < size) {
      memset(bytes + length, 0, size - length);
    }
    b->size = length;
    return zx_void();
  }
  ZxValue result =
      allocate_buffer(r, length, variable ? b->maximum : length, variable, 0);
  memcpy(as_buffer(result)->bytes, bytes, size < length ? size : length);
  as_buffer(result)->immutable = immutable;
  zx_buffer_detach(value);
  return result;
}

static int apply_descriptor(ZxRuntime *, ZxValue, ZxValue, ZxValue);
static ZxValue object_tag(ZxRuntime *, ZxValue);

/* Array result methods create own properties. They must not call inherited
 * setters, even when a custom species constructor supplies the result. */
static void create_array_element(ZxRuntime *r, ZxValue array, uint64_t index,
                                 ZxValue value) {
  if (array.type == ZX_ARRAY && !array.heap->data && index < UINT32_MAX) {
    put_array_index(r, array, index, value);
    return;
  }
  ZxValue keys[] = {zx_utf8(r, "value"), zx_utf8(r, "writable"),
                    zx_utf8(r, "enumerable"), zx_utf8(r, "configurable")};
  ZxValue values[] = {value, zx_boolean(1), zx_boolean(1), zx_boolean(1)};
  ZxValue desc = zx_object(r, keys, values, 4);
  desc.heap->builtin = ZX_NULL_PROTOTYPE;
  if (!apply_descriptor(r, array, zx_text(r, zx_number(index)), desc)) {
    property_error(r, "cannot create array result property");
  }
}

static size_t array_like_length(ZxRuntime *, ZxValue);
static int array_like_has(ZxRuntime *, ZxValue, size_t);
static ZxValue array_like_item(ZxRuntime *, ZxValue, size_t);

static void append_flat(ZxRuntime *r, ZxValue out, ZxValue item, double depth,
                        unsigned nesting, uint64_t *written) {
  ZxValue live[] = {out, item};
  ZxRoots roots = {r->roots, live, 2};
  r->roots = &roots;
  if (!(depth >= 1) || !is_array_object(r, item)) {
    if (*written >= 9007199254740991ULL) {
      property_error(r, "flattened array exceeds the maximum safe index");
    }
    create_array_element(r, out, (*written)++, item);
  } else {
    if (nesting >= 512) {
      numeric_range_error(r, "array nesting limit exceeded");
    }
    size_t length = array_like_length(r, item);
    for (size_t i = 0; i < length; i++) {
      if (array_like_has(r, item, i)) {
        append_flat(r, out, array_like_item(r, item, i), depth - 1, nesting + 1,
                    written);
      }
    }
  }
  r->roots = roots.parent;
}

static ZxValue array_callback(ZxRuntime *r, ZxValue callback, ZxValue *args,
                              size_t count) {
  if (callback.heap->builtin >= 0) {
    size_t arity = zx_builtin_arity(callback.heap->builtin);
    if (arity > count) {
      zx_error("array callback requires too many arguments");
    }
    count = arity;
  }
  return zx_call(r, callback, args, count);
}

/* A function to call many times with COUNT arguments. */
typedef struct {
  ZxNativeContext context;
  ZxValue function;
  ZxLeaf leaf;
  unsigned refused;
} RepeatedCall;

enum { LEAF_ROOM = 8, LEAF_REFUSALS = 64 };

static void repeated_call(ZxRuntime *r, RepeatedCall *call, ZxValue function,
                          size_t count) {
  call->function = function;
  call->refused = 0;
  call->leaf = NULL;
  if (function.type != ZX_FUNCTION || function.heap->builtin != ZX_HEAP_CLOSURE ||
      r->depth + LEAF_ROOM > ZX_CALL_DEPTH) {
    return;
  }
#ifdef ZIRAN_POSIX_RUNNER
  if (zx_execution_profile) {
    return;
  }
#endif
  const ZxFunction *f = &r->program.functions[function.heap->function];
  if (f->leaf && f->arity <= count) {
    call->leaf = f->leaf;
    call->context.strings = r->program.strings;
    call->context.modules = r->program.modules;
    call->context.texts = &r->texts;
    call->context.runtime = r;
  }
}

/* The function runs without a frame where it can, and otherwise as any other. */
static inline ZxValue call_again(ZxRuntime *r, RepeatedCall *call, ZxValue *args,
                                 size_t count) {
  if (call->leaf) {
    ZxValue result;
    if (call->leaf(&call->context, call->function.heap, args, &result)) {
      return result;
    }
    if (++call->refused == LEAF_REFUSALS) {
      call->leaf = NULL;
    }
  }
  return array_callback(r, call->function, args, count);
}

static size_t array_like_length(ZxRuntime *r, ZxValue obj) {
  if (obj.type == ZX_ARRAY) {
    return array_length(r, obj);
  }
  if (as_view(obj)) {
    return sequence_length(obj);
  }
  double n = trunc(property_number(r, zx_get(r, obj, zx_utf8(r, "length"))));
  if (!(n > 0)) {
    return 0;
  }
  n = fmin(n, 9007199254740991.0);
  return n >= (double)SIZE_MAX ? SIZE_MAX : (size_t)n;
}

static int array_like_has(ZxRuntime *r, ZxValue obj, size_t index) {
  if (obj.type == ZX_ARRAY && index < obj.heap->length &&
      !is_hole(obj.heap->items[index])) {
    return 1;
  }
  if (as_view(obj)) {
    return index < sequence_length(obj);
  }
  if (obj.type == ZX_STRING) {
    return index < obj.heap->length;
  }
  return zx_has(r, obj, zx_number(index));
}

static ZxValue array_like_item(ZxRuntime *r, ZxValue obj, size_t index) {
  if (obj.type == ZX_ARRAY && !obj.heap->data && index < obj.heap->length &&
      !is_hole(obj.heap->items[index])) {
    return obj.heap->items[index];
  }
  if (as_view(obj)) {
    return index < sequence_length(obj) ? sequence_item(obj, index) : zx_void();
  }
  return zx_get(r, obj, zx_number(index));
}

/* A position counted from either end and kept inside the array. */
static size_t array_position(const ZxValue *args, size_t n, size_t index,
                             size_t otherwise, size_t length) {
  if (index >= n || args[index].type != ZX_NUMBER) {
    return otherwise;
  }
  double at = isnan(args[index].number) ? 0 : trunc(args[index].number);
  return (size_t)(at < 0 ? fmax(at + (double)length, 0) : fmin(at, (double)length));
}

#if defined(ZX_LINUX_TEXT_SSE2) || defined(ZX_TEXT_NEON)
/* Compare the repeated little-endian representation. Keep a bit only at
   complete matching element boundaries, including in reverse scans. */
#ifdef ZX_LINUX_TEXT_SSE2
static inline uint64_t view_matches(uint64_t mask, unsigned width) {
  if (width == 1) {
    return mask;
  }
  mask &= mask >> 1;
  if (width == 2) {
    return mask & UINT64_C(0x5555555555555555);
  }
  return mask & (mask >> 2) & UINT64_C(0x1111111111111111);
}

/* Compare full vectors only. The caller searches the remaining lanes in order. */
__attribute__((target("avx"))) static size_t
view_scan_float(const unsigned char *data, size_t count, double wanted, unsigned width,
                int reverse, int nans) {
  size_t lanes = 32 / width;
  for (size_t i = 0; count - i >= lanes; i += lanes) {
    size_t base = reverse ? count - i - lanes : i;
    const unsigned char *block = data + base * width;
    unsigned mask;
    /* An unordered self-comparison finds NaNs regardless of their payload. */
    if (width == 4) {
      __m256 x = _mm256_loadu_ps((const float *)block);
      __m256 eq = nans ? _mm256_cmp_ps(x, x, _CMP_UNORD_Q)
                       : _mm256_cmp_ps(x, _mm256_set1_ps((float)wanted), _CMP_EQ_OQ);
      mask = _mm256_movemask_ps(eq);
    } else {
      __m256d x = _mm256_loadu_pd((const double *)block);
      __m256d eq = nans ? _mm256_cmp_pd(x, x, _CMP_UNORD_Q)
                        : _mm256_cmp_pd(x, _mm256_set1_pd(wanted), _CMP_EQ_OQ);
      mask = _mm256_movemask_pd(eq);
    }
    if (mask) {
      return base + (reverse ? 31 - __builtin_clz(mask) : __builtin_ctz(mask));
    }
  }
  return SIZE_MAX;
}

/* Each compare yields one bit per element. Overlap the last block only after
   the preceding block missed, so the entire load stays inside the search range. */
__attribute__((target("avx512f"))) static size_t
view_scan_float512(const unsigned char *data, size_t count, double wanted,
                   unsigned width, int reverse, int nans) {
#define FLOAT_MASK(suffix, key, predicate, address)                                    \
  _mm512_cmp_##suffix##_mask(key, _mm512_loadu_##suffix(address), predicate)
#define SCAN_FLOAT512(suffix, lanes, key, predicate)                                   \
  do {                                                                                 \
    size_t i = 0;                                                                      \
    /* Test four vectors per branch. Pack their bits in memory order only on a hit. */ \
    for (; count - i >= 4 * lanes; i += 4 * lanes) {                                   \
      size_t base = reverse ? count - i - 4 * lanes : i;                               \
      const unsigned char *p = data + base * width;                                    \
      unsigned a = FLOAT_MASK(suffix, key, predicate, p);                              \
      unsigned b = FLOAT_MASK(suffix, key, predicate, p + 64);                         \
      unsigned c = FLOAT_MASK(suffix, key, predicate, p + 128);                        \
      unsigned d = FLOAT_MASK(suffix, key, predicate, p + 192);                        \
      if (a | b | c | d) {                                                             \
        uint64_t bits = a | ((uint64_t)b << lanes) | ((uint64_t)c << (2 * lanes)) |    \
                        ((uint64_t)d << (3 * lanes));                                  \
        return base + (reverse ? 63 - __builtin_clzll(bits) : __builtin_ctzll(bits));  \
      }                                                                                \
    }                                                                                  \
    if (i == count) {                                                                  \
      return SIZE_MAX;                                                                 \
    }                                                                                  \
    size_t last = count - lanes;                                                       \
    for (i = i < last ? i : last;; i += last - i < lanes ? last - i : lanes) {         \
      size_t base = reverse ? last - i : i;                                            \
      unsigned mask = _mm512_cmp_##suffix##_mask(                                      \
          key, _mm512_loadu_##suffix(data + base * width), predicate);                 \
      if (mask) {                                                                      \
        return base + (reverse ? 31 - __builtin_clz(mask) : __builtin_ctz(mask));      \
      }                                                                                \
      if (i == last) {                                                                 \
        return SIZE_MAX;                                                               \
      }                                                                                \
    }                                                                                  \
  } while (0)
  /* Comparing against zero with UNORD finds only NaNs in the array. */
  if (width == 4) {
    if (nans) {
      SCAN_FLOAT512(ps, 16, _mm512_setzero_ps(), _CMP_UNORD_Q);
    }
    SCAN_FLOAT512(ps, 16, _mm512_set1_ps((float)wanted), _CMP_EQ_OQ);
  }
  if (nans) {
    SCAN_FLOAT512(pd, 8, _mm512_setzero_pd(), _CMP_UNORD_Q);
  }
  SCAN_FLOAT512(pd, 8, _mm512_set1_pd(wanted), _CMP_EQ_OQ);
#undef SCAN_FLOAT512
#undef FLOAT_MASK
}

__attribute__((target("avx512bw"))) static size_t
view_scan512(const unsigned char *data, size_t n, uint32_t pattern, unsigned width,
             int reverse) {
  __m512i key = _mm512_set1_epi32(pattern);
  for (size_t i = 0; n - i >= 64; i += 64) {
    size_t base = reverse ? n - i - 64 : i;
    uint64_t mask;
    __asm__("vpcmpeqb %1, %2, %%k1\n\tkmovq %%k1, %0"
            : "=r"(mask)
            : "m"(*(const unsigned char(*)[64])(data + base)), "v"(key)
            : "k1");
    mask = view_matches(mask, width);
    if (mask) {
      return base + (reverse ? 63 - __builtin_clzll(mask) : __builtin_ctzll(mask));
    }
  }
  return SIZE_MAX;
}

__attribute__((target("avx2"))) static size_t view_scan256(const unsigned char *data,
                                                           size_t n, uint32_t pattern,
                                                           unsigned width,
                                                           int reverse) {
  __m256i key = _mm256_set1_epi32(pattern);
  for (size_t i = 0; n - i >= 32; i += 32) {
    size_t base = reverse ? n - i - 32 : i;
    unsigned mask;
    __asm__("vpcmpeqb %1, %2, %%ymm0\n\tvpmovmskb %%ymm0, %0"
            : "=r"(mask)
            : "m"(*(const unsigned char(*)[32])(data + base)), "x"(key)
            : "ymm0");
    mask = view_matches(mask, width);
    if (mask) {
      return base + (reverse ? 31 - __builtin_clz(mask) : __builtin_ctz(mask));
    }
  }
  return SIZE_MAX;
}
#else
static size_t view_scan128(const unsigned char *data, size_t n, uint32_t pattern,
                           unsigned width, int reverse) {
  typedef uint32_t Words __attribute__((vector_size(16)));
  Words key = {pattern, pattern, pattern, pattern};
  for (size_t i = 0; n - i >= 16; i += 16) {
    size_t base = reverse ? n - i - 16 : i;
    const unsigned char *block = data + base;
    uint64_t mask;
#ifdef __aarch64__
    __asm__("ldr q0, [%1]\n\tcmeq v0.16b, v0.16b, %2.16b\n\t"
            "shrn v0.8b, v0.8h, #4\n\tfmov %0, d0"
            : "=r"(mask)
            : "r"(block), "w"(key), "m"(*(const unsigned char(*)[16])block)
            : "v0");
#else
    __asm__("vld1.8 {d0,d1}, [%1]\n\tvceq.i8 q0, q0, %q2\n\t"
            "vshrn.i16 d0, q0, #4\n\tvmov %Q0, %R0, d0"
            : "=r"(mask)
            : "r"(block), "w"(key), "m"(*(const unsigned char(*)[16])block)
            : "q0");
#endif
    /* Each matching byte occupies four bits after narrowing. */
    if (width > 1) {
      mask &= mask >> 4;
      mask &= UINT64_C(0x0f0f0f0f0f0f0f0f);
    }
    if (width == 4) {
      mask &= mask >> 8;
      mask &= UINT64_C(0x000f000f000f000f);
    }
    if (mask) {
      return base + (reverse ? 63 - __builtin_clzll(mask) : __builtin_ctzll(mask)) / 4;
    }
  }
  return SIZE_MAX;
}
#endif
#endif

/* The position of the Number WANTED in a view, or -1. NANS lets NaN equal itself. */
static double view_search(NumericView *view, double wanted, double from, int step,
                          int nans) {
  const unsigned char *bytes = view_bytes(view);
  const ptrdiff_t length = (ptrdiff_t)view->length;
  if (!(from >= 0 && from < length)) {
    return -1;
  }
#if defined(ZX_LINUX_TEXT_SSE2) || defined(ZX_TEXT_NEON)
  if (view->kind <= ZX_TA_U32 && view->span.data && length >= 16) {
    unsigned width = view->width;
    int sign =
        view->kind == ZX_TA_I8 || view->kind == ZX_TA_I16 || view->kind == ZX_TA_I32;
    int64_t limit = INT64_C(1) << (width * 8 - sign);
    if (!(wanted >= (sign ? -limit : 0) && wanted < limit) || trunc(wanted) != wanted) {
      return -1;
    }
    uint32_t key = (uint32_t)(int64_t)wanted;
    if (width == 1) {
      key = (uint8_t)key * 0x01010101u;
    }
    if (width == 2) {
      key = (uint16_t)key * 0x00010001u;
    }
    int reverse = step < 0;
    size_t begin = reverse ? 0 : (size_t)from;
    size_t count = reverse ? (size_t)from + 1 : view->length - begin;
    size_t n = count * width, block = 0, hit = SIZE_MAX;
    const unsigned char *start = bytes + begin * width;
#ifdef ZX_LINUX_TEXT_SSE2
    if (n >= 64 && __builtin_cpu_supports("avx512bw")) {
      block = 64;
      hit = view_scan512(start, n, key, width, reverse);
    } else if (n >= 32 && __builtin_cpu_supports("avx2")) {
      block = 32;
      hit = view_scan256(start, n, key, width, reverse);
    }
#else
    if (n >= 16) {
      block = 16;
      hit = view_scan128(start, n, key, width, reverse);
    }
#endif
    if (hit != SIZE_MAX) {
      return begin + hit / width;
    }
    if (block) {
      from += step * (double)((n - n % block) / width);
    }
  }
#endif
  nans = nans && isnan(wanted);
#ifdef ZX_LINUX_TEXT_SSE2
  if ((view->kind == ZX_TA_F32 || view->kind == ZX_TA_F64) && view->span.data &&
      __builtin_cpu_supports("avx")) {
    /* Rounding the search key to a nearby float would create false matches. */
    if ((!nans && isnan(wanted)) ||
        (view->kind == ZX_TA_F32 && isfinite(wanted) &&
         (fabs(wanted) > __FLT_MAX__ || (double)(float)wanted != wanted))) {
      return -1;
    }
    int reverse = step < 0;
    size_t begin = reverse ? 0 : (size_t)from;
    size_t count = reverse ? (size_t)from + 1 : view->length - begin;
    size_t lanes = 32 / view->width;
    if (count >= 2 * lanes && __builtin_cpu_supports("avx512f")) {
      size_t hit = view_scan_float512(bytes + begin * view->width, count, wanted,
                                      view->width, reverse, nans);
      return hit == SIZE_MAX ? -1.0 : (double)(begin + hit);
    }
    if (count >= lanes) {
      size_t hit = view_scan_float(bytes + begin * view->width, count, wanted,
                                   view->width, reverse, nans);
      if (hit != SIZE_MAX) {
        return begin + hit;
      }
      from += step * (double)(count - count % lanes);
    }
  }
#endif

#define SEARCH(type, unordered)                                                        \
  for (ptrdiff_t i = (ptrdiff_t)from; i >= 0 && i < length; i += step) {               \
    type item;                                                                         \
    memcpy(&item, bytes + (size_t)i * sizeof item, sizeof item);                       \
    if ((double)item == wanted || (nans && (unordered))) {                             \
      return (double)i;                                                                \
    }                                                                                  \
  }                                                                                    \
  return -1

  switch (view->kind) {
  case ZX_TA_I8:
    SEARCH(int8_t, 0);
  case ZX_TA_U8:
  case ZX_TA_CLAMPED:
    SEARCH(uint8_t, 0);
  case ZX_TA_I16:
    SEARCH(int16_t, 0);
  case ZX_TA_U16:
    SEARCH(uint16_t, 0);
  case ZX_TA_I32:
    SEARCH(int32_t, 0);
  case ZX_TA_U32:
    SEARCH(uint32_t, 0);
  case ZX_TA_F32:
    SEARCH(float, isnan(item));
  default:
    SEARCH(double, isnan(item));
  }
#undef SEARCH
}

#if defined(ZX_TEXT_SSE2) && defined(__x86_64__)
/* Reduce four numeric comparisons to a bit set. Stop before any other tag
   so a hole can still perform its inherited lookup in program order. */
static inline unsigned number_matches(const ZxValue *p, double key) {
  typedef double Pair __attribute__((vector_size(16)));
  Pair needle = {key, key};
  unsigned lo, hi;
  /* FTLC accepts the explicit equality predicate but not the cmpeqpd alias. */
  __asm__("movsd %2, %%xmm0\n\tmovhpd %3, %%xmm0\n\t"
          "movsd %4, %%xmm1\n\tmovhpd %5, %%xmm1\n\t"
          "cmppd $0, %6, %%xmm0\n\tcmppd $0, %6, %%xmm1\n\t"
          "movmskpd %%xmm0, %0\n\tmovmskpd %%xmm1, %1"
          : "=r"(lo), "=r"(hi)
          : "m"(p[0].number), "m"(p[1].number), "m"(p[2].number), "m"(p[3].number),
            "x"(needle)
          : "xmm0", "xmm1");
  return lo | (hi << 2);
}
#endif

static ZxValue array_search(ZxRuntime *r, unsigned core, ZxValue v, const ZxValue *args,
                            size_t n) {
  size_t length = array_like_length(r, v);
  int last = core == CORE_ARRAY_LAST_INDEX, includes = core == CORE_ARRAY_INCLUDES;
  ZxValue wanted = n ? args[0] : zx_void();
  double from = last ? (double)length - 1 : 0;
  if (n > 1) {
    from =
        args[1].type != ZX_NUMBER || isnan(args[1].number) ? 0 : trunc(args[1].number);
    from += from < 0 ? (double)length : 0;
    from = last ? fmin(from, (double)length - 1) : fmax(from, 0);
  }
  NumericView *view = as_view(v);
  if (view && wanted.type == ZX_NUMBER && view->length == length && length &&
      view->kind <= ZX_TA_F64) {
    from = view_search(view, wanted.number, from, last ? -1 : 1, includes);
    return includes ? zx_boolean(from >= 0) : zx_number(from);
  }
#if defined(ZX_TEXT_SSE2) && defined(__x86_64__)
  if (v.type == ZX_ARRAY && !v.heap->data && wanted.type == ZX_NUMBER &&
      !isnan(wanted.number) && from >= 0 && from < length) {
    size_t left = last ? (size_t)from + 1 : length - (size_t)from;
    while (left >= 4) {
      size_t base = last ? left - 4 : length - left;
      const ZxValue *p = v.heap->items + base;
      if (p[0].type != ZX_NUMBER || p[1].type != ZX_NUMBER || p[2].type != ZX_NUMBER ||
          p[3].type != ZX_NUMBER) {
        break;
      }
      unsigned mask = number_matches(p, wanted.number);
      if (mask) {
        return includes ? zx_boolean(1)
                        : zx_number(base + (last ? 31 - __builtin_clz(mask)
                                                 : __builtin_ctz(mask)));
      }
      left -= 4;
    }
    from = last ? (double)left - 1 : (double)(length - left);
  }
#endif
  for (double i = from; i >= 0 && i < (double)length; i += last ? -1 : 1) {
    if (!includes && !array_like_has(r, v, (size_t)i)) {
      continue;
    }
    ZxValue item = array_like_item(r, v, (size_t)i);
    if (equal(item, wanted) ||
        (includes && item.type == ZX_NUMBER && wanted.type == ZX_NUMBER &&
         isnan(item.number) && isnan(wanted.number))) {
      return includes ? zx_boolean(1) : zx_number(i == 0 ? 0 : i);
    }
  }
  return includes ? zx_boolean(0) : zx_number(-1);
}

static int plain_array_chain(ZxRuntime *r);

/* An array whose items all lie in its buffer. A hole reads as nothing there. */
static int dense_array(ZxRuntime *r, ZxValue v) {
  return v.type == ZX_ARRAY && !v.heap->data && !v.heap->array_prototype &&
         plain_array_chain(r);
}

void zx_array_push(ZxRuntime *r, ZxValue array, ZxValue item) {
  put_array_index(r, array, array_length(r, array), item);
}

ZxValue zx_array_join(ZxRuntime *r, ZxValue array, ZxValue separator) {
  return array_join(r, array, separator);
}

/* A new array of absent items. One without a buffer only has a length. */
static ZxValue array_result(ZxRuntime *r, size_t length, int dense) {
  if (!dense) {
    ZxValue size = zx_number((double)length);
    ZX_MAKES_BUILTIN(ZX_BUILTIN_ARRAY);
    return builtin_call(r, ZX_BUILTIN_ARRAY, &size, 1);
  }
  ZxValue result = heap(r, ZX_ARRAY, length);
  for (size_t i = 0; i < length; i++) {
    result.heap->items[i] = array_hole();
  }
  return result;
}

static ZxValue array_flat(ZxRuntime *r, ZxValue source, double depth) {
  size_t length = array_like_length(r, source);
  /* Flattened property indices can exceed the host address width on wasm32. */
  uint64_t written = 0;
  ZxValue live[] = {source, zx_array(r, NULL, 0)};
  ZxRoots roots = {r->roots, live, 2};
  r->roots = &roots;
  for (size_t i = 0; i < length; i++) {
    if (array_like_has(r, source, i)) {
      append_flat(r, live[1], array_like_item(r, source, i), depth, 0, &written);
    }
  }
  r->roots = roots.parent;
  return live[1];
}

/* WHOLE visits positions without an item too, as a numeric view's methods do after a
 * callback has shortened it. */
static ZxValue visit_array(ZxRuntime *r, unsigned core, ZxValue v, const ZxValue *args,
                           size_t n, bool whole) {
  size_t length = array_like_length(r, v), start = 0;
  uint64_t written = 0;
  if (!n || args[0].type != ZX_FUNCTION) {
    property_error(r, "array callback must be a function");
  }
  bool right = core == CORE_ARRAY_REDUCE_RIGHT || core == CORE_ARRAY_FIND_LAST ||
               core == CORE_ARRAY_FIND_LAST_INDEX;
  bool reduce = core == CORE_ARRAY_REDUCE || core == CORE_ARRAY_REDUCE_RIGHT;
  bool index = core == CORE_ARRAY_FIND_INDEX || core == CORE_ARRAY_FIND_LAST_INDEX;
  bool find = core == CORE_ARRAY_FIND || core == CORE_ARRAY_FIND_LAST;
  ZxValue output = zx_void();
  if (reduce) {
    while (n < 2 && start < length &&
           !array_like_has(r, v, right ? length - 1 - start : start)) {
      start++;
    }
    if (n < 2 && start == length) {
      property_error(r, "Reduce of empty array with no initial value");
    }
    output =
        n < 2 ? array_like_item(r, v, right ? length - 1 - start : start) : args[1];
    start += n < 2;
  } else if (core == CORE_ARRAY_MAP) {
    NumericView *view = as_view(v);
    output =
        view ? allocate_view(r, view->kind, length)
             : array_result(r, length, v.type != ZX_ARRAY || length == v.heap->length);
  } else if (core == CORE_ARRAY_FILTER || core == CORE_ARRAY_FLAT_MAP) {
    output = zx_array(r, NULL, 0);
  } else if (core == CORE_ARRAY_EVERY || core == CORE_ARRAY_SOME) {
    output = zx_boolean(core == CORE_ARRAY_EVERY);
  } else if (index) {
    output = zx_number(-1);
  }
  ZxValue live[] = {output, zx_void()};
  ZxRoots roots = {r->roots, live, 2};
  r->roots = &roots;
  RepeatedCall repeated;
  repeated_call(r, &repeated, args[0], reduce ? 4 : 3);
  for (size_t step = start; step < length; step++) {
    size_t i = right ? length - 1 - step : step;
    if (v.type == ZX_ARRAY && !v.heap->data && i < v.heap->length &&
        !is_hole(v.heap->items[i])) {
      live[1] = v.heap->items[i];
    } else if (!find && !index && !whole && !array_like_has(r, v, i)) {
      continue;
    } else {
      live[1] = array_like_item(r, v, i);
    }
    ZxValue call[] = {live[0], live[1], zx_number((double)i), v};
    ZxValue result = !reduce && n > 1
                         ? invoke_with_receiver(r, args[0], args[1], call + 1, 3)
                         : call_again(r, &repeated, call + !reduce, reduce ? 4 : 3);
    if (reduce) {
      live[0] = result;
    } else if (core == CORE_ARRAY_MAP && output.type == ZX_USERDATA) {
      view_write(as_view(output), i, result);
    } else if (core == CORE_ARRAY_MAP) {
      create_array_element(r, output, i, result);
    } else if (core == CORE_ARRAY_FLAT_MAP) {
      append_flat(r, output, result, 1, 0, &written);
    } else if (core != CORE_ARRAY_EACH &&
               zx_truth(result) != (core == CORE_ARRAY_EVERY)) {
      if (core == CORE_ARRAY_FILTER) {
        create_array_element(r, output, written++, live[1]);
        continue;
      }
      live[0] = index  ? zx_number((double)i)
                : find ? live[1]
                       : zx_boolean(core == CORE_ARRAY_SOME);
      break;
    }
  }
  r->roots = roots.parent;
  return live[0];
}

static int array_after(ZxRuntime *r, ZxValue a, ZxValue b, RepeatedCall *compare,
                       bool numeric) {
  if (a.type == ZX_VOID || b.type == ZX_VOID) {
    return a.type == ZX_VOID && b.type != ZX_VOID;
  }
  if (compare->function.type == ZX_FUNCTION) {
    ZxValue pair[] = {a, b};
    ZxValue result = call_again(r, compare, pair, 2);
    return (result.type == ZX_NUMBER ? result.number : property_number(r, result)) > 0;
  }
  if (numeric) {
    if (big_data(a) && big_data(b)) {
      return big_compare(big_data(a), big_data(b)) > 0;
    }
    if (isnan(a.number) || isnan(b.number)) {
      return isnan(a.number) && !isnan(b.number);
    }
    if (a.number == 0 && b.number == 0) {
      return !signbit(a.number) && signbit(b.number);
    }
    return a.number > b.number;
  }
  ZxValue left = zx_text(r, a);
  ZxRoots roots = {r->roots, &left, 1};
  r->roots = &roots;
  ZxValue right = zx_text(r, b);
  r->roots = roots.parent;
  return zx_string_order(left, right) > 0;
}

/* A stable merge compares a snapshot. Writes by the comparator cannot move or
 * invalidate pending input. Only the original prefix is written back. */
static void delete_array_like(ZxRuntime *, ZxValue, size_t);

static ZxValue sort_array(ZxRuntime *r, ZxValue v, ZxValue compare, bool copy,
                          bool numeric) {
  if (compare.type != ZX_VOID && compare.type != ZX_FUNCTION) {
    property_error(r, "sort comparator must be a function");
  }
  ZxValue live[] = {heap(r, ZX_ARRAY, 0), zx_void(), v, compare};
  ZxRoots roots = {r->roots, live, 4};
  r->roots = &roots;
  size_t length = array_like_length(r, v);
  if (copy && length > UINT32_MAX) {
    numeric_range_error(r, "invalid array length");
  }
  /* sort skips absent indices. toSorted reads through holes. Grow the snapshot
   * as we go so a sparse receiver's length need not fit in a dense buffer. */
  ZxHeap *items = live[0].heap;
  for (size_t i = 0; i < length; i++) {
    if (copy || array_like_has(r, v, i)) {
      ZxValue item = array_like_item(r, v, i);
      zx_reserve_values(r, items, items->length + 1);
      items->items[items->length++] = item;
    }
  }
  size_t count = items->length;
  live[1] = heap(r, ZX_ARRAY, count);
  RepeatedCall repeated;
  repeated_call(r, &repeated, compare, 2);
  for (size_t width = 1; width < count; width *= 2) {
    ZxValue *src = live[0].heap->items, *dest = live[1].heap->items;
    for (size_t first = 0; first < count; first += 2 * width) {
      size_t middle = first + width < count ? first + width : count;
      size_t end = middle + width < count ? middle + width : count;
      size_t left = first, right = middle;
      for (size_t at = first; at < end; at++) {
        if (right < end && (left == middle || array_after(r, src[left], src[right],
                                                          &repeated, numeric))) {
          dest[at] = src[right++];
        } else {
          dest[at] = src[left++];
        }
      }
    }
    ZxValue swap = live[0];
    live[0] = live[1];
    live[1] = swap;
  }
  if (!copy) {
    for (size_t i = 0; i < count; i++) {
      if (v.type == ZX_ARRAY && !v.heap->data && i < v.heap->length &&
          !is_hole(v.heap->items[i])) {
        v.heap->items[i] = live[0].heap->items[i];
      } else {
        zx_set(r, v, zx_number(i), live[0].heap->items[i]);
      }
    }
    for (size_t i = count; i < length; i++) {
      delete_array_like(r, v, i);
    }
  }
  r->roots = roots.parent;
  return copy ? live[0] : v;
}

static void delete_array_like(ZxRuntime *r, ZxValue obj, size_t index) {
  ZxValue args[] = {obj, zx_number(index)};
  ZX_MAKES_BUILTIN(ZX_BUILTIN_DELETE);
  reflection_builtin(r, ZX_BUILTIN_DELETE, args, 2);
}

/* An array with descriptors must observe each Has, Get, Set and Delete, including a
 * final length write when the size is unchanged. */
static ZxValue edit_record_array(ZxRuntime *r, unsigned core, ZxValue v, size_t length,
                                 size_t first, size_t remove, const ZxValue *args,
                                 size_t n) {
  size_t size = length - remove + n;
  ZxValue result = core == CORE_ARRAY_SPLICE ? array_result(r, remove, 0)
                   : remove                  ? array_like_item(r, v, first)
                                             : zx_void();
  ZxRoots roots = {r->roots, &result, 1};
  r->roots = &roots;
  for (size_t i = 0; core == CORE_ARRAY_SPLICE && i < remove; i++) {
    if (array_like_has(r, v, first + i)) {
      create_array_element(r, result, i, array_like_item(r, v, first + i));
    }
  }
  if (remove != n) {
    size_t tail = length - first - remove;
    for (size_t i = 0; i < tail; i++) {
      size_t offset = first + (n > remove ? tail - 1 - i : i);
      if (array_like_has(r, v, offset + remove)) {
        zx_set(r, v, zx_number((double)(offset + n)),
               array_like_item(r, v, offset + remove));
      } else {
        delete_array_like(r, v, offset + n);
      }
    }
    for (size_t i = length; i > size; i--) {
      delete_array_like(r, v, i - 1);
    }
  }
  for (size_t i = 0; i < n; i++) {
    zx_set(r, v, zx_number((double)(first + i)), args[i]);
  }
  zx_set(r, v, zx_utf8(r, "length"), zx_number((double)size));
  r->roots = roots.parent;
  return result;
}

/* pop, shift, push, unshift and splice replace items at one place. */
static ZxValue edit_array(ZxRuntime *r, unsigned core, ZxValue v, const ZxValue *args,
                          size_t n) {
  size_t length = array_length(r, v), first = 0, remove = 0;
  int insert = core == CORE_ARRAY_PUSH || core == CORE_ARRAY_UNSHIFT;
  if (core == CORE_ARRAY_SPLICE) {
    first = array_position(args, n, 0, 0, length);
    remove = n < 2 ? n * (length - first) : 0;
    if (n > 1 && args[1].type == ZX_NUMBER && args[1].number > 0) {
      remove = (size_t)fmin(trunc(args[1].number), (double)(length - first));
    }
    args += n < 2 ? n : 2;
    n -= n < 2 ? n : 2;
  } else if (insert) {
    first = core == CORE_ARRAY_PUSH ? length : 0;
  } else {
    remove = length != 0;
    first = core == CORE_ARRAY_POP ? length - remove : 0;
    n = 0;
  }
  size_t size = length - remove + n, tail = length - first - remove;
  if (!dense_array(r, v)) {
    ZxValue removed = edit_record_array(r, core, v, length, first, remove, args, n);
    return insert ? zx_number((double)size) : removed;
  }
  if (n > UINT32_MAX - (length - remove)) {
    numeric_range_error(r, "invalid array length");
  }
  ZxValue result = insert                      ? zx_number((double)size)
                   : core == CORE_ARRAY_SPLICE ? heap(r, ZX_ARRAY, remove)
                   : remove                    ? array_item(v.heap, first)
                                               : zx_void();
  if (core == CORE_ARRAY_SPLICE && remove) {
    memcpy(result.heap->items, v.heap->items + first, remove * sizeof(ZxValue));
  }
  zx_reserve_values(r, v.heap, size);
  ZxValue *place = v.heap->items + first;
  if (tail && n != remove) {
    memmove(place + n, place + remove, tail * sizeof *place);
  }
  if (n) {
    memcpy(place, args, n * sizeof *place);
  }
  v.heap->length = size;
  return result;
}

enum IteratorKind { ITER_ARRAY = 1, ITER_STRING, ITER_MAP, ITER_SET };

static ZxValue iterator_object(ZxRuntime *, enum IteratorKind, ZxValue);
static ZxValue iterator_step(ZxRuntime *, int, ZxValue);

/* The iterator observes the source length on each advance. Once exhausted,
 * it must remain exhausted even if the source later grows. */
static ZxValue array_next(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t count) {
  (void)args;
  (void)count;
  ZxValue *state = fn.heap->items;
  ZxValue source = state[0], index = state[1], mode = state[2], item = zx_void();
  NumericView *view = as_view(source);
  if (view && !refresh_view(view)) {
    property_error(r, "out-of-bounds typed array");
  }
  bool done =
      source.type == ZX_VOID || index.number >= (double)array_like_length(r, source);
  if (done) {
    state[0] = zx_void();
  } else {
    state[1] = zx_number(index.number + 1);
    if (mode.number == CORE_ARRAY_KEYS) {
      item = index;
    } else {
      item = array_like_item(r, source, (size_t)index.number);
      if (mode.number == CORE_ARRAY_ENTRIES) {
        ZxValue pair[] = {index, item};
        item = zx_array(r, pair, 2);
      }
    }
  }
  return iterator_step(r, done, item);
}

static ZxValue array_iterator(ZxRuntime *r, unsigned core, ZxValue source) {
  ZxValue captures[] = {source, zx_number(0), zx_number(core)};
  return iterator_object(r, ITER_ARRAY, zx_native_closure(r, array_next, captures, 3));
}

static ZxValue iterator_direct(ZxRuntime *, ZxValue);
static int parentless_items(ZxRuntime *, ZxValue *);
static int copy_array_values(ZxRuntime *, ZxValue, ZxValue);
static ZxValue iterator_invoke(ZxRuntime *, ZxValue, ZxValue);
static int iterator_read(ZxRuntime *, ZxValue, ZxValue *);
static void close_and_throw(ZxRuntime *, ZxValue, ZxValue);

/* Read the iterator method before construction, and open it afterwards.
 * The result constructor receives a length only for array-like input. */
static ZxValue array_from_fill(ZxRuntime *r, ZxValue fn, const ZxValue *args,
                               size_t n) {
  ZxValue *state = fn.heap->items;
  ZxValue source = args[0], mapper = n > 1 ? args[1] : zx_void();
  ZxValue receiver = n > 2 ? args[2] : zx_void();
  ZxValue constructor = state[0];
  int custom =
      is_constructor(r, constructor) && constructor.heap->builtin != ZX_BUILTIN_ARRAY;
  ZxValue method = state[1] = well_known_get(r, source, "iterator");
  /* A list without a parent is read by its positions below. */
  int own =
      method.type == ZX_VOID && source.type != ZX_ARRAY && parentless_items(r, &source);
  int iterable = own || (method.type != ZX_VOID && method.type != ZX_NULL);
  if (own) {
    state[1] = source;
  } else if (iterable && method.type != ZX_FUNCTION) {
    property_error(r, "Array.from requires a callable iterator method");
  }
  size_t length = iterable ? 0 : array_like_length(r, source);
  if (!custom && length > UINT32_MAX) {
    ZxValue message = zx_utf8(r, "invalid array length");
    zx_throw(r, error_new(r, ZX_BUILTIN_RANGE_ERROR, &message, 1));
  }
  if (custom) {
    ZxValue size = zx_number(length);
    ZxValue params[] = {constructor, zx_array(r, &size, !iterable)};
    state[2] = construct_value(r, params[0], params[1], params[0]);
  } else {
    state[2] = zx_array(r, NULL, 0);
  }
  ZxValue result = state[2];
  if (iterable) {
    state[3] = iterator_direct(r, own ? source : iterator_invoke(r, source, method));
    if (!custom && mapper.type == ZX_VOID && copy_array_values(r, state[3], result)) {
      return result;
    }
  }
  size_t i = 0;
  for (;; i++) {
    if (iterable) {
      if (!iterator_read(r, state[3], &state[4])) {
        break;
      }
    } else if (i < length) {
      state[4] = array_like_item(r, source, i);
    } else {
      break;
    }
    ZxValue index = zx_number(i);
    if (mapper.type == ZX_FUNCTION) {
      ZxValue call[] = {state[4], index};
      state[4] = mapper.heap->builtin >= 0
                     ? array_callback(r, mapper, call, 2)
                     : invoke_with_receiver(r, mapper, receiver, call, 2);
    }
    if (custom) {
      ZxValue keys[] = {zx_utf8(r, "value"), zx_utf8(r, "writable"),
                        zx_utf8(r, "enumerable"), zx_utf8(r, "configurable")};
      ZxValue values[] = {state[4], zx_boolean(1), zx_boolean(1), zx_boolean(1)};
      ZxValue spec = zx_object(r, keys, values, 4);
      if (!apply_descriptor(r, result, zx_text(r, index), spec)) {
        property_error(r, "cannot create Array.from result property");
      }
    } else {
      put_array_index(r, result, i, state[4]);
    }
  }
  if (custom) {
    zx_set(r, result, zx_utf8(r, "length"), zx_number(i));
  }
  return result;
}

static ZxValue array_from_constructor(ZxRuntime *r, ZxValue constructor,
                                      const ZxValue *args, size_t n) {
  if (!n || args[0].type == ZX_NULL || args[0].type == ZX_VOID) {
    property_error(r, "Array.from needs a source");
  }
  if (n > 1 && args[1].type != ZX_VOID && args[1].type != ZX_FUNCTION) {
    property_error(r, "Array.from mapper must be a function");
  }
  ZxValue state[5] = {constructor};
  ZxValue fill = zx_native_closure(r, array_from_fill, state, 5), result;
  ZxRoots roots = {r->roots, &fill, 1};
  r->roots = &roots;
  if (!zx_protected_call(r, fill, args, n, &result)) {
    close_and_throw(r, fill.heap->items[3], result);
  }
  r->roots = roots.parent;
  return result;
}

static ZxValue array_from(ZxRuntime *r, const ZxValue *args, size_t n) {
  return array_from_constructor(r, zx_void(), args, n);
}

/* A large new Array(n) starts with just a logical length. A full fill
 * materializes every element, so reserve the dense slots once instead of
 * allocating a property name and descriptor lookup for every index. */
static int fill_new_sparse_array(ZxRuntime *r, ZxValue obj, size_t length,
                                 ZxValue value) {
  if (obj.type != ZX_ARRAY || obj.heap->length || !obj.heap->data ||
      obj.heap->builtin || obj.heap->array_prototype || !length ||
      length > SIZE_MAX / sizeof(ZxValue)) {
    return 0;
  }
  ZxHeap *fields = obj.heap->data;
  if (fields->length != 1 || fields->data || !named(fields->keys[0], "length") ||
      fields->items[0].type != ZX_NUMBER || fields->items[0].number != (double)length ||
      !plain_array_chain(r)) {
    return 0;
  }
  zx_reserve_values(r, obj.heap, length);
  for (size_t i = 0; i < length; ++i) {
    obj.heap->items[i] = value;
  }
  obj.heap->length = length;
  obj.heap->data = NULL;
  return 1;
}

static ZxValue array_fill(ZxRuntime *r, ZxValue v, const ZxValue *args, size_t n) {
  size_t length = array_length(r, v);
  size_t i = array_position(args, n, 1, 0, length);
  size_t end = array_position(args, n, 2, length, length);
  ZxValue value = n ? args[0] : zx_void();
  if (!i && end == length && fill_new_sparse_array(r, v, length, value)) {
    return v;
  }
  int dense = dense_array(r, v);
  for (; i < end; i++) {
    if (dense) {
      v.heap->items[i] = value;
    } else {
      zx_set(r, v, zx_number((double)i), value);
    }
  }
  return v;
}

static ZxValue array_copy_within(ZxRuntime *r, ZxValue v, const ZxValue *args,
                                 size_t n) {
  size_t length = array_length(r, v);
  size_t to = array_position(args, n, 0, 0, length);
  size_t start = array_position(args, n, 1, 0, length);
  size_t end = array_position(args, n, 2, length, length);
  size_t count = end > start ? end - start : 0;
  count = count > length - to ? length - to : count;
  int backwards = start < to && to < start + count;
  for (size_t i = 0; i < count; i++) {
    size_t j = backwards ? count - i - 1 : i;
    if (array_like_has(r, v, start + j)) {
      zx_set(r, v, zx_number((double)(to + j)), array_like_item(r, v, start + j));
    } else {
      delete_array_like(r, v, to + j);
    }
  }
  return v;
}

static ZxValue array_slice(ZxRuntime *r, ZxValue v, const ZxValue *args, size_t n) {
  size_t length = array_length(r, v);
  size_t start = array_position(args, n, 0, 0, length);
  size_t end = array_position(args, n, 1, length, length);
  size_t count = end > start ? end - start : 0;
  if (dense_array(r, v)) {
    if (count <= 8) {
      return zx_array(r, count ? v.heap->items + start : NULL, count);
    }
    /* Outside inline storage the copy overwrites every slot. Reserve once,
     * with room for a single append, and publish only initialized values. */
    ZxValue copy = zx_array(r, NULL, 0);
    size_t extra = count < SIZE_MAX / sizeof(ZxValue);
    zx_reserve_values(r, copy.heap, count + extra);
    memcpy(copy.heap->items, v.heap->items + start, count * sizeof(ZxValue));
    copy.heap->length = count;
    return copy;
  }
  ZxValue result = array_result(r, count, 0);
  ZxRoots roots = {r->roots, &result, 1};
  r->roots = &roots;
  for (size_t i = 0; i < count; i++) {
    if (array_like_has(r, v, start + i)) {
      create_array_element(r, result, i, array_like_item(r, v, start + i));
    }
  }
  r->roots = roots.parent;
  return result;
}

/* with and toSpliced copy an array and read through its holes. */
static ZxValue array_replaced(ZxRuntime *r, unsigned core, ZxValue v,
                              const ZxValue *args, size_t n) {
  size_t length = array_length(r, v), first = 0, remove = 1, count = 1;
  if (core == CORE_ARRAY_WITH) {
    double index = n && !isnan(args[0].number) && args[0].type == ZX_NUMBER
                       ? trunc(args[0].number)
                       : 0;
    index += index < 0 ? (double)length : 0;
    if (!(index >= 0 && index < (double)length)) {
      numeric_range_error(r, "array replacement index out of range");
    }
    first = (size_t)index;
  } else {
    first = array_position(args, n, 0, 0, length);
    remove = n < 2 ? n * (length - first) : 0;
    if (n > 1 && args[1].type == ZX_NUMBER && args[1].number > 0) {
      remove = (size_t)fmin(trunc(args[1].number), (double)(length - first));
    }
    count = n > 2 ? n - 2 : 0;
  }
  if (count > UINT32_MAX - (length - remove)) {
    numeric_range_error(r, "invalid array length");
  }
  ZxValue result = heap(r, ZX_ARRAY, length - remove + count);
  ZxRoots roots = {r->roots, &result, 1};
  r->roots = &roots;
  for (size_t i = 0; i < first; i++) {
    result.heap->items[i] = array_like_item(r, v, i);
  }
  for (size_t i = 0; i < count; i++) {
    size_t from = core == CORE_ARRAY_WITH ? 1 : i + 2;
    result.heap->items[first + i] = from < n ? args[from] : zx_void();
  }
  for (size_t i = first + remove; i < length; i++) {
    result.heap->items[i - remove + count] = array_like_item(r, v, i);
  }
  r->roots = roots.parent;
  return result;
}

static ZxValue array_reversed(ZxRuntime *r, ZxValue obj, int copy) {
  size_t length = array_length(r, obj);
  if (copy && length > UINT32_MAX) {
    numeric_range_error(r, "invalid array length");
  }
  ZxValue live[] = {copy ? heap(r, ZX_ARRAY, length) : obj, zx_void(), zx_void()};
  ZxRoots roots = {r->roots, live, 3};
  r->roots = &roots;
  for (size_t lower = 0; lower < (copy ? length : length / 2); lower++) {
    size_t upper = length - lower - 1;
    if (copy) {
      live[0].heap->items[lower] = array_like_item(r, obj, upper);
      continue;
    }
    int has_lower = array_like_has(r, obj, lower);
    if (has_lower) {
      live[1] = array_like_item(r, obj, lower);
    }
    int has_upper = array_like_has(r, obj, upper);
    if (has_upper) {
      live[2] = array_like_item(r, obj, upper);
      zx_set(r, obj, zx_number(lower), live[2]);
    } else if (has_lower) {
      delete_array_like(r, obj, lower);
    }
    if (has_lower) {
      zx_set(r, obj, zx_number(upper), live[1]);
    } else if (has_upper) {
      delete_array_like(r, obj, upper);
    }
  }
  r->roots = roots.parent;
  return live[0];
}

/* Appends each operand, and the items of each one that is an array. */
static ZxValue array_concat(ZxRuntime *r, ZxValue source, const ZxValue *args,
                            size_t count) {
  ZxValue result = zx_array(r, NULL, 0);
  ZxRoots roots = {r->roots, &result, 1};
  r->roots = &roots;
  size_t written = 0;
  for (size_t i = 0; i <= count; i++) {
    ZxValue item = i ? args[i - 1] : source;
    int spread = item.type == ZX_ARRAY;
    size_t length = spread ? array_length(r, item) : 1;
    if (length > UINT32_MAX - written) {
      numeric_range_error(r, "invalid array length");
    }
    if (written == result.heap->length && !result.heap->data &&
        (!spread || dense_array(r, item))) {
      zx_reserve_values(r, result.heap, written + length);
      if (length) {
        memcpy(result.heap->items + written, spread ? item.heap->items : &item,
               length * sizeof item);
      }
      result.heap->length = written + length;
    } else {
      for (size_t j = 0; j < length; ++j) {
        if (!spread || array_like_has(r, item, j)) {
          create_array_element(r, result, written + j,
                               spread ? array_like_item(r, item, j) : item);
        }
      }
      zx_set(r, result, zx_utf8(r, "length"), zx_number((double)(written + length)));
    }
    written += length;
  }
  r->roots = roots.parent;
  return result;
}

/* A fresh rest array has no own properties. A visible prototype may have
   replaced unshift or installed inherited index accessors. Inspect only raw
   data here. A miss must leave all observable lookup work to the call. */
static int no_index_properties(ZxValue fields) {
  if (fields.type == ZX_VOID) {
    return 1;
  }
  if (fields.type != ZX_OBJECT) {
    return 0;
  }
  for (size_t i = 0; i < fields.heap->length; i++) {
    size_t index;
    if (array_key(fields.heap->keys[i], &index)) {
      return 0;
    }
  }
  return 1;
}

static int plain_array_chain(ZxRuntime *r) {
  ZxValue array = known_prototype(r, PARENT_LIST),
          object = known_prototype(r, PARENT_RECORD);
  if (array.type != ZX_VOID) {
    if (array.type != ZX_ARRAY || array.heap->length || array.heap->array_prototype ||
        !no_index_properties(array_fields(r, array, 0))) {
      return 0;
    }
    ZxValue parent = explicit_parent(r, array);
    if (parent.type != ZX_VOID && parent.type != ZX_NULL && !equal(parent, object)) {
      return 0;
    }
  }
  if (object.type == ZX_VOID) {
    return 1;
  }
  if (!no_index_properties(object)) {
    return 0;
  }
  ZxValue parent = parent_record(r, object);
  return parent.type == ZX_VOID || parent.type == ZX_NULL;
}

/* Whether the constructor of an array can decide the class of a result. */
static int classed_array(ZxRuntime *r, ZxValue v) {
  return v.heap->array_prototype ||
         (v.heap->data &&
          (explicit_parent(r, v).type != ZX_VOID ||
           own_field(r, array_fields(r, v, 0), zx_utf8(r, "constructor"))));
}

/* An object that the source language may ask whether to spread it. */
static int plain_item(ZxRuntime *r, ZxValue item) {
  return !proxy_object(item) ||
         (!is_exotic(item) &&
          (!ZX_EXISTS(ZX_PART_SYMBOL) ||
           !zx_has(r, item, well_known_key(r, "isConcatSpreadable"))));
}

/* The array's own join makes its text, also where no code names that method. */
static ZxValue array_text(ZxRuntime *r, ZxValue v) {
  ZxValue key = zx_utf8(r, "join"), join = zx_get(r, v, key);
  if (join.type == ZX_FUNCTION) {
    return invoke_with_receiver(r, join, v, NULL, 0);
  }
  return method_find(r, value_kind(v), key) ? object_tag(r, v)
                                            : array_join(r, v, zx_void());
}

static ZxValue array_at(ZxRuntime *r, ZxValue v, const ZxValue *args, size_t n) {
  double length = (double)array_like_length(r, v);
  double at = n && args[0].type == ZX_NUMBER && !isnan(args[0].number)
                  ? trunc(args[0].number)
                  : 0;
  at += at < 0 ? length : 0;
  return at >= 0 && at < length ? array_like_item(r, v, (size_t)at) : zx_void();
}

/* Whether the operands that are positions or counts are numbers or missing. */
static int plain_positions(unsigned core, const ZxValue *args, size_t n) {
  /* These operands, by bit. */
  static const unsigned char positions[CORE_KIND] = {
      [CORE_ARRAY_AT - CORE_ARRAY] = 1,
      [CORE_ARRAY_SLICE - CORE_ARRAY] = 3,
      [CORE_ARRAY_INCLUDES - CORE_ARRAY] = 2,
      [CORE_ARRAY_INDEX - CORE_ARRAY] = 2,
      [CORE_ARRAY_LAST_INDEX - CORE_ARRAY] = 2,
      [CORE_ARRAY_FLAT - CORE_ARRAY] = 1,
      [CORE_ARRAY_WITH - CORE_ARRAY] = 1,
      [CORE_ARRAY_TO_SPLICED - CORE_ARRAY] = 3,
      [CORE_ARRAY_SPLICE - CORE_ARRAY] = 3,
      [CORE_ARRAY_FILL - CORE_ARRAY] = 6,
      [CORE_ARRAY_COPY_WITHIN - CORE_ARRAY] = 7,
      [CORE_VIEW_SUBARRAY - CORE_VIEW] = 3,
      [CORE_VIEW_SET - CORE_VIEW] = 2};
  for (size_t i = 0; i < n && i < 3; i++) {
    if (positions[core % CORE_KIND] >> i & 1 && args[i].type != ZX_NUMBER &&
        args[i].type != ZX_VOID) {
      return 0;
    }
  }
  return 1;
}

/* The engine's part of an array method: an array and operands that need no
 * conversion. Everything else belongs to the source language. */
static int array_core(ZxRuntime *r, unsigned core, ZxValue v, const ZxValue *args,
                      size_t n, ZxValue *out) {
  if (!plain_positions(core, args, n)) {
    return 0;
  }
  if (template_array(v) && core >= CORE_ARRAY_POP && core <= CORE_ARRAY_COPY_WITHIN) {
    property_error(r, "cannot modify a frozen template array");
  }
  switch (core) {
  case CORE_ARRAY_SLICE:
  case CORE_ARRAY_FILTER:
  case CORE_ARRAY_MAP:
  case CORE_ARRAY_FLAT_MAP:
  case CORE_ARRAY_FLAT:
  case CORE_ARRAY_CONCAT:
  case CORE_ARRAY_SPLICE:
    if (classed_array(r, v)) {
      return 0;
    }
  }
  switch (core) {
  case CORE_ARRAY_KEYS:
  case CORE_ARRAY_VALUES:
  case CORE_ARRAY_ENTRIES:
    ZX_ONLY_METHODS(CORE_ARRAY_KEYS, CORE_ARRAY_ENTRIES);
    *out = array_iterator(r, core, v);
    return 1;
  case CORE_ARRAY_AT:
    ZX_ONLY_METHOD(CORE_ARRAY_AT);
    *out = array_at(r, v, args, n);
    return 1;
  case CORE_ARRAY_SLICE:
    ZX_ONLY_METHOD(CORE_ARRAY_SLICE);
    *out = array_slice(r, v, args, n);
    return 1;
  case CORE_ARRAY_INCLUDES:
  case CORE_ARRAY_INDEX:
  case CORE_ARRAY_LAST_INDEX:
    ZX_ONLY_METHODS(CORE_ARRAY_INCLUDES, CORE_ARRAY_LAST_INDEX);
    *out = array_search(r, core, v, args, n);
    return 1;
  case CORE_ARRAY_FLAT:
    ZX_ONLY_METHOD(CORE_ARRAY_FLAT);
    *out = array_flat(r, v, n && args[0].type == ZX_NUMBER ? args[0].number : 1);
    return 1;
  case CORE_ARRAY_CONCAT:
    ZX_ONLY_METHOD(CORE_ARRAY_CONCAT);
    for (size_t i = 0; i <= n; i++) {
      if (!plain_item(r, i ? args[i - 1] : v)) {
        return 0;
      }
    }
    *out = array_concat(r, v, args, n);
    return 1;
  case CORE_ARRAY_WITH:
  case CORE_ARRAY_TO_SPLICED:
    ZX_ONLY_IF(ZX_USES_METHOD(CORE_ARRAY_WITH) ||
               ZX_USES_METHOD(CORE_ARRAY_TO_SPLICED));
    *out = array_replaced(r, core, v, args, n);
    return 1;
  case CORE_ARRAY_REVERSE:
  case CORE_ARRAY_TO_REVERSED:
    ZX_ONLY_IF(ZX_USES_METHOD(CORE_ARRAY_REVERSE) ||
               ZX_USES_METHOD(CORE_ARRAY_TO_REVERSED));
    *out = array_reversed(r, v, core == CORE_ARRAY_TO_REVERSED);
    return 1;
  case CORE_ARRAY_SORT:
  case CORE_ARRAY_TO_SORTED:
    ZX_ONLY_IF(ZX_USES_METHOD(CORE_ARRAY_SORT) || ZX_USES_METHOD(CORE_ARRAY_TO_SORTED));
    *out =
        sort_array(r, v, n ? args[0] : zx_void(), core == CORE_ARRAY_TO_SORTED, false);
    return 1;
  case CORE_ARRAY_POP:
  case CORE_ARRAY_SHIFT:
  case CORE_ARRAY_PUSH:
  case CORE_ARRAY_UNSHIFT:
  case CORE_ARRAY_SPLICE:
    ZX_ONLY_METHODS(CORE_ARRAY_POP, CORE_ARRAY_SPLICE);
    *out = edit_array(r, core, v, args, n);
    return 1;
  case CORE_ARRAY_FILL:
    ZX_ONLY_METHOD(CORE_ARRAY_FILL);
    *out = array_fill(r, v, args, n);
    return 1;
  case CORE_ARRAY_COPY_WITHIN:
    ZX_ONLY_METHOD(CORE_ARRAY_COPY_WITHIN);
    *out = array_copy_within(r, v, args, n);
    return 1;
  case CORE_ARRAY_JOIN:
    ZX_ONLY_METHOD(CORE_ARRAY_JOIN);
    if (n && args[0].type != ZX_STRING && args[0].type != ZX_VOID) {
      return 0;
    }
    *out = array_join(r, v, n ? args[0] : zx_void());
    return 1;
  case CORE_ARRAY_TEXT:
    ZX_ONLY_METHOD(CORE_ARRAY_TEXT);
    *out = array_text(r, v);
    return 1;
  default:
    if (core < CORE_ARRAY_FIND || core > CORE_ARRAY_REDUCE_RIGHT) {
      return 0;
    }
    ZX_ONLY_METHODS(CORE_ARRAY_FIND, CORE_ARRAY_REDUCE_RIGHT);
    *out = visit_array(r, core, v, args, n, false);
    return 1;
  }
}

static ZxValue typed_static(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  return typed_create(r, 0, (int)fn.heap->items[0].number, zx_void(), args, n);
}

/* TypedArray.from collects iterables before constructing the destination.
 * Array-like inputs instead expose each indexed read during the mapping loop.
 * Keep the original length even when mapping or conversion resizes a view. */
static ZxValue typed_create(ZxRuntime *r, int kind, int op, ZxValue ctor,
                            const ZxValue *args, size_t n) {
  if (!kind && ctor.type != ZX_FUNCTION) {
    property_error(r, "expected a typed array constructor");
  }
  ZxValue source = n ? args[0] : zx_void();
  ZxValue mapper = n > 1 && op == ZX_TA_FROM ? args[1] : zx_void();
  if (mapper.type != ZX_VOID && mapper.type != ZX_FUNCTION) {
    property_error(r, "typed array mapper must be a function");
  }
  ZxValue live[4] = {zx_void(), zx_void(), zx_void(), zx_void()};
  ZxRoots roots = {r->roots, live, 4};
  r->roots = &roots;
  size_t length = n;
  if (op == ZX_TA_FROM) {
    if (source.type == ZX_NULL || source.type == ZX_VOID) {
      property_error(r, "TypedArray.from needs a source");
    }
    ZxValue method = well_known_get(r, source, "iterator");
    int own = method.type == ZX_VOID && parentless_items(r, &source);
    if (own || (method.type != ZX_VOID && method.type != ZX_NULL)) {
      live[0] = source;
      live[0] = iterator_direct(r, own ? source : iterator_invoke(r, source, method));
      source = live[1] = zx_array(r, NULL, 0);
      while (iterator_read(r, live[0], &live[2])) {
        put_array_index(r, source, source.heap->length, live[2]);
      }
    }
    length = array_like_length(r, source);
  }
  if (kind) {
    live[3] = allocate_view(r, kind, length);
  } else {
    ZxValue size = zx_number(length);
    ZxValue params[] = {ctor, zx_array(r, &size, 1)};
    live[3] = construct_value(r, params[0], params[1], params[0]);
  }
  NumericView *dest = as_view(live[3]);
  if (!dest || !refresh_view(dest) || dest->length < length) {
    property_error(r, "expected a typed array of sufficient length");
  }
  for (size_t i = 0; i < length; i++) {
    live[2] = op == ZX_TA_OF ? args[i] : array_like_item(r, source, i);
    if (mapper.type == ZX_FUNCTION) {
      ZxValue params[] = {live[2], zx_number(i)};
      live[2] =
          mapper.heap->builtin >= 0
              ? array_callback(r, mapper, params, 2)
              : invoke_with_receiver(r, mapper, n > 2 ? args[2] : zx_void(), params, 2);
    }
    view_write(dest, i, live[2]);
  }
  r->roots = roots.parent;
  return live[3];
}

/* Whether the source language chose the class of VIEW's results. */
static int classed_view(ZxRuntime *r, ZxValue value) {
  return value.heap->items[1].type != ZX_VOID ||
         own_field(r, property_storage(r, value, 0), zx_utf8(r, "constructor"));
}

/* The elements from the first position up to the second one, in the same bytes for
 * SUBARRAY and otherwise in a copy. */
static ZxValue view_part(ZxRuntime *r, unsigned core, NumericView *view,
                         const ZxValue *args, size_t n) {
  size_t start = array_position(args, n, 0, 0, view->length);
  size_t end = array_position(args, n, 1, view->length, view->length);
  size_t count = end > start ? end - start : 0;
  if (core == CORE_VIEW_SUBARRAY) {
    ZxValue result = new_view(r, view->kind, view->buffer,
                              view->initial_offset + start * view->width, count);
    as_view(result)->tracking = view->tracking && (n < 2 || args[1].type == ZX_VOID);
    return result;
  }
  ZxValue copy = allocate_view(r, view->kind, count);
  memcpy(view_bytes(as_view(copy)), view_bytes(view) + start * view->width,
         count * view->width);
  return copy;
}

static void view_fill(NumericView *view, ZxValue item, const ZxValue *args, size_t n,
                      size_t length) {
  size_t start = array_position(args, n, 1, 0, length);
  size_t end = array_position(args, n, 2, length, length);
  end = end < view->length ? end : view->length;
  if (start < end) {
    view_write_converted(view, start, item);
    unsigned char *first = view_bytes(view) + start * view->width;
    for (size_t i = 1; i < end - start; i++) {
      memcpy(first + i * view->width, first, view->width);
    }
  }
}

/* A copy with ITEM at one position. Converting ITEM can have shortened the view. */
static ZxValue view_replaced(ZxRuntime *r, NumericView *view, ZxValue item, double at,
                             size_t length) {
  ZxRoots roots = {r->roots, &item, 1};
  r->roots = &roots;
  at = isnan(at) ? 0 : trunc(at);
  at += at < 0 ? (double)length : 0;
  if (!refresh_view(view) || at < 0 || at >= (double)view->length) {
    numeric_range_error(r, "typed array replacement index out of range");
  }
  ZxValue copy = allocate_view(r, view->kind, length);
  size_t kept = length < view->length ? length : view->length;
  memcpy(view_bytes(as_view(copy)), view_bytes(view), kept * view->width);
  for (size_t i = kept; i < length; i++) {
    view_write(as_view(copy), i, zx_void());
  }
  view_write_converted(as_view(copy), (size_t)at, item);
  r->roots = roots.parent;
  return copy;
}

#if defined(ZX_LINUX_TEXT_SSE2) || defined(ZX_TEXT_NEON)
/* Load both ends before either store. Reorder whole elements so NaN payloads
   and signed zero survive both in-place and out-of-place reversal. */
#ifdef ZX_LINUX_TEXT_SSE2
__attribute__((target("ssse3")))
#endif
static size_t
view_reverse_blocks(const unsigned char *src, unsigned char *dst, size_t n,
                    unsigned width) {
  typedef unsigned char Bytes __attribute__((vector_size(16)));
  Bytes shuffle = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
  shuffle ^= (unsigned char)(16 - width);
  size_t i = 0;
  for (; n - i * 2 >= 32; i += 16) {
    size_t j = n - i - 16;
#ifdef ZX_LINUX_TEXT_SSE2
    __asm__("movdqu %2, %%xmm0\n\tmovdqu %3, %%xmm1\n\t"
            "pshufb %4, %%xmm0\n\tpshufb %4, %%xmm1\n\t"
            "movdqu %%xmm1, %0\n\tmovdqu %%xmm0, %1"
            : "=m"(*(unsigned char(*)[16])(dst + i)),
              "=m"(*(unsigned char(*)[16])(dst + j))
            : "m"(*(const unsigned char(*)[16])(src + i)),
              "m"(*(const unsigned char(*)[16])(src + j)), "x"(shuffle)
            : "xmm0", "xmm1");
#elif defined(__aarch64__)
    __asm__ volatile("ldr q0, [%0]\n\tldr q1, [%1]\n\t"
                     "tbl v0.16b, {v0.16b}, %4.16b\n\ttbl v1.16b, {v1.16b}, %4.16b\n\t"
                     "str q1, [%2]\n\tstr q0, [%3]" ::"r"(src + i),
                     "r"(src + j), "r"(dst + i), "r"(dst + j), "w"(shuffle)
                     : "v0", "v1", "memory");
#else
    __asm__ volatile("vld1.8 {d0,d1}, [%0]\n\tvld1.8 {d2,d3}, [%1]\n\t"
                     "vtbl.8 d4, {d0,d1}, %e4\n\tvtbl.8 d5, {d0,d1}, %f4\n\t"
                     "vtbl.8 d0, {d2,d3}, %e4\n\tvtbl.8 d1, {d2,d3}, %f4\n\t"
                     "vst1.8 {d0,d1}, [%2]\n\tvst1.8 {d4,d5}, [%3]" ::"r"(src + i),
                     "r"(src + j), "r"(dst + i), "r"(dst + j), "w"(shuffle)
                     : "q0", "q1", "q2", "memory");
#endif
  }
  return i / width;
}
#endif

static void view_reverse(NumericView *view, NumericView *target) {
  size_t i = 0;
#if defined(ZX_LINUX_TEXT_SSE2) || defined(ZX_TEXT_NEON)
  if (view->span.data && target->span.data && view->length * view->width >= 32
#ifdef ZX_LINUX_TEXT_SSE2
      && __builtin_cpu_supports("ssse3")
#endif
  )
    i = view_reverse_blocks(view->span.data, target->span.data,
                            view->length * view->width, view->width);
#endif
  for (; i < (view->length + 1) / 2; i++) {
    unsigned char saved[8];
    size_t low = i * view->width, high = (view->length - i - 1) * view->width;
    memcpy(saved, view_bytes(view) + low, view->width);
    memmove(view_bytes(target) + low, view_bytes(view) + high, view->width);
    memcpy(view_bytes(target) + high, saved, view->width);
  }
}

/* Copies a plain array or another view. A list that hides elements or reads them
 * with a function belongs to the source language. */
static int view_set(ZxRuntime *r, NumericView *view, const ZxValue *args, size_t n) {
  ZxValue source = n ? args[0] : zx_void();
  if (!as_view(source) &&
      (source.type != ZX_ARRAY || source.heap->data || source.heap->array_prototype)) {
    return 0;
  }
  double at = n > 1 && args[1].type == ZX_NUMBER && !isnan(args[1].number)
                  ? trunc(args[1].number)
                  : 0;
  if (at < 0 || at > (double)view->length) {
    numeric_range_error(r, "source does not fit in typed array");
  }
  set_view(r, view, (size_t)at, source);
  return 1;
}

/* The engine's part of a typed array's method. */
static int view_core(ZxRuntime *r, unsigned core, ZxValue value, const ZxValue *args,
                     size_t n, ZxValue *out) {
  NumericView *view = as_view(value);
  /* The codecs read their options first. */
  if (!refresh_view(view) && core != CORE_VIEW_SUBARRAY && core < CORE_VIEW_BASE64) {
    property_error(r, "out-of-bounds typed array");
  }
  if (!plain_positions(core, args, n)) {
    return 0;
  }
  unsigned shared = core < CORE_VIEW_SUBARRAY ? core - CORE_KIND : core;
  if ((shared == CORE_ARRAY_COPY_WITHIN || shared == CORE_ARRAY_FILL ||
       shared == CORE_ARRAY_REVERSE || shared == CORE_ARRAY_SORT) &&
      immutable_elements(value)) {
    property_error(r, "immutable typed array");
  }
  if ((shared == CORE_ARRAY_SLICE || shared == CORE_ARRAY_FILTER ||
       shared == CORE_ARRAY_MAP || shared == CORE_VIEW_SUBARRAY) &&
      classed_view(r, value)) {
    return 0;
  }
  size_t length = view->length;
  *out = value;
  switch (shared) {
  case CORE_ARRAY_KEYS:
  case CORE_ARRAY_VALUES:
  case CORE_ARRAY_ENTRIES:
    ZX_ONLY_METHODS(CORE_ARRAY_KEYS, CORE_ARRAY_ENTRIES);
    *out = array_iterator(r, shared, value);
    return 1;
  case CORE_ARRAY_AT:
    ZX_ONLY_METHOD(CORE_ARRAY_AT);
    *out = array_at(r, value, args, n);
    return 1;
  case CORE_ARRAY_SLICE:
  case CORE_VIEW_SUBARRAY:
    ZX_ONLY_IF(ZX_USES_METHOD(CORE_ARRAY_SLICE) || ZX_USES_METHOD(CORE_VIEW_SUBARRAY));
    *out = view_part(r, shared, view, args, n);
    return 1;
  case CORE_ARRAY_INCLUDES:
  case CORE_ARRAY_INDEX:
  case CORE_ARRAY_LAST_INDEX:
    ZX_ONLY_METHODS(CORE_ARRAY_INCLUDES, CORE_ARRAY_LAST_INDEX);
    *out = array_search(r, shared, value, args, n);
    return 1;
  case CORE_ARRAY_WITH: {
    ZX_ONLY_METHOD(CORE_ARRAY_WITH);
    ZxValue item = view_value(view, n > 1 ? args[1] : zx_void());
    *out = view_replaced(r, view, item,
                         n && args[0].type == ZX_NUMBER ? args[0].number : 0, length);
    return 1;
  }
  case CORE_ARRAY_FILL: {
    ZX_ONLY_METHOD(CORE_ARRAY_FILL);
    ZxValue item = view_value(view, n ? args[0] : zx_void());
    if (!refresh_view(view)) {
      property_error(r, "out-of-bounds typed array");
    }
    view_fill(view, item, args, n, length);
    return 1;
  }
  case CORE_ARRAY_COPY_WITHIN: {
    ZX_ONLY_METHOD(CORE_ARRAY_COPY_WITHIN);
    size_t to = array_position(args, n, 0, 0, length);
    size_t start = array_position(args, n, 1, 0, length);
    size_t end = array_position(args, n, 2, length, length);
    size_t count = end > start ? end - start : 0;
    memmove(view_bytes(view) + to * view->width, view_bytes(view) + start * view->width,
            (count < length - to ? count : length - to) * view->width);
    return 1;
  }
  case CORE_ARRAY_TO_REVERSED:
    ZX_ONLY_METHOD(CORE_ARRAY_TO_REVERSED);
    *out = allocate_view(r, view->kind, length);
    view_reverse(view, as_view(*out));
    return 1;
  case CORE_ARRAY_REVERSE:
    ZX_ONLY_METHOD(CORE_ARRAY_REVERSE);
    view_reverse(view, view);
    return 1;
  case CORE_ARRAY_SORT:
  case CORE_ARRAY_TO_SORTED: {
    ZX_ONLY_IF(ZX_USES_METHOD(CORE_ARRAY_SORT) || ZX_USES_METHOD(CORE_ARRAY_TO_SORTED));
    ZxValue sorted =
        sort_array(r, view_snapshot(r, view), n ? args[0] : zx_void(), true, true);
    if (shared == CORE_ARRAY_TO_SORTED) {
      ZxRoots roots = {r->roots, &sorted, 1};
      r->roots = &roots;
      *out = allocate_view(r, view->kind, length);
      r->roots = roots.parent;
      set_view(r, as_view(*out), 0, sorted);
      return 1;
    }
    /* The comparison can have shortened the view. */
    for (size_t i = 0; i < length; i++) {
      view_write_converted(view, i, sorted.heap->items[i]);
    }
    return 1;
  }
  case CORE_ARRAY_JOIN:
    ZX_ONLY_METHOD(CORE_ARRAY_JOIN);
    if (n && args[0].type != ZX_STRING && args[0].type != ZX_VOID) {
      return 0;
    }
    *out = array_join(r, value, n ? args[0] : zx_void());
    return 1;
  case CORE_ARRAY_TEXT:
    ZX_ONLY_METHOD(CORE_ARRAY_TEXT);
    *out = array_text(r, value);
    return 1;
  case CORE_VIEW_SET:
    ZX_ONLY_METHOD(CORE_VIEW_SET);
    *out = zx_void();
    return view_set(r, view, args, n);
  case CORE_VIEW_BASE64:
  case CORE_VIEW_HEX:
  case CORE_VIEW_FROM_BASE64:
  case CORE_VIEW_FROM_HEX:
    ZX_ONLY_METHODS(CORE_VIEW_BASE64, CORE_VIEW_FROM_HEX);
    if (view->kind != ZX_TA_U8) {
      property_error(r, "expected a Uint8Array");
    }
    *out = shared <= CORE_VIEW_HEX
               ? encode_bytes(r, view, shared == CORE_VIEW_HEX, n ? args[0] : zx_void())
               : decode_view(r, view, shared == CORE_VIEW_FROM_HEX, args, n);
    return 1;
  default:
    if (shared < CORE_ARRAY_FIND || shared > CORE_ARRAY_REDUCE_RIGHT) {
      return 0;
    }
    ZX_ONLY_METHODS(CORE_ARRAY_FIND, CORE_ARRAY_REDUCE_RIGHT);
    *out = visit_array(r, shared, value, args, n, true);
    if (shared == CORE_ARRAY_FILTER) {
      ZxValue live[] = {*out, zx_void()};
      ZxRoots roots = {r->roots, live, 2};
      r->roots = &roots;
      live[1] = allocate_view(r, view->kind, live[0].heap->length);
      set_view(r, as_view(live[1]), 0, live[0]);
      r->roots = roots.parent;
      *out = live[1];
    }
    return 1;
  }
}

static ZxValue call_sequence_method(ZxRuntime *r, ZxValue fn, ZxValue receiver,
                                    const ZxValue *args, size_t n) {
  ZxValue name = fn.heap->items[1];
  int kind = (int)fn.heap->items[2].number;
  if (receiver.type == ZX_VOID || receiver.type == ZX_NULL) {
    property_error(r, "missing method receiver");
  }
  int type = kind < CORE_VIEW / CORE_KIND ? method_types[kind] : ZX_USERDATA;
  /* A borrowed method must not look up its name again on the receiver. */
  const ZxMethodEntry *entry = method_find(r, kind, name);
  if (entry) {
    unsigned core = entry->core;
    int self = core == CORE_TEXT_SELF || core / CORE_KIND == CORE_NUMBER / CORE_KIND;
    if ((type == ZX_NUMBER || type == ZX_STRING) && receiver.type == ZX_OBJECT &&
        receiver.heap->data && (self || entry->other.type != ZX_FUNCTION)) {
      receiver = ((ObjectIndex *)receiver.heap->data)->boxed;
    }
    /* The source language can make a text of any other receiver. */
    if (receiver.type != type && self) {
      property_error(r, "incompatible method receiver");
    }
    return method_apply(r, entry, receiver, args, n);
  }
  if (type == ZX_STRING && !named(name, "toString") && !named(name, "valueOf")) {
    receiver = zx_text(r, receiver);
  } else if (receiver.type == ZX_OBJECT && receiver.heap->data) {
    receiver = ((ObjectIndex *)receiver.heap->data)->boxed;
  }
  if (receiver.type != type) {
    property_error(r, "incompatible method receiver");
  }
  ZxRoots roots = {r->roots, &receiver, 1};
  r->roots = &roots;
  ZxValue result = type == ZX_STRING ? zx_method_intrinsic(r, receiver, name, args, n)
                                     : zx_method(r, receiver, name, args, n);
  r->roots = roots.parent;
  return result;
}
