/* Runs the steps of word_plan.h. A call inside the loop costs no C call: its frame
 * follows the caller's on the value stack, and the runtime learns about both only
 * when a step enters it. */

#include "word_plan.h"

/* Room kept behind each frame for the operands of its next call. */
enum { WORD_SLACK = WORD_HEAD + 32 * sizeof(uint64_t) };

static inline double word_double(uint64_t bits) {
  double value;
  memcpy(&value, &bits, sizeof value);
  return value;
}

static inline ZxValue word_tagged(uint32_t type, uint64_t bits) {
  switch (type) {
  case ZX01_I32:
    return (ZxValue){ZX_NUMBER, .number = (uint32_t)bits};
  case ZX01_I64:
    return (ZxValue){ZX_WORD, .word = bits};
  case ZX01_BOOL:
    return (ZxValue){ZX_BOOLEAN, .number = bits != 0};
  case ZX01_VOID:
    return zx_void();
  default:
    return (ZxValue){ZX_NUMBER, .number = word_double(bits)};
  }
}

static inline uint64_t word_raw(uint32_t type, ZxValue value) {
  return type == ZX01_I32    ? (uint32_t)value.number
         : type == ZX01_I64  ? value.word
         : type == ZX01_BOOL ? value.number != 0
                             : word_bits(value.number);
}

static inline ZxWordFrame *word_frame(const uint64_t *regs) {
  return (ZxWordFrame *)(void *)((char *)(uintptr_t)regs - WORD_HEAD);
}

static inline ZxValue *word_values(uint64_t *regs, const ZxWords *plan) {
  return (ZxValue *)(void *)(regs + plan->registers);
}

/* Shows the running frames to the collector, to traces and to error handling. */
static __attribute__((noinline)) void word_link(ZxRuntime *r, uint64_t *regs,
                                                const ZxWordStep *s) {
  ZxWordFrame *top = word_frame(regs);
  const ZxValue *end = word_values(regs, top->plan) + top->plan->boxed;
  top->at = s;
  for (ZxWordFrame *now = top;; regs = now->caller, now = word_frame(regs)) {
    const ZxWords *plan = now->plan;
    uint32_t line = plan->lines[now->at - plan->steps];
    now->frame.line = line == WORD_LINE_KEPT ? now->frame.line : line;
    if (now->linked) {
      break;
    }
    ZxWordFrame *caller = word_frame(now->caller);
    now->linked = 1;
    now->frame.parent = &caller->frame;
    now->frame.closure = (ZxValue){ZX_FUNCTION, .heap = plan->closure};
    now->frame.registers = now->frame.locals = word_values(regs, plan);
    now->frame.nregisters = plan->boxed;
    now->frame.nlocals = 0;
    now->frame.debug_scope = NULL;
    now->frame.debug_count = 0;
    now->frame.stack = r->stack;
    now->frame.stack_used = (size_t)((ZxValue *)(void *)now - r->stack->values);
    now->frame.native = 0;
    now->frame.root_pc = 0;
  }
  r->frame = &top->frame;
  r->stack->used = (size_t)(end - r->stack->values);
}

/* Copies the arguments of dynamic types to the frame of CALLEE at NEXT. */
static inline void word_pass_values(uint64_t *regs, uint64_t *next,
                                    const ZxWords *callee, const uint16_t *from) {
  const ZxValue *tagged = word_values(regs, word_frame(regs)->plan);
  for (uint32_t i = 0; i < callee->arity; i++) {
    if (callee->parameters[i] >= WORD_DYNAMIC) {
      word_values(next, callee)[i] = tagged[from[i]];
    }
  }
}

/* A call that the loop cannot continue in: the callee has no such form yet, runs
   compiled code, or needs a new part of the stack. */
