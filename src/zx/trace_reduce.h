#ifndef ZIRAN_ZX_TRACE_REDUCE_H
#define ZIRAN_ZX_TRACE_REDUCE_H

/* Dispatch an independent arithmetic operation once for a column of inputs.
   Keep additions and appends in order. Nothing in a rejected column can
   change the loop header, including a guard on a filtered-out lane. */
enum { ZX_REDUCE_WIDTH = 32, ZX_REDUCE_STEPS = 16 };

typedef struct {
  unsigned op;
  const double *left, *right;
  double *out;
} ZxColumn;

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>

/* Only independent columns enter this kernel. Do not reassociate a sum or
   publish any lane before every guard in the group has succeeded. */
__attribute__((target("avx"))) static int zx_reduce_vector(const ZxColumn *c) {
  unsigned op = c->op;
  const __m256d sign = _mm256_set1_pd(-0.0);
  const __m256d limit = _mm256_set1_pd(9007199254740991.0);
  for (unsigned i = 0; i < ZX_REDUCE_WIDTH; i += 4) {
    __m256d a = _mm256_loadu_pd(c->left + i), b = _mm256_loadu_pd(c->right + i);
    __m256d result;
    if (op <= ZX_GUARD_MUL) {
      result = op == ZX_GUARD_ADD   ? _mm256_add_pd(a, b)
               : op == ZX_GUARD_SUB ? _mm256_sub_pd(a, b)
                                    : _mm256_mul_pd(a, b);
      __m256d magnitude = _mm256_andnot_pd(sign, result);
      if (_mm256_movemask_pd(_mm256_cmp_pd(magnitude, limit, _CMP_NLE_UQ))) {
        return 0;
      }
    } else {
      if (_mm256_movemask_pd(_mm256_cmp_pd(b, _mm256_setzero_pd(), _CMP_EQ_OQ))) {
        return 0;
      }
      result = _mm256_div_pd(a, b);
      if (op != ZX_GUARD_DIV) {
        result = _mm256_floor_pd(result);
        if (op == ZX_GUARD_FLOOR_MOD) {
          result = _mm256_sub_pd(a, _mm256_mul_pd(result, b));
        }
      }
    }
    if ((op == ZX_GUARD_MUL || op == ZX_GUARD_FLOOR_DIV) &&
        _mm256_movemask_pd(_mm256_and_pd(
            _mm256_cmp_pd(result, _mm256_setzero_pd(), _CMP_EQ_OQ), result))) {
      return 0;
    }
    _mm256_storeu_pd(c->out + i, result);
  }
  return 1;
}
#endif

static int zx_reduce_column(const ZxColumn *c, unsigned n) {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
  if (n == ZX_REDUCE_WIDTH && c->op <= ZX_GUARD_FLOOR_MOD &&
      __builtin_cpu_supports("avx")) {
    return zx_reduce_vector(c);
  }
#endif
  double *restrict out = c->out;
  switch (c->op) {
#define ZX_COLUMN_OP(op)                                                               \
  case op:                                                                             \
    for (unsigned i = 0; i < n; ++i) {                                                 \
      if (!zx_guard_number(op, c->left[i], c->right[i], out + i)) {                    \
        return 0;                                                                      \
      }                                                                                \
    }                                                                                  \
    return 1
    ZX_COLUMN_OP(ZX_TRACE_PLAIN + 0);
    ZX_COLUMN_OP(ZX_TRACE_PLAIN + 1);
    ZX_COLUMN_OP(ZX_TRACE_PLAIN + 2);
    ZX_COLUMN_OP(ZX_TRACE_PLAIN + 3);
    ZX_COLUMN_OP(ZX_TRACE_REMAINDER);
    ZX_COLUMN_OP(ZX_GUARD_ADD);
    ZX_COLUMN_OP(ZX_GUARD_SUB);
    ZX_COLUMN_OP(ZX_GUARD_MUL);
    ZX_COLUMN_OP(ZX_GUARD_DIV);
    ZX_COLUMN_OP(ZX_GUARD_BIT_AND);
    ZX_COLUMN_OP(ZX_GUARD_BIT_OR);
    ZX_COLUMN_OP(ZX_GUARD_BIT_XOR);
    ZX_COLUMN_OP(ZX_GUARD_LEFT_SHIFT);
    ZX_COLUMN_OP(ZX_GUARD_RIGHT_SHIFT);
    ZX_COLUMN_OP(ZX_GUARD_FLOOR_MOD);
    ZX_COLUMN_OP(ZX_GUARD_FLOOR_DIV);
    ZX_COLUMN_OP(ZX_GUARD_TRUTH);
    ZX_COLUMN_OP(ZX_GUARD_LT);
    ZX_COLUMN_OP(ZX_GUARD_GT);
    ZX_COLUMN_OP(ZX_GUARD_LE);
    ZX_COLUMN_OP(ZX_GUARD_GE);
    ZX_COLUMN_OP(ZX_GUARD_EQ);
    ZX_COLUMN_OP(ZX_GUARD_NE);
#undef ZX_COLUMN_OP
  case ZX_TRACE_NOT:
    for (unsigned i = 0; i < n; ++i) {
      out[i] = !c->left[i];
    }
    return 1;
  default:
    return 0;
  }
}

/* A store is visible only after the following iteration succeeds. Stop
   at capacity even when the next item is filtered out, as for a single
   zx_trace_append. Return the number of consumed lanes for replay. */
static unsigned zx_reduce_append(ZxHeap *list, ZxValue *pending, const double *terms,
                                 const double *filter, int take, unsigned n) {
  size_t limit = list->capacity < UINT32_MAX ? list->capacity : UINT32_MAX;
  if (list->data || list->array_prototype || list->length >= limit) {
    return 0;
  }
  size_t length = list->length;
  if (pending->type == ZX_NUMBER) {
    list->items[length++] = *pending;
  }
  unsigned j = 0;
  while (j + 1 < n && length < limit) {
    if (!filter || (filter[j] != 0) == take) {
      list->items[length++] = (ZxValue){ZX_NUMBER, .number = terms[j]};
    }
    ++j;
  }
  list->length = length;
  *pending = !filter || (filter[j] != 0) == take
                 ? (ZxValue){ZX_NUMBER, .number = terms[j]}
                 : (ZxValue){.type = ZX_VOID};
  return j + 1;
}

/* A range ends in a fixed counter advance. An iterator advances through
   the common pull instead. The idle arm cannot perform any other work. */
static int zx_reduce_tail(const ZxScalarTrace *t, unsigned counter, unsigned first,
                          const double *v, double *stride) {
  unsigned end = t->count;
  if (!t->iterator) {
    if (!end || t->alias[counter] != ZX_TRACE_REGS + end - 1) {
      return 0;
    }
    const ZxTraceStep *step = t->steps + --end;
    if (step->op != ZX_TRACE_PLAIN || step->left != counter) {
      return 0;
    }
    unsigned id = step->right;
    if (id < ZX_TRACE_REGS && t->type[id] == ZX_NUMBER && t->alias[id] == id) {
      /* The merged carry set also covers a write on the other arm. */
      for (unsigned j = 0; j < t->carried; ++j) {
        if (t->carry[j] == id) {
          return 0;
        }
      }
      *stride = v[id];
    } else if (!zx_trace_sample(t, id, NULL, 0, stride)) {
      return 0;
    }
    if (!*stride) {
      return 0;
    }
  }
  for (unsigned i = first; i < end; ++i) {
    if (t->steps[i].op != ZX_TRACE_CONSTANT) {
      return 0;
    }
  }
  return 1;
}

#if defined(__linux__) && !defined(__ANDROID__)
static int zx_reduce_word(double x) {
  return x >= 0 && x <= UINT32_MAX && x == (uint32_t)x;
}

static int zx_reduce_scalar(const ZxScalarTrace *t, const double *v, unsigned id,
                            double *value) {
  if (id >= ZX_TRACE_REGS) {
    return zx_trace_sample(t, id, NULL, 0, value);
  }
  if (t->alias[id] != id || t->type[id] != ZX_NUMBER) {
    return 0;
  }
  /* An unchanged alias on the idle arm can be written on the other arm. */
  for (unsigned j = 0; j < t->carried; ++j) {
    if (t->carry[j] == id) {
      return 0;
    }
  }
  *value = v[id];
  return 1;
}

/* The fork planner has already verified that both arms use the same inputs
   and header. Check every effect and backedge on each arm independently. */