static __attribute__((noinline)) void word_call_out(ZxRuntime *r, uint64_t *regs,
                                                    const ZxWordStep *s) {
  const uint32_t id =
      (uint32_t)(((size_t)s->t - sizeof(struct ZxStepTable)) / sizeof(ZxStepSite));
  const uint16_t *from = ((const ZxWordMore *)(const void *)(s + 1))->registers;
  const ZxFunction *f = &r->program.functions[id];
  const ZxValue *tagged = word_values(regs, word_frame(regs)->plan);
  ZxValue values[32];
  for (uint32_t i = 0; i < f->arity; i++) {
    uint32_t type = word_type_of_parameter(f, i);
    values[i] =
        type >= WORD_DYNAMIC ? tagged[from[i]] : word_tagged(type, regs[from[i]]);
  }
  uint32_t result = word_type_of_result(f), arity = f->arity;
  word_link(r, regs, s);
  ZxValue value = zx_call_direct(r, id, values, arity);
  if (result >= WORD_DYNAMIC) {
    word_values(regs, word_frame(regs)->plan)[s->a] = value;
  } else {
    regs[s->a] = word_raw(result, value);
  }
}

static __attribute__((noinline)) void word_step_any(ZxRuntime *r, uint64_t *regs,
                                                    const ZxWordStep *s) {
  const ZxWords *plan = word_frame(regs)->plan;
  ZxValue *values = word_values(regs, plan);
  const ZxWordBox *box = plan->boxes + s[1].k;
  for (uint32_t i = 0; i < s->b; i++) {
    values[box[i].reg] = word_tagged(box[i].type, regs[box[i].reg]);
  }
  word_link(r, regs, s);
  zx_heap_safepoint(r);
  const uint32_t *words = (const uint32_t *)(const void *)(box + s->b);
  ZxInstruction copy = {words[0], words[1], (uint32_t *)(uintptr_t)(words + 2)};
  const ZxInstruction *instruction = &copy, *code = &copy;
  if (copy.op == ZX_OP_TYPED_UNBOX &&
      !zx_unbox_matches(copy.args[1],
                        *zx_frame_register(&word_frame(regs)->frame, copy.args[2]))) {
    /* Its message names the expression, which it finds in the code before it. Kept code
       runs before anything has decoded the function. */
    zx_ready_function(r, plan->function);
    code = r->program.functions[plan->function].code;
    instruction = code + s->k;
  }
  zx_step_any(r, &word_frame(regs)->frame, instruction, code, NULL, 0);
  if (s->c) {
    regs[s->a] = word_raw(s->c, values[s->a]);
  }
}

static __attribute__((noinline)) uint64_t word_wide(ZxRuntime *r, uint64_t *regs,
                                                    const ZxWordStep *s) {
  word_link(r, regs, s);
  return zx_i64_operation(s->d, regs[s->b], regs[s->c]);
}

static __attribute__((noinline)) uint64_t word_convert(ZxRuntime *r, uint64_t *regs,
                                                       const ZxWordStep *s) {
  uint32_t mode = s->k & 255, from = s->k >> 8 & 255, to = s->k >> 16;
  word_link(r, regs, s);
  return word_raw(to, zx_typed_convert(mode, from, to, word_tagged(from, regs[s->b])));
}

static __attribute__((noinline)) uint32_t word_memory_step(ZxRuntime *r, uint64_t *regs,
                                                           const ZxWordStep *s) {
  word_link(r, regs, s);
  return zx_memory_operation(&r->memory, s->k, (uint32_t)regs[s->b],
                             (uint32_t)regs[s->c], (uint32_t)regs[s->d]);
}

static __attribute__((noinline)) uint32_t word_enter(ZxRuntime *r, uint64_t *regs,
                                                     const ZxWordStep *s,
                                                     uint32_t bytes) {
  word_link(r, regs, s);
  return zx_memory_stack_enter(&r->memory, bytes);
}

static _Noreturn __attribute__((noinline, cold)) void
word_outside(ZxRuntime *r, uint64_t *regs, const ZxWordStep *s) {
  word_link(r, regs, s);
  zx_memory_trap(&r->memory);
}

static _Noreturn __attribute__((noinline, cold)) void
word_by_zero(ZxRuntime *r, uint64_t *regs, const ZxWordStep *s) {
  word_link(r, regs, s);
  zx_error("i32 division by zero");
}

static __attribute__((noinline)) void word_look(ZxRuntime *r, uint64_t *regs,
                                                const ZxWordStep *s) {
  word_link(r, regs, s);
  if (zx_steps_busy) {
    zx_steps_busy(r);
  }
}

/* Runs the frame at REGS from step S until it returns. A null runtime binds the
   steps of PLAN to their handlers instead. */
static __attribute__((noinline, noclone)) ZxValue zx_words_run(ZxRuntime *r,
                                                               uint64_t *regs,
                                                               const ZxWordStep *s,
                                                               ZxWords *binding) {
  static const int32_t offsets[] = {
  /* clang-format cannot settle on an indentation for these lists. */
  /* clang-format off */
#define ZX_ENTRY(name) [WORD_##name] = &&op_##name - &&anchor,
      ZX_WORD_OPS(ZX_ENTRY)
#define X(name, value)                                                                 \
  ZX_ENTRY(I32_##name) ZX_ENTRY(I32_##name##_K)                                        \
  ZX_ENTRY(I64_##name) ZX_ENTRY(I64_##name##_K)
      ZX_WORD_BINARY(X)
#undef X
#define X(name, value)                                                                 \
  ZX_ENTRY(IS_##name) ZX_ENTRY(IS_##name##_K)                                          \
  ZX_ENTRY(IF_##name) ZX_ENTRY(IF_##name##_K)                                          \
  ZX_ENTRY(IS64_##name) ZX_ENTRY(IS64_##name##_K)                                      \
  ZX_ENTRY(IF64_##name) ZX_ENTRY(IF64_##name##_K)
      ZX_WORD_COMPARE(X)
#undef X
#define X(name, ...) ZX_ENTRY(LOAD_##name) ZX_ENTRY(LOADX_##name)
      ZX_WORD_LOADS(X)
#undef X
#define X(name, ...)                                                                   \
  ZX_ENTRY(STORE_##name) ZX_ENTRY(STOREX_##name) ZX_ENTRY(STOREK_##name)
      ZX_WORD_STORES(X)
#undef X
#define X(count) ZX_ENTRY(CALL##count)
      ZX_WORD_CALLS_OF(X)
#undef X
#undef ZX_ENTRY
      /* clang-format on */
  };
  if (!r) {
    for (uint32_t i = 0; i < binding->count; i++) {
      ZxWordStep *step = &binding->steps[i];
      i += (uint32_t)word_extra(step);
      step->go = offsets[step->go];
    }
    return zx_void();
  }
  /* The memory of a 64-bit host never moves, but it can start and grow. */
  const char *const table = (const char *)r->steps;
  const char *const limit = (const char *)(r->stack->values + r->stack->capacity);
  unsigned char *memory = r->memory.base;
  uint64_t size = r->memory.size;
#define A regs[s->a]
#define B regs[s->b]
#define C regs[s->c]
#define D regs[s->d]
#define W(value) ((uint32_t)(value))
#define GO() goto *((const char *) && anchor + s->go)
#define NEXT()                                                                         \
  do {                                                                                 \
    s++;                                                                               \
    GO();                                                                              \
  } while (0)
#define IF(condition)                                                                  \
  do {                                                                                 \
    if (condition) {                                                                   \
      s += s->t;                                                                       \
      GO();                                                                            \
    }                                                                                  \
    NEXT();                                                                            \
  } while (0)
#define FRESH() (memory = r->memory.base, size = r->memory.size)
#define CHECK(at, bytes)                                                               \
  if (__builtin_expect((uint64_t)(at) + (bytes) > size, 0)) {                          \
    word_outside(r, regs, s);                                                          \
  }
  GO();
anchor: /* Handler distances count from here. */
op_CONST:
  A = s->k;
  NEXT();
op_CONST64:
  A = ((const ZxWordMore *)(const void *)(s + 1))->bits;
  s += 2;
  GO();
op_MOVE:
  A = B;
  NEXT();
op_MOVE2:
  A = B;
  C = D;
  NEXT();
op_MOVE3:
  A = B;
  C = D;
  regs[s->e] = regs[s->f];
  NEXT();
op_MOVE_JUMP:
  A = B;
  s += s->t;
  GO();
op_MOVE2_JUMP:
  A = B;
  C = D;
  s += (int32_t)s->k;
  GO();
op_CONST_JUMP:
  A = s->k;
  s += s->t;
  GO();
op_ADDK:
  A = W(B + s->k);
  NEXT();
op_ADDK_JUMP:
  A = W(B + s->k);
  s += s->t;
  GO();
op_SHLK_ADD:
  A = W(B + (C << s->d));
  NEXT();
op_SCALE:
  A = W(C * s->d + s->k);
  NEXT();
op_SUM:
  A = W(B + C * s->d + s->k);
  NEXT();
op_RSUBK:
  A = W(s->k - B);
  NEXT();
op_ASHR:
  A = zx_i32_ashr(W(B), W(C));
  NEXT();
op_ASHRK:
  A = zx_i32_ashr(W(B), s->k);
  NEXT();
op_ASHR64:
  A = zx_i64_ashr(B, C);
  NEXT();
op_ASHRK64:
  A = zx_i64_ashr(B, s->k);
  NEXT();
#define DIVIDE(type, op)                                                               \
  if (__builtin_expect(!W(C), 0)) {                                                    \
    word_by_zero(r, regs, s);                                                          \
  }                                                                                    \
  A = W((type)(int32_t)W(B) op(type)(int32_t) W(C));                                   \
  NEXT();
op_SDIV:
  DIVIDE(int64_t, /)
op_SREM:
  DIVIDE(int64_t, %)
op_UDIV:
  DIVIDE(uint32_t, /)
op_UREM:
  DIVIDE(uint32_t, %)
op_WIDE:
  A = word_wide(r, regs, s);
  NEXT();
op_NEG64:
  A = UINT64_C(0) - B;
  NEXT();
op_TRUNC:
  A = W(B);
  NEXT();
op_SEXT:
  A = (uint64_t)(int64_t)(int32_t)W(B);
  NEXT();
op_SIGNED_F64:
  A = word_bits((int32_t)W(B));
  NEXT();
op_WORD_F64:
  A = word_bits(W(B));
  NEXT();
op_CONVERT:
  A = word_convert(r, regs, s);
  NEXT();
op_F64_ADD:
  A = word_bits(word_double(B) + word_double(C));
  NEXT();
op_F64_SUB:
  A = word_bits(word_double(B) - word_double(C));
  NEXT();
op_F64_MUL:
  A = word_bits(word_double(B) * word_double(C));
  NEXT();
op_F64_DIV:
  A = word_bits(word_double(B) / word_double(C));
  NEXT();
op_F64_NEG:
  A = word_bits(-word_double(B));
  NEXT();
op_F32_ADD:
  A = word_bits((float)word_double(B) + (float)word_double(C));
  NEXT();
op_F32_SUB:
  A = word_bits((float)word_double(B) - (float)word_double(C));
  NEXT();
op_F32_MUL:
  A = word_bits((float)word_double(B) * (float)word_double(C));
  NEXT();
op_F32_DIV:
  A = word_bits((float)word_double(B) / (float)word_double(C));
  NEXT();
op_F64_EQ:
  A = word_double(B) == word_double(C);
  NEXT();
op_F64_NE:
  A = word_double(B) != word_double(C);
  NEXT();
op_F64_LT:
  A = word_double(B) < word_double(C);
  NEXT();
op_F64_LE:
  A = word_double(B) <= word_double(C);
  NEXT();
op_F64_GT:
  A = word_double(B) > word_double(C);
  NEXT();
op_F64_GE:
  A = word_double(B) >= word_double(C);
  NEXT();
op_SELECT:
  A = B ? C : D;
  NEXT();
op_JUMP:
  s += s->t;
  GO();
op_TURN:
  if (__builtin_expect(
          !(++((ZxWords *)(uintptr_t)word_frame(regs)->plan)->turns % ZX_STEP_LOOK),
          0)) {
    word_look(r, regs, s);
    FRESH();
  }
  s += s->t;
  GO();
op_IF_FALSE:
  IF(!A);
op_IF_TRUE:
  IF(A);
op_IF_DYN:
  IF(zx_step_condition(word_values(regs, word_frame(regs)->plan) + s->a));
op_IF_GLOBAL:
  IF(zx_step_condition(&r->program.modules[s->a].globals[s->b]));
op_UNLESS_DYN:
  IF(!zx_step_condition(word_values(regs, word_frame(regs)->plan) + s->a));
op_UNLESS_GLOBAL:
  IF(!zx_step_condition(&r->program.modules[s->a].globals[s->b]));
op_IF_LOADED_EQ: {
  uint32_t at = W(A + s->b), word;
  CHECK(at, 4)
  memcpy(&word, memory + at, sizeof word);
  IF(word == s->k);
}
op_IF_LOADED_NE: {
  uint32_t at = W(A + s->b), word;
  CHECK(at, 4)
  memcpy(&word, memory + at, sizeof word);
  IF(word != s->k);
}
op_IF_BYTE_EQ: {
  uint32_t at = W(A + B);
  CHECK(at, 1)
  IF(memory[at] == s->k);
}
op_IF_BYTE_NE: {
  uint32_t at = W(A + B);
  CHECK(at, 1)
  IF(memory[at] != s->k);
}
op_GLOBAL_WORD:
  A = (uint32_t)r->program.modules[s->k].globals[s->c].number;
  NEXT();
op_GLOBAL_BITS:
  A = r->program.modules[s->k].globals[s->c].word;
  NEXT();
op_GLOBAL_DYN:
  word_values(regs, word_frame(regs)->plan)[s->a] =
      r->program.modules[s->k].globals[s->c];
  NEXT();
op_SET_WORD:
  r->program.modules[s->k].globals[s->c] = (ZxValue){ZX_NUMBER, .number = W(A)};
  NEXT();
op_SET_BITS:
  r->program.modules[s->k].globals[s->c] =
      (ZxValue){s->b ? ZX_WORD : ZX_NUMBER, .word = A};
  NEXT();
op_COPY_DYN: {
  ZxValue *values = word_values(regs, word_frame(regs)->plan);
  values[s->a] = values[s->b];
  NEXT();
}
op_LINE:
  word_frame(regs)->frame.line = s->k;
  NEXT();
op_CLEAR_DYN:
  zx_clear_values(word_values(regs, word_frame(regs)->plan) + s->a, s->b);
  NEXT();
#define ENTER(count)                                                                   \
  {                                                                                    \
    ZxMemory *m = &r->memory;                                                          \
    uint32_t bytes = (count), room = (bytes + 15) & ~UINT32_C(15);                     \
    if (m->stack_limit && m->stack >= m->stack_limit && room <= 256 &&                 \
        room <= m->stack - m->stack_limit && m->stack <= size) {                       \
      uint32_t at = m->stack -= room;                                                  \
      for (uint32_t i = 0; i < room; i += 16) {                                        \
        memset(memory + at + i, 0, 16);                                                \
      }                                                                                \
      A = at;                                                                          \
    } else {                                                                           \
      A = word_enter(r, regs, s, bytes);                                               \
      FRESH();                                                                         \
    }                                                                                  \
    NEXT();                                                                            \
  }
op_ENTER:
  ENTER(W(B))
op_ENTERK:
  ENTER(s->k)
op_LEAVE:
  zx_memory_stack_leave(&r->memory, W(B));
  NEXT();
op_LEAVEK:
  zx_memory_stack_leave(&r->memory, s->k);
  NEXT();
op_MEMORY:
  A = word_memory_step(r, regs, s);
  FRESH();
  NEXT();
op_MEMORY_VOID:
  word_memory_step(r, regs, s);
  FRESH();
  NEXT();
op_ANY:
  word_step_any(r, regs, s);
  FRESH();
  s += 2;
  GO();
#define SIGNED(value) ((int32_t)(value))
#define WORD_SHIFT 31
#define X(name, value)                                                                 \
  op_I32_##name : {                                                                    \
    uint32_t x = W(B), y = W(C);                                                       \
    A = (uint32_t)(value);                                                             \
    NEXT();                                                                            \
  }                                                                                    \
  op_I32_##name##_K : {                                                                \
    uint32_t x = W(B), y = s->k;                                                       \
    A = (uint32_t)(value);                                                             \
    NEXT();                                                                            \
  }
  ZX_WORD_BINARY(X)
#undef X
#undef WORD_SHIFT
#define X(name, value)                                                                 \
  op_IS_##name : {                                                                     \
    uint32_t x = W(B), y = W(C);                                                       \
    A = (value);                                                                       \
    NEXT();                                                                            \
  }                                                                                    \
  op_IS_##name##_K : {                                                                 \
    uint32_t x = W(B), y = s->k;                                                       \
    A = (value);                                                                       \
    NEXT();                                                                            \
  }                                                                                    \
  op_IF_##name : {                                                                     \
    uint32_t x = W(A), y = W(B);                                                       \
    IF(value);                                                                         \
  }                                                                                    \
  op_IF_##name##_K : {                                                                 \
    uint32_t x = W(A), y = s->k;                                                       \
    IF(value);                                                                         \
  }
  ZX_WORD_COMPARE(X)
#undef X
#undef SIGNED
#define SIGNED(value) ((int64_t)(value))
#define WORD_SHIFT 63
#define WIDE_K ((uint64_t)(int64_t)(int32_t)s->k)
#define X(name, value)                                                                 \
  op_I64_##name : {                                                                    \
    uint64_t x = B, y = C;                                                             \
    A = (value);                                                                       \
    NEXT();                                                                            \
  }                                                                                    \
  op_I64_##name##_K : {                                                                \
    uint64_t x = B, y = WIDE_K;                                                        \
    A = (value);                                                                       \
    NEXT();                                                                            \
  }
  ZX_WORD_BINARY(X)