static int zx_word_backedge(const ZxScalarTrace *t, const double *v, unsigned counter) {
  if (t->count < t->invariant + 4 || t->count > ZX_REDUCE_STEPS || t->carried != 2 ||
      t->unrolled || t->store || t->append || t->reads_array || t->memory ||
      t->memory_store || t->field_count || t->cells || t->method_count ||
      t->map_method_count || t->callee_count || t->binding_count) {
    return 0;
  }
  const ZxTraceStep *inc = &t->steps[t->count - 1];
  double stride;
  return t->alias[counter] == ZX_TRACE_REGS + t->count - 1 && inc->op == ZX_TRACE_I32 &&
         inc->bits == (ZX01_I32 | (ZX01_ADD << 8)) && inc->left == counter &&
         zx_reduce_scalar(t, v, inc->right, &stride) && stride == 1;
}

/* An arm contributes slope * counter + offset to the running sum. Work
   modulo the common output mask. An intermediate AND can disappear only
   when it preserves every bit that can influence the result. */
typedef struct {
  uint32_t sum, slope, offset;
} ZxLinearWord;

static int zx_linear_input(const ZxScalarTrace *t, const double *v, unsigned id,
                           unsigned counter, unsigned sum, const ZxLinearWord *terms,
                           unsigned first, unsigned limit, ZxLinearWord *out) {
  double x;
  if (id == sum) {
    *out = (ZxLinearWord){1, 0, 0};
  } else if (id == counter) {
    *out = (ZxLinearWord){0, 1, 0};
  } else if (id >= ZX_TRACE_REGS + first && id < ZX_TRACE_REGS + limit) {
    *out = terms[id - ZX_TRACE_REGS];
  } else if (zx_reduce_scalar(t, v, id, &x) && zx_reduce_word(x)) {
    *out = (ZxLinearWord){0, 0, (uint32_t)x};
  } else {
    return 0;
  }
  return 1;
}

static int zx_linear_arm(const ZxScalarTrace *t, const double *v, unsigned first,
                         unsigned counter, unsigned sum, ZxLinearWord *out,
                         uint32_t *mask) {
  unsigned result = t->alias[sum];
  ZxLinearWord terms[ZX_REDUCE_STEPS];
  *mask = UINT32_MAX;
  if (result != sum) {
    if (result < ZX_TRACE_REGS + first || result >= ZX_TRACE_REGS + t->count - 1) {
      return 0;
    }
    const ZxTraceStep *last = t->steps + (result - ZX_TRACE_REGS);
    if (last->op == ZX_TRACE_I32 && last->bits == (ZX01_I32 | (ZX01_BAND << 8))) {
      double m;
      if (!zx_reduce_scalar(t, v, last->right, &m) || !zx_reduce_word(m)) {
        return 0;
      }
      *mask = (uint32_t)m;
      if (*mask & (*mask + 1u)) {
        return 0;
      }
    }
  }
  for (unsigned i = first; i < t->count - 1; ++i) {
    const ZxTraceStep *s = t->steps + i;
    if (s->op == ZX_TRACE_CONSTANT) {
      double x = zx_scalar_constant(s->bits);
      if (!zx_reduce_word(x)) {
        return 0;
      }
      terms[i] = (ZxLinearWord){0, 0, (uint32_t)x};
      continue;
    }
    ZxLinearWord a, b;
    if (s->op != ZX_TRACE_I32 || (s->bits & ~0xff00ULL) != ZX01_I32 ||
        !zx_linear_input(t, v, s->left, counter, sum, terms, first, i, &a) ||
        !zx_linear_input(t, v, s->right, counter, sum, terms, first, i, &b)) {
      return 0;
    }
    switch (s->bits >> 8) {
    case ZX01_ADD:
      terms[i] = (ZxLinearWord){a.sum + b.sum, a.slope + b.slope, a.offset + b.offset};
      break;
    case ZX01_SUB:
      terms[i] = (ZxLinearWord){a.sum - b.sum, a.slope - b.slope, a.offset - b.offset};
      break;
    case ZX01_MUL:
      if (b.sum || b.slope) {
        return 0;
      }
      terms[i] =
          (ZxLinearWord){a.sum * b.offset, a.slope * b.offset, a.offset * b.offset};
      break;
    case ZX01_BAND:
      if (b.sum || b.slope || (b.offset & *mask) != *mask) {
        return 0;
      }
      terms[i] = a;
      break;
    default:
      return 0;
    }
  }
  return zx_linear_input(t, v, result, counter, sum, terms, first, t->count - 1, out) &&
         out->sum == 1;
}

/* A residue class is an arithmetic progression. Sum all iterations using
   the miss arm, then correct just the matching terms. Divide the small
   triangular number before multiplying by a possibly large stride. */
static int zx_periodic_sum(const ZxScalarTrace *t, const ZxScalarTrace *other,
                           unsigned fork, const double *v, unsigned counter,
                           unsigned sum, uint32_t start, uint32_t n, uint32_t *answer) {
  if (fork != t->invariant + 4 || !zx_reduce_word(v[sum])) {
    return 0;
  }
  const ZxTraceStep *rem = t->steps + fork - 2, *cmp = rem + 1, *branch = cmp + 1;
  double d, r;
  if (rem->op != ZX_TRACE_I32 || rem->left != counter || cmp->op != ZX_TRACE_I32 ||
      cmp->left != ZX_TRACE_REGS + fork - 2 ||
      branch->left != ZX_TRACE_REGS + fork - 1 ||
      (cmp->bits & ~0x10000ULL) != (ZX01_I32 | (ZX01_COMPARE << 8)) ||
      !zx_reduce_scalar(t, v, rem->right, &d) || !zx_reduce_word(d) ||
      !zx_reduce_scalar(t, v, cmp->right, &r) || !zx_reduce_word(r)) {
    return 0;
  }
  uint32_t period = d, target = r;
  if (rem->bits == (ZX01_I32 | (ZX01_BAND << 8))) {
    if (period & (period + 1u)) {
      return 0;
    }
    ++period;
  } else if (rem->bits != (ZX01_I32 | (ZX01_UREM << 8))) {
    return 0;
  }
  if (!period) {
    return 0;
  }
  ZxLinearWord arms[2];
  uint32_t masks[2];
  unsigned hit = (branch->op == ZX_TRACE_TRUE) != (cmp->bits >> 16);
  if (!zx_linear_arm(t, v, fork + 1, counter, sum, &arms[hit], &masks[hit]) ||
      !zx_linear_arm(other, v, fork + 1, counter, sum, &arms[!hit], &masks[!hit]) ||
      masks[0] != masks[1]) {
    return 0;
  }
  uint32_t phase = start % period;
  uint32_t skip = target >= phase ? target - phase : period - (phase - target);
  uint32_t hits = target < period && skip < n ? 1 + (n - 1 - skip) / period : 0;
  uint32_t all = start * n + n * (n - 1) / 2;
  uint32_t selected = (start + skip) * hits + period * (hits * (hits - 1) / 2);
  *answer =
      ((uint32_t)v[sum] + arms[0].slope * (all - selected) +
       arms[0].offset * (n - hits) + arms[1].slope * selected + arms[1].offset * hits) &
      masks[0];
  return 1;
}

/* Either sum a periodic branch or dispatch each independent operation once
   per column. Only the final accumulation can depend on the preceding lane. */