#undef X
#undef WORD_SHIFT
#define X(name, value)                                                                 \
  op_IS64_##name : {                                                                   \
    uint64_t x = B, y = C;                                                             \
    A = (value);                                                                       \
    NEXT();                                                                            \
  }                                                                                    \
  op_IS64_##name##_K : {                                                               \
    uint64_t x = B, y = WIDE_K;                                                        \
    A = (value);                                                                       \
    NEXT();                                                                            \
  }                                                                                    \
  op_IF64_##name : {                                                                   \
    uint64_t x = A, y = B;                                                             \
    IF(value);                                                                         \
  }                                                                                    \
  op_IF64_##name##_K : {                                                               \
    uint64_t x = A, y = WIDE_K;                                                        \
    IF(value);                                                                         \
  }
  ZX_WORD_COMPARE(X)
#undef X
#undef SIGNED
#undef WIDE_K
#define X(name, bytes, type, value)                                                    \
  op_LOAD_##name : {                                                                   \
    uint32_t at = W(B + s->k);                                                         \
    type v;                                                                            \
    CHECK(at, bytes)                                                                   \
    memcpy(&v, memory + at, bytes);                                                    \
    A = (value);                                                                       \
    NEXT();                                                                            \
  }                                                                                    \
  op_LOADX_##name : {                                                                  \
    uint32_t at = W(B + C * s->d + s->k);                                              \
    type v;                                                                            \
    CHECK(at, bytes)                                                                   \
    memcpy(&v, memory + at, bytes);                                                    \
    A = (value);                                                                       \
    NEXT();                                                                            \
  }
  ZX_WORD_LOADS(X)