static int zx_reduce_words(const ZxScalarTrace *t, const ZxScalarTrace *other,
                           unsigned fork, ZxFrame *frame, const double *v) {
  unsigned k = t->invariant, count = t->count;
  const ZxTraceStep *test = t->steps + k;
  unsigned counter = test->left;
  if (counter >= ZX_TRACE_REGS || counter >= frame->nregisters ||
      !zx_word_backedge(t, v, counter)) {
    return 0;
  }
  for (unsigned i = 0; i < k; ++i) {
    if (t->steps[i].op != ZX_TRACE_CONSTANT) {
      return 0;
    }
  }
  unsigned sum = t->carry[t->carry[0] == counter];
  double end;
  if (test->bits != (ZX01_I32 | (ZX01_COMPARE << 8) | (6 << 16)) ||
      test[1].op != ZX_TRACE_TRUE || test[1].left != ZX_TRACE_REGS + k ||
      (t->carry[0] != counter && t->carry[1] != counter) || sum >= frame->nregisters ||
      t->type[counter] != ZX_NUMBER || t->type[sum] != ZX_NUMBER ||
      !zx_reduce_scalar(t, v, test->right, &end) || !zx_reduce_word(end) ||
      !zx_reduce_word(v[counter]) || v[counter] >= end) {
    return 0;
  }
  uint32_t start = v[counter], n = (uint32_t)end - start;
  if (n > zx_trace_limit(t)) {
    n = zx_trace_limit(t);
  }
  /* Replay the last iteration when other registers are live at exit. */
  n = (n - !t->commit) / ZX_REDUCE_WIDTH * ZX_REDUCE_WIDTH;
  if (!n) {
    return 0;
  }
  if (fork < ZX_TRACE_STEPS) {
    uint32_t value;
    if (!zx_word_backedge(other, v, counter) ||
        !zx_periodic_sum(t, other, fork, v, counter, sum, start, n, &value)) {
      return 0;
    }
    frame->registers[counter].number = start + n;
    frame->registers[sum].number = value;
    return t->commit ? ZX_TRACE_COMMITTED : ZX_TRACE_REPLAY;
  }
  const unsigned add = ZX01_I32 | (ZX01_ADD << 8);
  if (t->alias[sum] != ZX_TRACE_REGS + count - 2) {
    return 0;
  }
  unsigned last = count - 2;
  uint32_t mask = UINT32_MAX;
  const ZxTraceStep *update = t->steps + last;
  if (update->op == ZX_TRACE_I32 && update->bits == (ZX01_I32 | (ZX01_BAND << 8))) {
    double value;
    if (last == k + 2 || update->left != ZX_TRACE_REGS + last - 1 ||
        !zx_reduce_scalar(t, v, update->right, &value) || !zx_reduce_word(value)) {
      return 0;
    }
    mask = value;
    --last;
    --update;
  }
  unsigned op[ZX_REDUCE_STEPS], input = counter;
  double rhs[ZX_REDUCE_STEPS];
  int real = 0;
  for (unsigned i = k + 2; i < last; ++i) {
    const ZxTraceStep *s = t->steps + i;
    if (s->left != input) {
      return 0;
    }
    input = ZX_TRACE_REGS + i;
    if (!real && s->op == ZX_TRACE_TYPED_CONV &&
        s->bits == (4 | (ZX01_I32 << 8) | (ZX01_F64 << 16))) {
      real = 1;
      op[i] = ZX_TRACE_TYPED_CONV;
      continue;
    }
    if (!zx_reduce_scalar(t, v, s->right, rhs + i)) {
      return 0;
    }
    if (real) {
      if (s->op < ZX_TRACE_PLAIN || s->op > ZX_TRACE_PLAIN + 2) {
        return 0;
      }
      op[i] = s->op;
    } else {
      if (s->op != ZX_TRACE_I32 || (s->bits & ~0xff00ULL) != ZX01_I32 ||
          !zx_reduce_word(rhs[i])) {
        return 0;
      }
      op[i] = s->bits >> 8;
      if (op[i] == ZX01_UREM && rhs[i] &&
          !((uint32_t)rhs[i] & ((uint32_t)rhs[i] - 1))) {
        op[i] = ZX01_BAND;
        --rhs[i];
      }
      if (op[i] != ZX01_ADD && op[i] != ZX01_SUB && op[i] != ZX01_MUL &&
          op[i] != ZX01_BAND && op[i] != ZX01_BOR && op[i] != ZX01_XOR) {
        return 0;
      }
    }
  }
  if (update->left != sum || update->right != input ||
      (real ? update->op != ZX_TRACE_PLAIN || last != count - 2
            : update->op != ZX_TRACE_I32 || update->bits != add ||
                  !zx_reduce_word(v[sum]))) {
    return 0;
  }
  double total = v[sum];
  uint32_t bits = real ? 0 : (uint32_t)total;
  for (unsigned base = 0; base < n; base += ZX_REDUCE_WIDTH) {
    uint32_t words[ZX_REDUCE_WIDTH];
    double numbers[ZX_REDUCE_WIDTH];
    for (unsigned j = 0; j < ZX_REDUCE_WIDTH; ++j) {
      words[j] = start + base + j;
    }
    for (unsigned i = k + 2; i < last; ++i) {
#define ZX_LANES(code, expression)                                                     \
  case code:                                                                           \
    for (unsigned j = 0; j < ZX_REDUCE_WIDTH; ++j) {                                   \
      expression;                                                                      \
    }                                                                                  \
    break
      switch (op[i]) {
        ZX_LANES(ZX01_ADD, words[j] += (uint32_t)rhs[i]);
        ZX_LANES(ZX01_SUB, words[j] -= (uint32_t)rhs[i]);
        ZX_LANES(ZX01_MUL, words[j] *= (uint32_t)rhs[i]);
        ZX_LANES(ZX01_BAND, words[j] &= (uint32_t)rhs[i]);
        ZX_LANES(ZX01_BOR, words[j] |= (uint32_t)rhs[i]);
        ZX_LANES(ZX01_XOR, words[j] ^= (uint32_t)rhs[i]);
        ZX_LANES(ZX_TRACE_TYPED_CONV, numbers[j] = words[j]);
        ZX_LANES(ZX_TRACE_PLAIN, numbers[j] += rhs[i]);
        ZX_LANES(ZX_TRACE_PLAIN + 1, numbers[j] -= rhs[i]);
        ZX_LANES(ZX_TRACE_PLAIN + 2, numbers[j] *= rhs[i]);
      }
#undef ZX_LANES
    }
    for (unsigned j = 0; j < ZX_REDUCE_WIDTH; ++j) {
      if (real) {
        total += numbers[j];
      } else {
        bits = (bits + words[j]) & mask;
      }
    }
  }
  frame->registers[counter].number = start + n;
  frame->registers[sum].number = real ? total : bits;
  return t->commit ? ZX_TRACE_COMMITTED : ZX_TRACE_REPLAY;
}
#endif

/* Only the counter and a copy of the current item can change alongside
   a single sum or a write-only list. Preserve the final append for replay
   even when a filter skipped the write or the list just reached capacity. */
static int zx_trace_columns(const ZxScalarTrace *primary, const ZxScalarTrace *other,
                            unsigned fork, ZxFrame *frame, ZxValue **extra,
                            const double *v, ZxValue *state, size_t cursor,
                            ZxHeap *destination) {
  unsigned k = primary->invariant;
  unsigned body = k + (state ? 1 : 2);
  int chain = primary->unrolled && primary->count > ZX_REDUCE_STEPS;
  if (primary->carried > 3 || primary->count < body ||
      primary->count > ZX_TRACE_STEPS ||
      (chain && (state || destination || fork != ZX_TRACE_STEPS || primary->store ||
                 primary->append || primary->reads_array)) ||
      (fork < ZX_TRACE_STEPS && (fork < body || other->count > ZX_REDUCE_STEPS))) {
    return 0;
  }
  const ZxTraceStep *test = primary->steps + k;
#if defined(__linux__) && !defined(__ANDROID__)
  if (!state && !destination && test->op == ZX_TRACE_I32) {
    return zx_reduce_words(primary, other, fork, frame, v);
  }
#endif
  unsigned counter = state ? ZX_TRACE_REGS + k : test->left;
  unsigned bound = state ? 255 : test->right;
  double end = 0;
  if (state) {
    if (test->op != ZX_TRACE_NEXT || primary->commit) {
      return 0;
    }
  } else if ((test->op != ZX_GUARD_LT && test->op != ZX_GUARD_GT) ||
             test[1].op != ZX_TRACE_TRUE || test[1].left != ZX_TRACE_REGS + k ||
             counter >= ZX_TRACE_REGS || primary->type[counter] != ZX_NUMBER) {
    return 0;
  } else if (bound < ZX_TRACE_REGS) {
    if (primary->type[bound] != ZX_NUMBER || primary->alias[bound] != bound) {
      return 0;
    }
    end = v[bound];
  } else if (!zx_trace_sample(primary, bound, NULL, 0, &end)) {
    return 0;
  }
  unsigned sum = ZX_TRACE_REGS;
  for (unsigned j = 0; j < primary->carried; ++j) {
    unsigned id = primary->carry[j];
    if (id == counter) {
      continue;
    }
    if (id == bound) {
      return 0;
    }
    if (primary->alias[id] == counter &&
        (fork == ZX_TRACE_STEPS || other->alias[id] == counter)) {
      continue;
    }
    if (sum != ZX_TRACE_REGS) {
      return 0;
    }
    sum = id;
  }
  const ZxScalarTrace *t = primary;
  const ZxScalarTrace *idle = fork < ZX_TRACE_STEPS ? other : NULL;
  const ZxTraceStep *update = NULL;
  unsigned term = 0;
  if (destination) {
    if (sum != ZX_TRACE_REGS || primary->commit || primary->store ||
        primary->reads_array || primary->method_count || primary->callee_count) {
      return 0;
    }
    if (idle && primary->element == 255) {
      t = other;
      idle = primary;
    }
    if (t->element == 255 || (idle && idle->element != 255)) {
      return 0;
    }
    term = t->element;
  } else {
    if (primary->field_count != primary->globals || primary->method_count ||
        primary->callee_count || sum == ZX_TRACE_REGS ||
        (!chain && !zx_trace_sum(primary, sum, 1)) ||
        (idle && !zx_trace_sum(other, sum, 1))) {
      return 0;
    }
    if (idle && primary->alias[sum] == sum) {
      t = other;
      idle = primary;
    }
    if (t->alias[sum] < ZX_TRACE_REGS || (idle && idle->alias[sum] != sum)) {
      return 0;
    }
    if (!chain) {
      update = t->steps + (t->alias[sum] - ZX_TRACE_REGS);
      term = update->left == sum ? update->right : update->left;
    }
  }
  double stride = 0, skip = 0;
  if (!zx_reduce_tail(t, counter, t->count, v, &stride) ||
      (idle &&
       (!zx_reduce_tail(idle, counter, fork + 1, v, &skip) || skip != stride))) {
    return 0;
  }
  /* The trace was checked to have no more steps, including unrolled copies. */
  double input[ZX_REDUCE_WIDTH], rows[ZX_TRACE_STEPS][ZX_REDUCE_WIDTH];
  const double *sources[ZX_TRACE_REGS + ZX_TRACE_STEPS] = {0}, *filter = NULL;
  /* Only broadcast numbers that remain unchanged on both backedges.
     The sign of a runtime stride is itself an entry guard. */
  double stable[4][ZX_REDUCE_WIDTH];
  unsigned used = 0;
  for (unsigned id = 0; id < primary->slots; ++id) {
    if (primary->type[id] != ZX_NUMBER || primary->alias[id] != id ||
        (idle && other->alias[id] != id) || id == counter || id == sum) {
      continue;
    }
    if (used == 4) {
      return 0;
    }
    for (unsigned j = 0; j < ZX_REDUCE_WIDTH; ++j) {
      stable[used][j] = v[id];
    }
    sources[id] = stable[used++];
  }
  sources[counter] = input;
  ZxColumn columns[ZX_TRACE_STEPS];
  const double *increments[ZX_REDUCE_STEPS];
  unsigned count = 0, partial = sum, additions = 0, subtract = 0;
  for (unsigned i = 0; i < t->count - !state; ++i) {
    const ZxTraceStep *s = t->steps + i;
    if (s->op == ZX_TRACE_CONSTANT) {
      for (unsigned j = 0; j < ZX_REDUCE_WIDTH; ++j) {
        rows[i][j] = zx_scalar_constant(s->bits);
      }
    } else if (i < k) {
      if (s->left >= ZX_TRACE_REGS + i || !sources[s->left] || s->left == counter) {
        return 0;
      }
      double left = sources[s->left][0];
      if (s->op == ZX_TRACE_TRUE || s->op == ZX_TRACE_FALSE) {
        if ((left != 0) != (s->op == ZX_TRACE_TRUE)) {
          return 0;
        }
        continue;
      }
      if (s->op > ZX_GUARD_TRUTH || s->right >= ZX_TRACE_REGS + i ||
          !sources[s->right] || s->right == counter ||
          !zx_guard_number(s->op, left, sources[s->right][0], rows[i])) {
        return 0;
      }
      for (unsigned j = 1; j < ZX_REDUCE_WIDTH; ++j) {
        rows[i][j] = rows[i][0];
      }
    } else if (i < body || s == update) {
      continue;
    } else if (i == fork) {
      if (s->left >= ZX_TRACE_REGS + i) {
        return 0;
      }
      filter = sources[s->left];
      if (!filter) {
        return 0;
      }
      continue;
    } else {
      int unary = s->op == ZX_TRACE_NOT;
      if (s->left >= ZX_TRACE_REGS + i || (!unary && s->right >= ZX_TRACE_REGS + i)) {
        return 0;
      }
      const double *a = sources[s->left], *b = unary ? a : sources[s->right];
      /* The only consumer of a partial total may be the next addition or
         subtraction. Never give it a column, so stale uses and terms that
         depend on a partial total fail the ordinary source checks. */
      if (chain && !unary && (s->left == partial || s->right == partial)) {
        const double *increment = s->left == partial ? b : a;
        if (!increment || additions == ZX_REDUCE_STEPS ||
            (s->op != ZX_GUARD_ADD && !(s->op == ZX_GUARD_SUB && s->left == partial))) {
          return 0;
        }
        if (s->op == ZX_GUARD_SUB) {
          subtract |= 1u << additions;
        }
        increments[additions++] = increment;
        partial = ZX_TRACE_REGS + i;
        continue;
      }
      if (!a || !b) {
        return 0;
      }
      columns[count++] = (ZxColumn){s->op, a, b, rows[i]};
    }
    sources[ZX_TRACE_REGS + i] = rows[i];
  }
  const double *terms =
      !chain && term < ZX_TRACE_REGS + t->count ? sources[term] : NULL;
  if (chain ? !additions || partial != t->alias[sum] : !terms) {
    return 0;
  }
  ZxValue pending = {.type = ZX_VOID};
  double value = destination ? 0 : v[sum], before = 0, last = 0, prior = 0;
  double x = state ? 0 : v[counter];
  unsigned completed = 0, limit = zx_trace_limit(primary);
  int take = filter && t->steps[fork].op == ZX_TRACE_TRUE;
  /* For an exact integer range entirely inside the bound we can form
     independent inputs. Keep the original first value, including -0. */
  int exact = !state && fabs(x) <= 0x1p52 && fabs(stride) <= 0x1p52 / ZX_TRACE_BATCH &&
              (int64_t)x == x && (int64_t)stride == stride &&
              (test->op == ZX_GUARD_LT ? stride > 0 && x + (limit - 1) * stride < end
                                       : stride < 0 && x + (limit - 1) * stride > end);
  while (completed < limit) {
    unsigned n = 0, room = limit - completed;
    if (room > ZX_REDUCE_WIDTH) {
      room = ZX_REDUCE_WIDTH;
    }
    if (exact) {
      input[0] = x;
      for (unsigned j = 1; j < room; ++j) {
        input[j] = x + j * stride;
      }
      n = room;
    } else if (state) {
      while (n < room && zx_trace_next(state, cursor + completed + n, input + n)) {
        ++n;
      }
    } else {
      double next = x;
      while (n < room && (test->op == ZX_GUARD_LT ? next < end : next > end)) {
        input[n++] = next;
        next += stride;
      }
    }
    if (!n) {
      break;
    }
    for (unsigned j = 0; j < count; ++j) {
      if (!zx_reduce_column(columns + j, n)) {
        goto done;
      }
    }
    if (destination) {
      n = zx_reduce_append(destination, &pending, terms, filter, take, n);
      if (!n) {
        break;
      }
    } else if (chain) {
      /* Retire entire outer iterations in order. On widening, replay the
         group from its original header, including any earlier inner steps. */
      double next = value, old = value;
      for (unsigned j = 0; j < n; ++j) {
        old = next;
        for (unsigned m = 0; m < additions; ++m) {
          double delta = increments[m][j];
          next = (subtract & (1u << m)) ? next - delta : next + delta;
          if (!(fabs(next) <= 9007199254740991.0)) {
            goto done;
          }
        }
      }
      before = old;
      value = next;
    } else if (update->op >= ZX_TRACE_PLAIN) {
      /* Keep each rounding and the original operand order. IEEE arithmetic
         does not widen when the result leaves the exact integer range. */
      for (unsigned j = 0; j < n; ++j) {
        before = value;
        if (!filter || (filter[j] != 0) == take) {
          value = update->op == ZX_TRACE_PLAIN + 1 ? value - terms[j]
                  : update->left == sum            ? value + terms[j]
                                                   : terms[j] + value;
        }
      }
    } else {
      /* Floating point additions must stay ordered, including every
         intermediate widening check and the sign of a skipped zero. */
      double next = value, old = value;
      for (unsigned j = 0; j < n; ++j) {
        old = next;
        if (!filter || (filter[j] != 0) == take) {
          next = update->op == ZX_GUARD_SUB ? next - terms[j] : next + terms[j];
          if (!(fabs(next) <= 9007199254740991.0)) {
            goto done;
          }
        }
      }
      before = old;
      value = next;
    }
    prior = n > 1 ? input[n - 2] : last;
    last = input[n - 1];
    x = last + stride;
    completed += n;
    if (n < ZX_REDUCE_WIDTH) {
      break;
    }
  }
done:
  if (completed <= !primary->commit) {
    return 0;
  }
  for (unsigned j = 0; j < primary->carried; ++j) {
    unsigned id = primary->carry[j];
    ZxValue *slot =
        id < frame->nregisters ? frame->registers + id : extra[id - frame->nregisters];
    if (id == sum) {
      slot->number = primary->commit ? value : before;
    } else if (id == counter) {
      slot->number = primary->commit ? x : last;
    } else {
      slot->number = primary->commit ? last : prior;
    }
  }
  if (state) {
    state[1].number = cursor + completed - 1;
  }
  return primary->commit ? ZX_TRACE_COMMITTED : ZX_TRACE_REPLAY;
}
#endif