#undef X
#define X(name, bytes, type, value)                                                    \
  op_STORE_##name : {                                                                  \
    uint32_t at = W(A + s->k);                                                         \
    uint64_t w = B;                                                                    \
    type v = (value);                                                                  \
    CHECK(at, bytes)                                                                   \
    memcpy(memory + at, &v, bytes);                                                    \
    NEXT();                                                                            \
  }                                                                                    \
  op_STOREX_##name : {                                                                 \
    uint32_t at = W(A + C * s->d + s->k);                                              \
    uint64_t w = B;                                                                    \
    type v = (value);                                                                  \
    CHECK(at, bytes)                                                                   \
    memcpy(memory + at, &v, bytes);                                                    \
    NEXT();                                                                            \
  }                                                                                    \
  op_STOREK_##name : {                                                                 \
    uint32_t at = W(A + s->b);                                                         \
    uint64_t w = s->k;                                                                 \
    type v = (value);                                                                  \
    CHECK(at, bytes)                                                                   \
    memcpy(memory + at, &v, bytes);                                                    \
    NEXT();                                                                            \
  }
  ZX_WORD_STORES(X)
#undef X
#define CALL(count)                                                                    \
  {                                                                                    \
    const ZxWords *callee = *(const ZxWords *const *)(const void *)(table + s->t);     \
    uint64_t *next = (uint64_t *)(void *)((char *)regs + s->k);                        \
    if (__builtin_expect(!callee || r->depth >= ZX_CALL_DEPTH, 0) ||                   \
        __builtin_expect((size_t)(limit - (const char *)next) <                        \
                             (size_t)callee->bytes + WORD_SLACK,                       \
                         0)) {                                                         \
      word_call_out(r, regs, s);                                                       \
      FRESH();                                                                         \
      s += s->b;                                                                       \
      GO();                                                                            \
    }                                                                                  \
    const uint16_t *from = ((const ZxWordMore *)(const void *)(s + 1))->registers;     \
    _Pragma("GCC unroll 8") for (uint32_t i = (count); i-- > 0;) {                     \
      next[i] = regs[from[i]];                                                         \
    }                                                                                  \
    ZxWordFrame *frame = word_frame(next);                                             \
    word_frame(regs)->at = s;                                                          \
    frame->caller = regs;                                                              \
    frame->plan = callee;                                                              \
    frame->linked = 0;                                                                 \
    r->depth++;                                                                        \
    if (callee->boxed) {                                                               \
      zx_clear_values(word_values(next, callee), callee->boxed);                       \
      word_pass_values(regs, next, callee, from);                                      \
    }                                                                                  \
    regs = next;                                                                       \
    s = callee->steps;                                                                 \
    GO();                                                                              \
  }
#define X(count) op_CALL##count : CALL(count##u)
  ZX_WORD_CALLS_OF(X)
#undef X
op_CALLN:
  CALL(callee->arity)
  uint64_t result;
op_RETURNK:
  result = s->k;
  goto leave;
op_RETURN:
  result = A;
leave: {
  ZxWordFrame *done = word_frame(regs);
  uint64_t *caller = done->caller;
  if (__builtin_expect(!caller, 0)) {
    return word_tagged(done->plan->result, result);
  }
  r->depth--;
  regs = caller;
  s = word_frame(regs)->at;
  A = result;
  s += s->b;
  GO();
}
op_RETURN_DYN: {
  ZxWordFrame *done = word_frame(regs);
  ZxValue value = word_values(regs, done->plan)[s->a];
  if (!done->caller) {
    return value;
  }
  r->depth--;
  regs = done->caller;
  done = word_frame(regs);
  s = done->at;
  word_values(regs, done->plan)[s->a] = value;
  s += s->b;
  GO();
}
#undef A
#undef B
#undef C
#undef D
#undef W
#undef GO
#undef NEXT
#undef IF
#undef FRESH
#undef CHECK
#undef DIVIDE
#undef ENTER
#undef CALL
}

/* The portable library leaves memory of its own to its host, so it runs the steps. */
#ifdef ZX_PORTABLE
static int zx_words_finish(ZxRuntime *r, ZxWords *plan) {
  (void)r;
  zx_words_run(NULL, NULL, NULL, plan);
  return 1;
}

static ZxValue word_run(ZxRuntime *r, uint64_t *regs, const ZxWordStep *s,
                        const void *code) {
  (void)code;
  return zx_words_run(r, regs, s, NULL);
}
#else
#include "word_x86.h"
#include "word_keep.h"
#define ZX_KEPT_CODE

static int zx_words_finish(ZxRuntime *r, ZxWords *plan) {
  X86Room *room = x86_room(r);
  if (room) {
    return x86_compile(r, room, plan);
  }
  zx_words_run(NULL, NULL, NULL, plan);
  return 1;
}

static ZxValue word_run(ZxRuntime *r, uint64_t *regs, const ZxWordStep *s,
                        const void *code) {
  X86Room *room = r->steps->code;
  return room->base ? x86_run(r, room, regs, code) : zx_words_run(r, regs, s, NULL);
}
#endif

/* Places a frame for PLAN on the value stack below PARENT. Returns its registers. */
static uint64_t *word_base(ZxRuntime *r, const ZxWords *plan, ZxFrame *parent,
                           ZxValue closure) {
  ZxStackChunk *stack = r->stack;
  size_t used = stack ? stack->used : 0;
  size_t need = (plan->bytes + WORD_SLACK) / sizeof(ZxValue) + 1;
  ZxWordFrame *base = (ZxWordFrame *)(void *)zx_stack_room(r, need);
  uint64_t *regs = (uint64_t *)(void *)((char *)base + WORD_HEAD);
  ZxValue *values = word_values(regs, plan);
  base->frame = (ZxFrame){.parent = parent,
                          .closure = closure,
                          .registers = values,
                          .locals = values,
                          .nregisters = plan->boxed,
                          .stack = stack ? stack : r->stack_base,
                          .stack_used = used};
  base->caller = NULL;
  base->plan = plan;
  base->at = plan->steps;
  base->linked = 1;
  zx_clear_values(values, plan->boxed);
  return regs;
}

/* Runs a call from its start. Returns zero, before any effect, when an argument is
   not of its type or no frame fits: the ordinary entry then reports it. */
static int zx_words_call(ZxRuntime *r, ZxWords *plan, ZxValue closure,
                         const ZxValue *args, size_t argc, ZxValue *result) {
  if (argc < plan->arity || r->depth >= ZX_CALL_DEPTH ||
      (!zx_stack_fits(r, &plan) && !zx_stack_measure(r))) {
    return 0;
  }
  for (uint32_t i = 0; i < plan->arity; i++) {
    uint32_t type = plan->parameters[i];
    int tag = args[i].type;
    if (type < WORD_DYNAMIC && tag != (type == ZX01_I64    ? ZX_WORD
                                       : type == ZX01_BOOL ? ZX_BOOLEAN
                                                           : ZX_NUMBER)) {
      return 0;
    }
    if (type == ZX01_I32 && (!(args[i].number >= 0 && args[i].number <= UINT32_MAX) ||
                             (uint32_t)args[i].number != args[i].number)) {
      return 0;
    }
  }
  ZxFrame *caller = r->frame;
  uint64_t *regs = word_base(r, plan, caller, closure);
  ZxWordFrame *base = word_frame(regs);
  r->depth++;
  zx_raise_runtime(r);
  for (uint32_t i = 0; i < plan->arity; i++) {
    uint32_t type = plan->parameters[i];
    if (type >= WORD_DYNAMIC) {
      word_values(regs, plan)[i] = args[i];
    } else if (type == ZX01_F32) {
      regs[i] = word_bits((float)args[i].number);
    } else {
      regs[i] = word_raw(type, args[i]);
    }
  }
  *result = word_run(r, regs, plan->steps, plan->start);
  zx_leave_frame(r, &base->frame);
  return 1;
}

/* Goes on with a call of the ordinary interpreter at the loop that begins at
   instruction PC. The new frame stands in for ACTIVE, which its owner leaves. */
static int zx_words_loop(ZxRuntime *r, ZxWords *plan, ZxFrame *active, uint32_t pc,
                         ZxValue *result) {
  const ZxWordLoop *loop = plan->loops, *end = loop + plan->loop_count;
  while (loop < end && loop->pc != pc) {
    loop++;
  }
  if (loop == end) {
    return 0;
  }
  uint64_t *regs = word_base(r, plan, active->parent, active->closure);
  ZxWordFrame *base = word_frame(regs);
  base->frame.line = active->line;
  for (uint32_t i = 0; i < loop->count; i++) {
    ZxWordBox box = plan->boxes[loop->first + i];
    if (box.type >= WORD_DYNAMIC) {
      word_values(regs, plan)[box.reg] = active->registers[box.reg];
    } else {
      regs[box.reg] = word_raw(box.type, active->registers[box.reg]);
    }
  }
  *result = word_run(r, regs, plan->steps + loop->step, loop->code);
  r->frame = active;
  r->stack = base->frame.stack;
  r->stack->used = base->frame.stack_used;
  return 1;
}
