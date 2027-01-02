#include "heap.h"
#include "image.h"
#include "guarded.h"
#include "i32.h"
#include "typed.h"
/* Whether the function will soon run as machine code of untagged words. */
static int zx_words_expected(ZxRuntime *r, uint32_t index);
#include "trace_batch.h"
#include <stdlib.h>
#include <string.h>
#if defined(__SSE2__) && !defined(__ZIRAN__)
#include <emmintrin.h>
#endif
#ifdef ZIRAN_GUEST_PROFILE
#include "guest.h"
#endif

/* Compiled loops that no trace could run. Planning one costs more than a short loop,
   and a small function can begin its loop anew in every call, so wait longer after each
   failure. */
typedef struct {
  const ZxInstruction *code;
  unsigned tail;
  uint8_t wait, step;
} DeclinedLoop;

static _Thread_local DeclinedLoop declined_compiled[64];

static int zx_compiled_batch(ZxRuntime *r, ZxFrame *frame, const ZxFunction *f,
                             unsigned top, unsigned tail) {
  DeclinedLoop *loop =
      &declined_compiled[(((uintptr_t)f->code >> 4) + tail) %
                         (sizeof declined_compiled / sizeof *declined_compiled)];
  int known = loop->code == f->code && loop->tail == tail;
  if (known && loop->wait) {
    loop->wait--;
    return 0;
  }
  int batch = zx_trace_batch(r, frame, top, tail);
  uint8_t step = batch ? 0 : known ? loop->step * 2 + 1 : 1;
  *loop = (DeclinedLoop){f->code, tail, step, step};
  return batch;
}

/* A compiled loop may see a different callable from the one predicted at
   build time. Reconstruct its logical register order only on a sampled miss.
   The trace cannot allocate VM objects, collect or call user code, so the
   native frame remains the only GC root throughout this operation. */
int zx_native_trace(ZxRuntime *r, ZxFrame *frame, unsigned top, unsigned tail,
                    const uint8_t *map, ZxValue *const *locals) {
  const ZxFunction *f = &r->program.functions[frame->closure.heap->function];
  zx_ready_function(r, frame->closure.heap->function);
  if (!f->code || tail >= f->length || top >= tail || f->registers > ZX_TRACE_REGS ||
      frame->nregisters > f->registers) {
    return 0;
  }
  if (!map) {
    return zx_compiled_batch(r, frame, f, top, tail);
  }
  ZxValue values[ZX_TRACE_REGS];
  ZxFrame view = *frame;
  view.registers = values;
  view.nregisters = f->registers;
  for (unsigned i = 0; i < view.nregisters; ++i) {
    unsigned slot = map[i];
    values[i] = slot < frame->nregisters ? frame->registers[slot]
                                         : *locals[slot - frame->nregisters];
  }
  if (!zx_compiled_batch(r, &view, f, top, tail)) {
    return 0;
  }
  for (unsigned i = 0; i < view.nregisters; ++i) {
    unsigned slot = map[i];
    ZxValue *dest = slot < frame->nregisters ? frame->registers + slot
                                             : locals[slot - frame->nregisters];
    *dest = values[i];
  }
  return 1;
}

/* ---------- repeated functions ---------- */

#define R(i) (*zx_frame_register(&frame, (i)))
#define S(i)                                                                           \
  ((i) < r->program.string_count ? r->program.strings[(i)]                             \
                                 : (zx_error("bad string reference"), zx_void()))
#define ZX_VALUE_COUNT(first, step)                                                    \
  (count > (first) ? 1 + (count - 1 - (first)) / (step) : 0)
#define ZX_COUNT(name) name##_count
#define ZX_VALUES(name, read, first, step)                                             \
  size_t ZX_COUNT(name) = ZX_VALUE_COUNT(first, step);                                 \
  ZxValue name[ZX_COUNT(name) ? ZX_COUNT(name) : 1];                                   \
  for (size_t i = 0; i < ZX_COUNT(name); i++)                                          \
  name[i] = read(a[(first) + i * (step)])

/* A function that keeps running gets a second form of its decoded code. One
   step can stand for several instructions: a constant and the operation that
   reads it, a comparison and its branch, up to three register copies, or a
   source line and the operation it describes. Direct and closure calls between
   such functions stay in one loop and keep their frames on the value stack.
   Every live register receives the value the instructions would write, so
   collection, loop traces and diagnostics see the same frame. */
#define ZX_I32_STEPS(X)                                                                \
  X(ADD, zx_word_add(x, y))                                                            \
  X(SUB, zx_word_sub(x, y))                                                            \
  X(MUL, (uint32_t)x *(uint32_t)y)                                                     \
  X(BAND, (uint32_t)x &(uint32_t)y)                                                    \
  X(BOR, (uint32_t)x | (uint32_t)y)                                                    \
  X(XOR, (uint32_t)x ^ (uint32_t)y)                                                    \
  X(SHL, (uint32_t)x << ((uint32_t)y & 31))                                            \
  X(LSHR, (uint32_t)x >> ((uint32_t)y & 31))                                           \
  X(ASHR, zx_i32_ashr((uint32_t)x, (uint32_t)y))

/* Predicates in portable order. Unsigned words compare as Numbers. */
#define ZX_COMPARE_STEPS(X)                                                            \
  X(0, x == y)                                                                         \
  X(1, x != y)                                                                         \
  X(2, (int32_t)(uint32_t)x < (int32_t)(uint32_t)y)                                    \
  X(3, (int32_t)(uint32_t)x <= (int32_t)(uint32_t)y)                                   \
  X(4, (int32_t)(uint32_t)x > (int32_t)(uint32_t)y)                                    \
  X(5, (int32_t)(uint32_t)x >= (int32_t)(uint32_t)y)                                   \
  X(6, x < y)                                                                          \
  X(7, x <= y)                                                                         \
  X(8, x > y)                                                                          \
  X(9, x >= y)

#define ZX_FLOAT_STEPS(X) X(ADD, x + y) X(SUB, x - y) X(MUL, x *y) X(DIV, x / y)

#ifdef ZX_LIVE_CODE
#define ZX_TURN_STEP(X) X(STEP_TURN)
#else
#define ZX_TURN_STEP(X)
#endif
#define ZX_BASE_STEPS(X)                                                               \
  X(STEP_ANY)                                                                          \
  X(STEP_LINE)                                                                         \
  X(STEP_NUMBER)                                                                       \
  X(STEP_MOVE)                                                                         \
  X(STEP_MOVE2)                                                                        \
  X(STEP_MOVE3)                                                                        \
  X(STEP_MOVE_CLEAR)                                                                   \
  X(STEP_MOVE2_CLEAR)                                                                  \
  X(STEP_CLEAR)                                                                        \
  X(STEP_GLOBAL_GET)                                                                   \
  X(STEP_GLOBAL_SET)                                                                   \
  X(STEP_STRING)                                                                       \
  X(STEP_UNDEFINED)                                                                    \
  X(STEP_SELECT)                                                                       \
  X(STEP_CONVERT)                                                                      \
  X(STEP_UNBOX)                                                                        \
  X(STEP_GET)                                                                          \
  X(STEP_LOOP)                                                                         \
  X(STEP_REPEAT)                                                                       \
  X(STEP_JUMP)                                                                         \
  X(STEP_MOVE_JUMP)                                                                    \
  X(STEP_MOVE2_JUMP)                                                                   \
  ZX_TURN_STEP(X)                                                                      \
  X(STEP_TEST_GLOBAL)                                                                  \
  X(STEP_BRANCH)                                                                       \
  X(STEP_RETURN)                                                                       \
  X(STEP_DIRECT)                                                                       \
  X(STEP_CALL)                                                                         \
  X(STEP_METHOD)                                                                       \
  X(STEP_BUILTIN)                                                                      \
  X(STEP_TAG)                                                                          \
  X(STEP_LOCAL)                                                                        \
  X(STEP_CAPTURE)                                                                      \
  X(STEP_NOT)                                                                          \
  X(STEP_INTRINSIC)                                                                    \
  X(STEP_TYPE)                                                                         \
  X(STEP_LENGTH)                                                                       \
  X(STEP_SAME)                                                                         \
  X(STEP_TEST_SAME)                                                                    \
  X(STEP_ELEMENT)                                                                      \
  X(STEP_ARITHMETIC)                                                                   \
  X(STEP_NUMERIC)                                                                      \
  X(STEP_MEMORY)                                                                       \
  X(STEP_STACK_ENTER_K)                                                                \
  X(STEP_STACK_ENTER)                                                                  \
  X(STEP_STACK_LEAVE)                                                                  \
  X(STEP_WHOLE)                                                                        \
  X(STEP_NEG)                                                                          \
  X(STEP_SCALE_ADD)                                                                    \
  X(STEP_LOAD_U8)                                                                      \
  X(STEP_LOAD_F32)                                                                     \
  X(STEP_LOAD_U16)                                                                     \
  X(STEP_LOAD_S16)                                                                     \
  X(STEP_LOAD_OFFSET_WORD)                                                             \
  X(STEP_LOAD_WORD)                                                                    \
  X(STEP_LOAD)                                                                         \
  X(STEP_STORE_I8)                                                                     \
  X(STEP_STORE_WORD)                                                                   \
  X(STEP_STORE_POINTER)                                                                \
  X(STEP_STORE_OFFSET_WORD)                                                            \
  X(STEP_STORE_OFFSET_POINTER)                                                         \
  X(STEP_STORE)                                                                        \
  X(STEP_SCALE_LOAD_WORD)                                                              \
  X(STEP_WORD_EQ)                                                                      \
  X(STEP_WORD_NE)                                                                      \
  X(STEP_WORD_BOUND)                                                                   \
  X(STEP_I64_LITERAL)                                                                  \
  X(STEP_I64_OP)                                                                       \
  X(STEP_I64_OP_K)                                                                     \
  X(STEP_BYTE_EQ)                                                                      \
  X(STEP_BYTE_NE)                                                                      \
  X(STEP_ADD_LOAD)

#define ZX_ENTRY(id) id,

enum {
  ZX_BASE_STEPS(ZX_ENTRY)

#define X(name, value) ZX_ENTRY(STEP_I32_##name) ZX_ENTRY(STEP_I32_##name##_K)
      ZX_I32_STEPS(X)
#undef X
#define X(name, value) ZX_ENTRY(STEP_COMPARE_##name) ZX_ENTRY(STEP_COMPARE_##name##_K)
          ZX_COMPARE_STEPS(X)
#undef X
#define X(name, value) ZX_ENTRY(STEP_TEST_##name) ZX_ENTRY(STEP_TEST_##name##_K)
              ZX_COMPARE_STEPS(X)
#undef X
#define X(name, value) ZX_ENTRY(STEP_IF_##name) ZX_ENTRY(STEP_IF_##name##_K)
                  ZX_COMPARE_STEPS(X)
#undef X
#define X(name, value) ZX_ENTRY(STEP_F64_##name) ZX_ENTRY(STEP_F64_##name##_K)
                      ZX_FLOAT_STEPS(X)
#undef X
#define X(name, value) ZX_ENTRY(STEP_F32_##name)
                          ZX_FLOAT_STEPS(X)
#undef X
                              STEP_COUNT
};
#undef ZX_ENTRY

_Static_assert(STEP_COUNT <= UINT8_MAX + 1, "step opcode must fit in one byte");

#if defined(__x86_64__) && defined(__GNUC__) && defined(__ELF__) && !defined(__ILP32__)
#define ZX_THREADED
#endif

/* Extra destinations at range exit, encoded as slot + 1 so zero means absent. */
typedef union {
  struct {
    uint8_t index, sum, byte, signed_byte;
  } read;

  struct {
    uint8_t address, raw, masked;
  } fill;
} ZxRangeExit;

typedef struct {
  uint8_t op;
  uint8_t omitted; /* Number of dead intermediate writes in address calculations. */

  union {
    uint16_t advance;  /* Distance to the true successor of a conditional step. */
    uint16_t loaded;   /* Destination of an indexed word load. */
    uint16_t complete; /* The range can publish all final registers. */
  };

  /* Source line to record before the step runs, or zero. */
  uint32_t line;
  uint32_t a, b, c;

  union {
    uint32_t d;
    ZxRangeExit outputs; /* A planned range never enters a trace. */
  };

  union {
    double number;
    uint64_t bits;
    uint32_t words[2];
    const ZxInstruction *code;
  };
#ifdef ZX_THREADED
  const void *handler; /* Process-local, never decoded from the image. */
#endif
} ZxStep;

/* Calls and loop turns between two looks at a busy function. ZX_LIVE_CODE gives
   their number for a host that translates while the program runs. Such a host
   expects the registers of the original instructions, and needs no traces: they
   interpret its loops no faster until these are translated. */
#ifdef ZX_LIVE_CODE
enum { ZX_STEP_LOOK = ZX_LIVE_CODE, ZX_STEP_TIDY = 0, ZX_STEP_TRACE = 0 };
#else
enum { ZX_STEP_LOOK = 1 << 16, ZX_STEP_TIDY = 1, ZX_STEP_TRACE = 1 };
#endif

static ZxValue zx_run_steps(ZxRuntime *r, ZxFrame *base, ZxFrame *frame, ZxSteps *plan,
                            ZxStep *s, const ZxValue *args, size_t argc);

/* Only successful, pure word calls enter this small per-plan table. A hit
   at a shallower or equal depth has at least as much recursion budget. */
typedef struct {
  uint32_t argument, result, depth;
} ZxWordCall;

enum { ZX_WORD_CALLS = 16 };

struct ZxSteps {
  ZxWordCall *memo;
  ZxHeap *direct;
  uint64_t turns;
  /* The original instructions or their tidied form, one for one. */
  const ZxInstruction *code;
  uint32_t function, arity, registers, locals, count;
  /* Parameters accept any value. */
  unsigned char untyped;
  /* The body reads or replaces a parameter slot after entry, so arguments
     need storage of their own. */
  unsigned char own_arguments;
  /* Each direct argument initializes the same numbered register. */
  unsigned char ordered_arguments;
  /* A call starts a task, which only the ordinary call does. */
  unsigned char async;
  /* A nonzero global returns directly without running the initializer. */
  unsigned char guarded_global;
  /* Leading steps that copy the arguments of a verified direct call, and
     those that need no conversion for any other caller either. */
  uint32_t arguments, plain;
  ZxStep steps[];
};

/* A frame entered inside the loop, with the call that its caller goes on after. */
typedef struct {
  ZxFrame frame;
#ifndef ZX_RESUMABLE /* The caller's own frame has it. */
  ZxSteps *plan;
  ZxStep *call;
  const ZxValue *args;
  size_t argc;
#endif
} ZxStepFrame;

/* A function gets its second form after this many entries. Making that form costs more
 * than running straight code a few times. A loop edge counts for several entries. Tests
 * set the first to 1. */
#ifndef ZX_STEP_ENTRIES
#define ZX_STEP_ENTRIES 64
#endif
#ifndef ZX_STEP_EDGE
#define ZX_STEP_EDGE 4
#endif

enum {
  ZX_STEP_FRAME = (sizeof(ZxStepFrame) + sizeof(ZxValue) - 1) / sizeof(ZxValue),
  ZX_STEP_REPLAY = UINT32_MAX,
  ZX_STEP_RETRY = 256
};

#define ZX_STEP_COLD UINT32_MAX

/* Words live in frames as exact Numbers. Addition and subtraction leave that
   form only when the result wraps. */
static inline double zx_word_add(double x, double y) {
  double sum = x + y;
  return sum < 0x1p32 ? sum : sum - 0x1p32;
}

static inline double zx_word_sub(double x, double y) {
  double difference = x - y;
  return difference >= 0 ? difference : difference + 0x1p32;
}

static int zx_i32_step(unsigned op) {
  switch (op) {
#define X(name, value)                                                                 \
  case ZX01_##name:                                                                    \
    return STEP_I32_##name;
    ZX_I32_STEPS(X)
#undef X
  default:
    return 0;
  }
}

static int zx_f64_step(unsigned op) {
  switch (op) {
#define X(name, value)                                                                 \
  case ZX01_##name:                                                                    \
    return STEP_F64_##name;
    ZX_FLOAT_STEPS(X)
#undef X
  default:
    return 0;
  }
}

#include "step_tidy.h"

typedef struct {
  ZxSteps *plan;
  /* First step of the current straight run. Nothing merges across it. */
  uint32_t barrier;
  uint32_t line;
  /* The line in the table of the instruction being written, and the last one that
     this straight run recorded. */
  uint32_t listed, known;
} ZxStepWriter;

static ZxStep *zx_step_add(ZxStepWriter *w, uint32_t op, uint32_t a, uint32_t b,
                           uint32_t c, uint32_t d) {
  ZxStep *s = &w->plan->steps[w->plan->count++];
  *s = (ZxStep){.op = op, .a = a, .b = b, .c = c, .d = d};
  return s;
}

/* The step can fail, call or leave this run, so its line must be recorded. */
static ZxStep *zx_step_seen(ZxStepWriter *w, ZxStep *s) {
  if (w->line) {
    s->line = w->line;
    w->line = w->known = 0;
  } else if (w->listed && w->listed != w->known) {
    s->line = w->known = w->listed;
  }
  return s;
}

static ZxStep *zx_step_last(const ZxStepWriter *w) {
  return w->plan->count > w->barrier ? &w->plan->steps[w->plan->count - 1] : NULL;
}

/* An operation whose second input is the constant written just before it. */
static ZxStep *zx_step_scalar(ZxStepWriter *w, uint32_t op, uint32_t dest, uint32_t x,
                              uint32_t y, int commutes) {
  ZxStep *last = zx_step_last(w);
  /* Array indexing often leaves the scaled offset live after the addition.
     Keep all three writes. An exact word frees half the constant for the
     final destination, without enlarging every step. */
  if (op == STEP_I32_ADD && last && last->op == STEP_I32_MUL_K &&
      (last->a == x || last->a == y) && last->number > 0 &&
      last->number <= UINT32_MAX && (uint32_t)last->number == last->number) {
    uint32_t stride = (uint32_t)last->number;
    last->op = STEP_SCALE_ADD;
    last->c = last->a == x ? y : x;
    last->words[0] = stride;
    last->words[1] = dest;
    return last;
  }
  if (last && last->op == STEP_NUMBER) {
    if (commutes && last->a == x && x != y) {
      uint32_t swap = x;
      x = y;
      y = swap;
    }
    if (last->a == y && x != y) {
      last->op = op + 1;
      last->a = dest;
      last->b = x;
      last->d = y;
      return last;
    }
  }
  return zx_step_add(w, op, dest, x, 0, y);
}

static void zx_step_move(ZxStepWriter *w, uint32_t to, uint32_t from) {
  ZxStep *last = zx_step_last(w);
  if (last && last->op == STEP_MOVE) {
    last->op = STEP_MOVE2;
    last->c = to;
    last->d = from;
  } else if (last && last->op == STEP_MOVE2) {
    last->op = STEP_MOVE3;
    last->words[0] = to;
    last->words[1] = from;
  } else {
    zx_step_add(w, STEP_MOVE, to, from, 0, 0);
  }
}

static int zx_step_registers(const ZxFunction *f, const uint32_t *a, unsigned first,
                             unsigned end) {
  for (unsigned i = first; i < end; i++) {
    if (a[i] >= f->registers) {
      return 0;
    }
  }
  return 1;
}

/* Returns zero when an operand would fail the ordinary loop's checks. */
static int zx_step_write(ZxStepWriter *w, const ZxProgram *p, const ZxFunction *f,
                         uint32_t pc) {
  const ZxInstruction *code = &w->plan->code[pc];
  const uint32_t *a = code->args;
  uint32_t n = code->count;
  int op;
  w->listed = f->code_lines ? f->code_lines[pc] : 0;
#define REGISTERS(first, end)                                                          \
  if (n < (end) || !zx_step_registers(f, a, first, end)) {                             \
    return 0;                                                                          \
  }
  switch (code->op) {
  case ZX_OP_LINE:
    if (n != 1) {
      return 0;
    }
    w->line = a[0];
    /* Zero clears the recorded line; the ordinary step does that. */
    if (!a[0]) {
      break;
    }
    return 1;
  case ZX_OP_NUMBER: {
    REGISTERS(0, 1)
    uint64_t bits = (uint64_t)a[1] | ((uint64_t)a[2] << 32);
    zx_step_add(w, STEP_NUMBER, a[0], 0, 0, 0)->number = zx_literal_number(bits).number;
    return 1;
  }
  case ZX_OP_MOVE:
    REGISTERS(0, 2)
    zx_step_move(w, a[0], a[1]);
    return 1;
  case ZX_OP_CLEAR:
    if (n != 2 || a[0] > f->registers || a[1] > f->registers - a[0]) {
      return 0;
    }
    if (a[1]) {
      /* Scope exits transfer their live values before releasing scratch
         registers. The remaining pair of words fits the entire range. */
      ZxStep *last = zx_step_last(w);
      if (last && (last->op == STEP_MOVE || last->op == STEP_MOVE2)) {
        last->op = last->op == STEP_MOVE ? STEP_MOVE_CLEAR : STEP_MOVE2_CLEAR;
        last->words[0] = a[0];
        last->words[1] = a[1];
      } else {
        zx_step_add(w, STEP_CLEAR, a[0], a[1], 0, 0);
      }
    }
    return 1;
  case ZX_OP_GLOBAL_GET:
    REGISTERS(0, 1)
    if (a[1] >= p->module_count || a[2] >= p->modules[a[1]].slots) {
      return 0;
    }
    zx_step_add(w, STEP_GLOBAL_GET, a[0], a[1], a[2], 0);
    return 1;
  case ZX_OP_GLOBAL_SET:
    if (n != 3 || a[0] >= p->module_count || a[1] >= p->modules[a[0]].slots ||
        a[2] >= f->registers) {
      return 0;
    }
    zx_step_add(w, STEP_GLOBAL_SET, a[2], a[0], a[1], 0);
    return 1;
  case ZX_OP_STRING:
    REGISTERS(0, 1)
    if (n != 2 || a[1] >= p->string_count) {
      return 0;
    }
    zx_step_add(w, STEP_STRING, a[0], a[1], 0, 0);
    return 1;
  case ZX_OP_UNDEFINED:
    REGISTERS(0, 1)
    zx_step_add(w, STEP_UNDEFINED, a[0], 0, 0, 0);
    return 1;
  case ZX_OP_NULL:
  case ZX_OP_BOOLEAN:
    REGISTERS(0, 1)
    zx_step_add(w, STEP_TAG, a[0], code->op == ZX_OP_NULL ? ZX_NULL : ZX_BOOLEAN, 0, 0)
        ->number = code->op == ZX_OP_BOOLEAN && a[1];
    return 1;
  case ZX_OP_LOCAL_GET:
  case ZX_OP_CAPTURE_GET:
    REGISTERS(0, 1)
    zx_step_add(w, code->op == ZX_OP_LOCAL_GET ? STEP_LOCAL : STEP_CAPTURE, a[0], a[1],
                0, 0);
    return 1;
  case TIDY_NOTHING:
    return 1;
  case ZX_OP_BUILTIN:
    REGISTERS(0, 1)
    zx_step_seen(w, zx_step_add(w, STEP_BUILTIN, a[0], a[1], 0, 0));
    return 1;
  case TIDY_INTRINSIC:
    op = a[1] == ZX_BUILTIN_VALUE_TYPE && n == 3   ? STEP_TYPE
         : a[1] == ZX_BUILTIN_LENGTH_OF && n == 3  ? STEP_LENGTH
         : a[1] == ZX_BUILTIN_SAME_VALUE && n == 4 ? STEP_SAME
                                                   : STEP_INTRINSIC;
    if (op == STEP_INTRINSIC) {
      zx_step_seen(w, zx_step_add(w, op, a[0], a[1], n - 2, 0))->code = code;
    } else if (op == STEP_LENGTH) {
      zx_step_seen(w, zx_step_add(w, op, a[0], a[2], 0, 0));
    } else {
      zx_step_add(w, op, a[0], a[2], 0, a[n - 1]);
    }
    return 1;
  case TIDY_ELEMENT:
    zx_step_seen(w, zx_step_add(w, STEP_ELEMENT, a[0], a[1], a[2], 0));
    return 1;
  case TIDY_LAST_BOUND:
    zx_step_add(w, STEP_COMPARE_6, a[0], a[2], 1, a[3]);
    return 1;
  case TIDY_SCALAR: {
    ZxStep *step = zx_step_scalar(w, a[1], a[0], a[2], a[3], 0);
    /* The base must not consume either write that we are omitting. */
    if (step->op == STEP_SCALE_ADD && n == 5 && step->a == step->d &&
        step->c != step->a) {
      step->omitted = (a[4] & (step->a == a[2] ? 1 : 2)) != 0;
    }
    return 1;
  }
  case TIDY_LAST_CONSTANT:
  case TIDY_CONSTANT:
    /* The constant has no register of its own; the result overwrites it. */
    zx_step_add(w, a[1] + 1, a[0], a[2], code->op == TIDY_LAST_CONSTANT, a[0])->number =
        tidy_number(a + 3);
    return 1;
  case ZX_OP_ARITH:
    if (w->plan->code == f->code) {
      break;
    }
    zx_step_seen(w, zx_step_add(w, STEP_ARITHMETIC, a[0], a[2], a[1], a[3]))->code =
        code;
    return 1;
  case ZX_OP_UNARY:
    if (!a[1]) {
      REGISTERS(0, 1)
      REGISTERS(2, 3)
      zx_step_add(w, STEP_NOT, a[0], a[2], 0, 0);
      return 1;
    }
    if (a[1] != 2 || w->plan->code == f->code) {
      break;
    }
    zx_step_seen(w, zx_step_add(w, STEP_NUMERIC, a[0], a[2], 0, 0))->code = code;
    return 1;
  case TIDY_ARITHMETIC:
    zx_step_seen(w, zx_step_add(w, STEP_ARITHMETIC, a[0], a[2], a[1], a[3]));
    return 1;
  case TIDY_NUMERIC:
    zx_step_seen(w, zx_step_add(w, STEP_NUMERIC, a[0], a[1], 0, 0));
    return 1;
  case ZX_OP_TYPED_SELECT:
    REGISTERS(0, 4)
    zx_step_add(w, STEP_SELECT, a[0], a[1], a[2], a[3]);
    return 1;
  case ZX_OP_TYPED_CONVERT:
    if (n != 5 || a[0] >= f->registers || a[4] >= f->registers) {
      return 0;
    }
    /* Most numbers that become integers are small whole ones already. */
    if ((a[1] == 5 || a[1] == 6) && a[2] == ZX01_F64 && a[3] == ZX01_I32) {
      zx_step_seen(w, zx_step_add(w, STEP_WHOLE, a[0], a[1], 0, a[4]));
      return 1;
    }
    zx_step_seen(w, zx_step_add(w, STEP_CONVERT, a[0], a[1], a[2], a[4]))->words[0] =
        a[3];
    return 1;
  case ZX_OP_TYPED_UNBOX:
    if (n != 3 || a[0] >= f->registers || a[2] >= f->registers) {
      return 0;
    }
    zx_step_seen(w, zx_step_add(w, STEP_UNBOX, a[0], a[2], a[1], 0))->code = code;
    return 1;
  case ZX_OP_GET:
    REGISTERS(0, 3)
    zx_step_seen(w, zx_step_add(w, STEP_GET, a[0], a[1], a[2], 0));
    return 1;
  case ZX_OP_RETURN:
    REGISTERS(0, 1)
    zx_step_seen(w, zx_step_add(w, STEP_RETURN, a[0], 0, 0, 0));
    return 1;
  case ZX_OP_JUMP:
    if (n != 1 || a[0] >= f->length) {
      return 0;
    }
    /* A branch into the jump itself must skip the moves. The writer barrier
       excludes that case. Keep loop edges separate for trace accounting. */
    if (a[0] > pc) {
      ZxStep *last = zx_step_last(w);
      if (last && (last->op == STEP_MOVE || last->op == STEP_MOVE2)) {
        last->op = last->op == STEP_MOVE ? STEP_MOVE_JUMP : STEP_MOVE2_JUMP;
        last->words[0] = a[0];
        zx_step_seen(w, last);
        return 1;
      }
    }
    /* Targets stay instruction indices until every step has a position. */
    zx_step_seen(w,
                 zx_step_add(w, a[0] < pc ? STEP_REPEAT : STEP_JUMP, 0, a[0], pc, 0));
    return 1;
  case TIDY_LAST_BRANCH:
  case ZX_OP_BRANCH: {
    REGISTERS(0, 1)
    if (n != 2 || a[1] >= f->length) {
      return 0;
    }
    ZxStep *last = zx_step_last(w);
    if (last && last->a == a[0] && last->op == STEP_GLOBAL_GET) {
      last->op = STEP_TEST_GLOBAL;
      last->d = last->c;
      last->c = a[1];
      zx_step_seen(w, last);
    } else if (last && last->a == a[0] && last->op == STEP_SAME) {
      last->op = STEP_TEST_SAME;
      last->c = a[1];
      zx_step_seen(w, last);
    } else if (last && last->a == a[0] && last->op >= STEP_COMPARE_0 &&
               last->op <= STEP_COMPARE_9_K) {
      /* A fused literal in a separate slot may still have readers. */
      int literal = (last->op - STEP_COMPARE_0) & 1;
      int discard = code->op == TIDY_LAST_BRANCH && (!literal || last->d == last->a);
      /* The loaded bound and predicate have no subsequent readers. */
      if (discard && last->op == STEP_COMPARE_6 && last->c &&
          w->plan->count - w->barrier >= 2 && last[-1].op == STEP_LOAD_WORD &&
          last[-1].a == last->d) {
        ZxStep *load = last - 1;
        load->op = STEP_WORD_BOUND;
        load->a = last->b;
        load->c = a[1];
        load->words[0] = zx_step_seen(w, last)->line;
        w->plan->count--;
        return 1;
      }
      /* For a last-use literal comparison, c marks a dead input until
         the branch assigns its target. Keep both source lines so a failed
         read reports the load, even when the branch has a line of its own. */
      if (discard && last->c &&
          (last->op == STEP_COMPARE_0_K || last->op == STEP_COMPARE_1_K) &&
          w->plan->count - w->barrier >= 2 && last->number >= 0 &&
          last->number <= UINT32_MAX && (uint32_t)last->number == last->number) {
        ZxStep *load = last - 1;
        int word = load->op == STEP_LOAD_WORD && load->a == last->b;
        /* Signed and unsigned bytes compare identically to ASCII literals. */
        int byte = load->op == STEP_ADD_LOAD && load->omitted && load->c == last->b &&
                   (load->words[0] == ZX_LOAD_U8 ||
                    (load->words[0] == ZX_LOAD_S8 && last->number <= INT8_MAX));
        if (word || byte) {
          int equal = last->op == STEP_COMPARE_0_K;
          load->op = word ? (equal ? STEP_WORD_EQ : STEP_WORD_NE)
                          : (equal ? STEP_BYTE_EQ : STEP_BYTE_NE);
          load->a = (uint32_t)last->number;
          load->c = a[1];
          load->words[0] = zx_step_seen(w, last)->line;
          w->plan->count--;
          return 1;
        }
      }
      last->op += (discard ? STEP_IF_0 : STEP_TEST_0) - STEP_COMPARE_0;
      last->c = a[1];
      zx_step_seen(w, last);
    } else {
      zx_step_seen(w, zx_step_add(w, STEP_BRANCH, a[0], 0, a[1], 0));
    }
    return 1;
  }
  case ZX_OP_DIRECT:
    REGISTERS(0, 1)
    if (a[1] >= p->function_count || !zx_step_registers(f, a, 2, n)) {
      return 0;
    }
    zx_step_seen(w, zx_step_add(w, STEP_DIRECT, a[0], a[1], n - 2, 0))->code = code;
    return 1;
  case ZX_OP_CALL:
    REGISTERS(0, 2)
    if (!zx_step_registers(f, a, 2, n)) {
      return 0;
    }
    zx_step_seen(w, zx_step_add(w, STEP_CALL, a[0], a[1], n - 2, 0))->code = code;
    return 1;
  case ZX_OP_METHOD:
    REGISTERS(0, 2)
    if (n < 3 || !zx_step_registers(f, a, 3, n)) {
      return 0;
    }
    zx_step_seen(w, zx_step_add(w, STEP_METHOD, a[0], a[1], n - 3, 0))->code = code;
    return 1;
  case ZX_OP_I32:
    if (n != 5 || a[0] >= f->registers || !zx_step_registers(f, a, 3, 5)) {
      return 0;
    }
    if (a[1] == ZX01_NEG) {
      ZxStep *literal = zx_step_last(w);
      if (literal && literal->op == STEP_NUMBER && literal->a == a[3] &&
          literal->number >= 0 && literal->number <= UINT32_MAX) {
        uint32_t bits = (uint32_t)literal->number;
        if (a[0] != a[3]) {
          literal = zx_step_add(w, STEP_NUMBER, a[0], 0, 0, 0);
        }
        literal->number = 0u - bits;
        return 1;
      }
      zx_step_seen(w, zx_step_add(w, STEP_NEG, a[0], a[3], 0, 0));
      return 1;
    }
    if (a[1] == ZX01_COMPARE && a[2] < 10) {
      zx_step_scalar(w, STEP_COMPARE_0 + 2 * a[2], a[0], a[3], a[4], a[2] < 2);
      return 1;
    }
    if ((op = zx_i32_step(a[1]))) {
      zx_step_scalar(w, op, a[0], a[3], a[4],
                     a[1] == ZX01_ADD || a[1] == ZX01_MUL || a[1] == ZX01_BAND ||
                         a[1] == ZX01_BOR || a[1] == ZX01_XOR);
      return 1;
    }
    break;
  case ZX_OP_TYPED_CONST:
    if (n != 4 || a[0] >= f->registers) {
      return 0;
    }
    if (a[1] == ZX01_I64) {
      zx_step_add(w, STEP_I64_LITERAL, a[0], 0, 0, 0)->bits =
          (uint64_t)a[2] | (uint64_t)a[3] << 32;
      return 1;
    }
    break;
  case ZX_OP_TYPED:
    if (n != 5 || a[0] >= f->registers || !zx_step_registers(f, a, 3, 5)) {
      return 0;
    }
    if (a[1] == ZX01_I64) {
      /* Fold only within this straight run. A jump to the operation must
         read the actual register, even if a literal precedes its target. */
      ZxStep *last = zx_step_last(w);
      if (last && last->op == STEP_I64_LITERAL && last->a == a[4] && a[3] != a[4]) {
        last->op = STEP_I64_OP_K;
        last->a = a[0];
        last->b = a[3];
        last->c = a[2];
        last->d = a[4];
        zx_step_seen(w, last);
      } else {
        zx_step_seen(w, zx_step_add(w, STEP_I64_OP, a[0], a[3], a[2], a[4]));
      }
      return 1;
    }
    /* The register bounds above hold for the entire plan. Resolve the
       operation once, preserving operand order and binary32 rounding. */
    if (a[1] == ZX01_F32) {
      switch (a[2]) {
#define X(name, value)                                                                 \
  case ZX01_##name:                                                                    \
    zx_step_add(w, STEP_F32_##name, a[0], a[3], 0, a[4]);                              \
    return 1;
        ZX_FLOAT_STEPS(X)
#undef X
      }
    }
    if (a[1] == ZX01_F64 && (op = zx_f64_step(a[2]))) {
      zx_step_scalar(w, op, a[0], a[3], a[4], a[2] == ZX01_ADD || a[2] == ZX01_MUL);
      return 1;
    }
    break;
  case ZX_OP_TYPED_MEMORY:
    if (n != 5 || a[0] >= f->registers || !zx_step_registers(f, a, 2, 5)) {
      return 0;
    }
    /* The address-only operations have fixed result kinds. Resolve them
       once and keep all three inputs until the result is ready. */
    if (zx_memory_plain(a[1])) {
      ZxStep *step = zx_step_add(w, STEP_MEMORY, a[0], a[2], a[3], a[4]);
      uint32_t types[3];
      step->words[0] = a[1];
      zx01_memory_shape(a[1], types, &step->words[1]);
      zx_step_seen(w, step);
      return 1;
    }
    if (a[1] == ZX_MEMORY_ENTER || a[1] == ZX_MEMORY_LEAVE) {
      /* Keep the size write visible at the safepoint, but resolve a literal
         frame size once. The barrier excludes jumps directly to the enter. */
      ZxStep *last = zx_step_last(w);
      if (a[1] == ZX_MEMORY_ENTER && last && last->op == STEP_NUMBER &&
          last->a == a[2] && last->number >= 0 && last->number <= UINT32_MAX) {
        last->op = STEP_STACK_ENTER_K;
        last->b = last->a;
        last->a = a[0];
        last->c = (uint32_t)last->number;
        zx_step_seen(w, last);
        return 1;
      }
      op = a[1] == ZX_MEMORY_ENTER ? STEP_STACK_ENTER : STEP_STACK_LEAVE;
      zx_step_seen(w, zx_step_add(w, op, a[0], a[2], 0, 0));
      return 1;
    }
    break;
  case TIDY_LAST_LOAD:
  case ZX_OP_TYPED_LOAD: {
    if (n != 3 || a[0] >= f->registers || a[2] >= f->registers) {
      return 0;
    }
    op = a[1] == ZX_LOAD_F32                              ? STEP_LOAD_F32
         : a[1] == ZX_LOAD_U16                            ? STEP_LOAD_U16
         : a[1] == ZX_LOAD_S16                            ? STEP_LOAD_S16
         : a[1] == ZX_LOAD_U8                             ? STEP_LOAD_U8
         : a[1] == ZX_LOAD_I32 || a[1] == ZX_LOAD_POINTER ? STEP_LOAD_WORD
                                                          : STEP_LOAD;
    ZxStep *last = zx_step_last(w);
    if (last && last->op == STEP_I32_ADD && last->a == a[2]) {
      last->op = STEP_ADD_LOAD;
      last->omitted = code->op == TIDY_LAST_LOAD;
      last->c = a[0];
      last->words[0] = a[1];
      zx_step_seen(w, last);
      return 1;
    }
    if (op == STEP_LOAD_WORD) {
      if (last && last->op == STEP_SCALE_ADD && last->words[1] == a[2] &&
          a[0] <= UINT16_MAX) {
        last->op = STEP_SCALE_LOAD_WORD;
        if (last->omitted && code->op == TIDY_LAST_LOAD) {
          last->omitted = 2;
        }
        last->loaded = (uint16_t)a[0];
        zx_step_seen(w, last);
        return 1;
      }
      if (last && last->op == STEP_I32_ADD_K && last->a == a[2]) {
        /* A propagated constant uses the address slot itself. If both
           writes die at this load, keep only the base and word offset. */
        if (code->op == TIDY_LAST_LOAD && last->d == last->a && last->number >= 0 &&
            last->number <= UINT32_MAX && (uint32_t)last->number == last->number) {
          last->op = STEP_LOAD_WORD;
          last->a = a[0];
          last->d = (uint32_t)last->number;
          zx_step_seen(w, last);
          return 1;
        }
        last->op = STEP_LOAD_OFFSET_WORD;
        last->c = a[0];
        zx_step_seen(w, last);
        return 1;
      }
    }
    zx_step_seen(w, zx_step_add(w, op, a[0], a[2], a[1], 0));
    return 1;
  }
  case ZX_OP_TYPED_STORE:
    if (n != 3 || !zx_step_registers(f, a, 1, 3)) {
      return 0;
    }
    op = a[0] == ZX_STORE_I8        ? STEP_STORE_I8
         : a[0] == ZX_STORE_I32     ? STEP_STORE_WORD
         : a[0] == ZX_STORE_POINTER ? STEP_STORE_POINTER
                                    : STEP_STORE;
    if (op == STEP_STORE_WORD || op == STEP_STORE_POINTER) {
      ZxStep *last = zx_step_last(w);
      if (last && last->op == STEP_I32_ADD_K && last->a == a[1]) {
        last->op =
            op == STEP_STORE_WORD ? STEP_STORE_OFFSET_WORD : STEP_STORE_OFFSET_POINTER;
        last->c = a[2];
        zx_step_seen(w, last);
        return 1;
      }
    }
    zx_step_seen(w, zx_step_add(w, op, a[1], a[2], a[0], 0));
    return 1;
  }
  zx_step_seen(w, zx_step_add(w, STEP_ANY, 0, 0, 0, 0))->code = code;
#undef REGISTERS
  return 1;
}

#if !defined ZX_LIVE_CODE && !defined ZX_TRACE_LLVM
/* Follow the values of a straight-line counted loop. A range operation has
   one memory access per iteration and no live inputs except the counter,
   invariant base, and either a running sum or an invariant addend. */
enum { RANGE_BYTES = 1, RANGE_WORDS = 4, RANGE_FILL = 5, RANGE_LINEAR };

static void zx_plan_range(ZxSteps *plan, uint32_t first, uint32_t end) {
  enum {
    INPUTS = 64,
    DEAD,
    ADDRESS,
    BYTE,
    WORD,
    SUM,
    MASKED_SUM,
    NEXT_INDEX,
    FILL,
    MASKED_FILL
  };

  ZxStep *loop = plan->steps + first;
  const ZxStep *test = loop + 1;
  if (plan->registers > INPUTS || first + 2 >= end || loop->op != STEP_LOOP ||
      test->op != STEP_IF_6_K || test->advance != 1 || test->c != end + 1 ||
      !(test->number >= 1 && test->number <= UINT32_MAX) ||
      (uint32_t)test->number != test->number) {
    return;
  }
  unsigned value[INPUTS];
  for (unsigned i = 0; i < INPUTS; i++) {
    value[i] = i;
  }
  unsigned index = test->b, base = DEAD, operand = DEAD, mode = 0;
  uint32_t mask = UINT32_MAX;
  unsigned sum = SUM, fill = FILL;
  for (const ZxStep *s = test + 1; s < plan->steps + end; ++s) {
    switch (s->op) {
    case STEP_SCALE_ADD:
    case STEP_SCALE_LOAD_WORD:
      if (base != DEAD || value[s->b] != index || s->words[0] != 4) {
        return;
      }
      value[s->d] = value[s->a] = DEAD;
      base = value[s->c];
      if (base >= INPUTS || base == index) {
        return;
      }
      value[s->words[1]] = ADDRESS;
      if (s->op == STEP_SCALE_LOAD_WORD) {
        value[s->loaded] = WORD;
        mode = RANGE_WORDS;
      }
      break;
    case STEP_ADD_LOAD:
      if (base != DEAD || value[s->d] != index ||
          (s->words[0] != ZX_LOAD_S8 && s->words[0] != ZX_LOAD_U8)) {
        return;
      }
      base = value[s->b];
      if (base >= INPUTS || base == index) {
        return;
      }
      value[s->a] = DEAD;
      value[s->c] = s->words[0] == ZX_LOAD_S8 ? BYTE : WORD;
      mode = RANGE_BYTES;
      break;
    case STEP_I32_ADD: {
      unsigned a = value[s->b], b = value[s->d];
      if (a == WORD || a == index) {
        unsigned tmp = a;
        a = b;
        b = tmp;
      }
      if (operand != DEAD || a >= INPUTS || a == index || (b != WORD && b != index)) {
        return;
      }
      operand = a;
      value[s->a] = b == WORD ? SUM : FILL;
      break;
    }
    case STEP_I32_BAND_K: {
      unsigned in = value[s->b];
      if (in == BYTE && s->number == 255) {
        in = WORD;
      } else if ((in == SUM || in == FILL) && s->number >= 0 &&
                 s->number <= UINT32_MAX && (uint32_t)s->number == s->number &&
                 mode != RANGE_FILL) {
        if (sum == MASKED_SUM || fill == MASKED_FILL) {
          return;
        }
        mask = (uint32_t)s->number;
        if (in == SUM) {
          in = sum = MASKED_SUM;
        } else {
          in = fill = MASKED_FILL;
        }
      } else {
        return;
      }
      value[s->d] = DEAD;
      value[s->a] = in;
      break;
    }
    case STEP_STORE_WORD:
      if (mode || value[s->a] != ADDRESS || value[s->b] != fill) {
        return;
      }
      mode = RANGE_FILL;
      break;
    case STEP_I32_ADD_K:
      if (value[s->b] != index || s->number != 1) {
        return;
      }
      value[s->d] = DEAD;
      value[s->a] = NEXT_INDEX;
      break;
    case STEP_MOVE:
    case STEP_MOVE2:
      if (value[s->b] != sum && value[s->b] != NEXT_INDEX) {
        return;
      }
      value[s->a] = value[s->b];
      if (s->op == STEP_MOVE2) {
        if (value[s->d] != sum && value[s->d] != NEXT_INDEX) {
          return;
        }
        value[s->c] = value[s->d];
      }
      break;
    default:
      return;
    }
  }
  if (!mode || operand >= INPUTS || value[index] != NEXT_INDEX || value[base] != base ||
      value[operand] != (mode == RANGE_FILL ? operand : sum)) {
    return;
  }
  loop->a = mode;
  loop->c = base;
  loop->words[0] = operand;
  loop->words[1] = mask;

  /* Normally the interpreter runs the last trip to restore temporaries.
     Finish in the batch if every written register has a known final value. */
  ZxRangeExit out = {0};
  for (unsigned i = 0; i < plan->registers; i++) {
    unsigned v = value[i];
    if (v == i || i == index || i == operand) {
      continue;
    }
    if (mode == RANGE_FILL) {
      if (v == ADDRESS && !out.fill.address) {
        out.fill.address = i + 1;
      } else if (v == FILL && !out.fill.raw) {
        out.fill.raw = i + 1;
      } else if (v == MASKED_FILL && !out.fill.masked) {
        out.fill.masked = i + 1;
      } else {
        return;
      }
    } else if (v == NEXT_INDEX && !out.read.index) {
      out.read.index = i + 1;
    } else if (v == sum && !out.read.sum) {
      out.read.sum = i + 1;
    } else if (mode == RANGE_BYTES && (v == BYTE || v == WORD) && !out.read.byte) {
      out.read.byte = i + 1;
      out.read.signed_byte = v == BYTE;
    } else {
      return;
    }
  }
  loop->outputs = out;
  loop->complete = 1;
  /* The final failed test records its line after the back edge. */
  for (const ZxStep *s = test + 1; s <= plan->steps + end; s++) {
    if (s->line) {
      loop->line = s->line;
    }
  }
}

static inline int zx_run_range(const ZxStep *loop, ZxValue *regs, ZxMemory *m) {
  const ZxStep *test = loop + 1;
  uint32_t start = (uint32_t)regs[test->b].number;
  uint32_t stop = (uint32_t)test->number - !loop->complete;
  if (start >= stop) {
    return 0;
  }
  unsigned width = loop->a == RANGE_BYTES ? 1 : 4;
  uint32_t base = (uint32_t)regs[loop->c].number;
  if (base + (uint64_t)width * stop > m->size) {
    return 0;
  }
  uint32_t x = (uint32_t)regs[loop->words[0]].number, mask = loop->words[1];
  unsigned char *p = m->base + base;
#if defined(__SSE2__) && !defined(__ZIRAN__)
  /* Each half of SAD against zero sums eight unsigned bytes. Only low-bit
     masks allow reducing once after the additions. Never read past stop. */
  if (width == 1 && stop - start >= 8 && !(mask & (mask + 1u))) {
    __m128i sums = _mm_setzero_si128();
    for (; stop - start >= 16; start += 16) {
      __m128i bytes = _mm_loadu_si128((const __m128i *)(p + start));
      sums = _mm_add_epi64(sums, _mm_sad_epu8(bytes, _mm_setzero_si128()));
    }
    if (stop - start >= 8) {
      __m128i bytes = _mm_loadl_epi64((const __m128i *)(p + start));
      sums = _mm_add_epi64(sums, _mm_sad_epu8(bytes, _mm_setzero_si128()));
      start += 8;
    }
    sums = _mm_add_epi32(sums, _mm_srli_si128(sums, 8));
    x = (x + (uint32_t)_mm_cvtsi128_si32(sums)) & mask;
  }
#endif
#if defined(__GNUC__) && (defined(__SSE2__) || defined(__ARM_NEON))
  /* The span is checked above, but the guest base need not be aligned.
     Keep the last partial vector in the ordinary word loop. */
  typedef uint32_t Words __attribute__((vector_size(16)));
  if (width == 4 && stop - start >= 4) {
    if (loop->a == RANGE_FILL) {
      uint32_t first = x + start;
      Words values = {first, first + 1, first + 2, first + 3};
      for (; stop - start >= 4; start += 4) {
        Words block = values & mask;
        memcpy(p + 4 * start, &block, sizeof block);
        values += 4u;
      }
    } else if (!(mask & (mask + 1u))) {
      /* A low-bit mask is reduction modulo a power of two. Only then
         can we reorder additions and apply the mask once at the end. */
      Words sums = {0};
      for (; stop - start >= 4; start += 4) {
        Words block;
        memcpy(&block, p + 4 * start, sizeof block);
        sums += block;
      }
      x = (x + sums[0] + sums[1] + sums[2] + sums[3]) & mask;
    }
  }
#endif
  if (loop->a == RANGE_FILL) {
    for (uint32_t i = start; i < stop; ++i) {
      uint32_t word = (x + i) & mask;
      memcpy(p + 4 * i, &word, sizeof word);
    }
  } else {
    if (width == 1) {
      for (uint32_t i = start; i < stop; ++i) {
        x = (x + p[i]) & mask;
      }
    } else {
      for (uint32_t i = start; i < stop; ++i) {
        uint32_t word;
        memcpy(&word, p + 4 * i, sizeof word);
        x = (x + word) & mask;
      }
    }
    regs[loop->words[0]] = zx_number(x);
  }
  regs[test->b] = zx_number(stop);
  if (!loop->complete) {
    return 0;
  }
  ZxRangeExit out = loop->outputs;
  if (loop->a == RANGE_FILL) {
    if (out.fill.address) {
      regs[out.fill.address - 1] = zx_number(base + 4 * (stop - 1));
    }
    if (out.fill.raw) {
      regs[out.fill.raw - 1] = zx_number(x + stop - 1);
    }
    if (out.fill.masked) {
      regs[out.fill.masked - 1] = zx_number((x + stop - 1) & mask);
    }
  } else {
    if (out.read.index) {
      regs[out.read.index - 1] = zx_number(stop);
    }
    if (out.read.sum) {
      regs[out.read.sum - 1] = zx_number(x);
    }
    if (out.read.byte) {
      uint32_t byte = p[stop - 1];
      regs[out.read.byte - 1] =
          zx_number(out.read.signed_byte ? (uint32_t)(int8_t)byte : byte);
    }
  }
  return 1;
}

/* Shifts, constant masks and XOR are linear over the bits of a word.
   Evaluate the loop on basis vectors to build a byte lookup table. This
   handles any ordering and widths of those operations. A carried sum can
   consume the new state and the induction variable after the transform. */
static __attribute__((noinline)) void zx_run_linear(const ZxStep *test,
                                                    const ZxStep *end, ZxValue *regs) {
  enum { SLOTS = 32, DEAD, LINEAR, TOTAL, INDEXED, MASKED, INCREMENT };

  unsigned index = test->b, state = test[1].b;
  uint32_t start = (uint32_t)regs[index].number, stop = (uint32_t)test->number - 1;
  if (state == index || start >= stop || stop - start < 4096) {
    return;
  }
  unsigned tag[SLOTS];
  uint32_t basis[SLOTS][32], output[32];
  for (unsigned i = 0; i < SLOTS; ++i) {
    tag[i] = i;
    basis[state][i] = UINT32_C(1) << i;
  }
  tag[state] = LINEAR;
  unsigned sum = DEAD, result = TOTAL;
  uint32_t mask = UINT32_MAX, add_index = 0;
  for (const ZxStep *s = test + 1; s < end; ++s) {
    unsigned a = s->a, b = s->b, d = s->d;
    switch (s->op) {
    case STEP_I32_XOR:
      if (tag[b] != LINEAR || tag[d] != LINEAR) {
        return;
      }
      for (unsigned i = 0; i < 32; ++i) {
        basis[a][i] = basis[b][i] ^ basis[d][i];
      }
      tag[a] = LINEAR;
      break;
    case STEP_I32_BAND_K:
    case STEP_I32_SHL_K:
    case STEP_I32_LSHR_K: {
      uint32_t k = (uint32_t)s->number;
      if (tag[b] == LINEAR) {
        for (unsigned i = 0; i < 32; ++i) {
          uint32_t x = basis[b][i];
          basis[a][i] = s->op == STEP_I32_BAND_K  ? x & k
                        : s->op == STEP_I32_SHL_K ? x << (k & 31)
                                                  : x >> (k & 31);
        }
        tag[d] = DEAD;
        tag[a] = LINEAR;
      } else if (s->op == STEP_I32_BAND_K && tag[b] == result && result != MASKED) {
        mask = k;
        tag[d] = DEAD;
        tag[a] = result = MASKED;
      } else {
        return;
      }
      break;
    }
    case STEP_I32_ADD:
      if (tag[b] == LINEAR || tag[b] == index) {
        unsigned t = b;
        b = d;
        d = t;
      }
      if (sum == DEAD && tag[b] < SLOTS && tag[b] != index && tag[d] == LINEAR) {
        sum = tag[b];
        memcpy(output, basis[d], sizeof output);
        tag[a] = TOTAL;
      } else if (tag[b] == TOTAL && tag[d] == index && result == TOTAL) {
        add_index = UINT32_MAX;
        tag[a] = result = INDEXED;
      } else {
        return;
      }
      break;
    case STEP_I32_ADD_K:
      if (tag[b] != index || s->number != 1) {
        return;
      }
      tag[d] = DEAD;
      tag[a] = INCREMENT;
      break;
    case STEP_MOVE:
    case STEP_MOVE2:
    case STEP_MOVE3: {
      unsigned to[] = {a, s->c, s->words[0]}, from[] = {b, d, s->words[1]};
      for (unsigned j = 0; j <= (unsigned)(s->op - STEP_MOVE); ++j) {
        unsigned src = from[j], dst = to[j];
        if (tag[src] < LINEAR) {
          return;
        }
        tag[dst] = tag[src];
        if (tag[src] == LINEAR && dst != src) {
          memcpy(basis[dst], basis[src], sizeof output);
        }
      }
      break;
    }
    default:
      return;
    }
  }
  if (tag[index] != INCREMENT || tag[state] != LINEAR ||
      (sum != DEAD &&
       (tag[sum] != result || memcmp(output, basis[state], sizeof output)))) {
    return;
  }
  uint32_t x = (uint32_t)regs[state].number,
           total = sum == DEAD ? 0 : (uint32_t)regs[sum].number;
  uint32_t table[4][256], bits = x;
  for (unsigned i = 0; i < 32; ++i) {
    bits |= basis[state][i];
  }
  unsigned bytes = bits <= UINT16_MAX ? 2 : 4;
  for (unsigned j = 0; j < bytes; ++j) {
    table[j][0] = 0;
    for (unsigned k = 0; k < 8; ++k) {
      for (unsigned i = 0; i < (1u << k); ++i) {
        table[j][i + (1u << k)] = table[j][i] ^ basis[state][8 * j + k];
      }
    }
  }
  for (uint32_t i = start; i < stop; ++i) {
    uint32_t next = table[0][x & 255] ^ table[1][(x >> 8) & 255];
    if (bytes == 4) {
      next ^= table[2][(x >> 16) & 255] ^ table[3][x >> 24];
    }
    x = next;
    total = (total + x + (i & add_index)) & mask;
  }
  regs[state] = zx_number(x);
  regs[index] = zx_number(stop);
  if (sum != DEAD) {
    regs[sum] = zx_number(total);
  }
}

static int zx_step_plain(uint32_t op) {
  return op != STEP_ANY && op != STEP_GET && op != STEP_DIRECT && op != STEP_CALL &&
         op != STEP_METHOD && op != STEP_UNBOX &&
         !(op >= STEP_BUILTIN && op <= STEP_WHOLE);
}
#endif

static uint32_t zx_step_forward(const ZxSteps *plan, uint32_t i, uint32_t target) {
  if (target > i && target < plan->count) {
    const ZxStep *step = &plan->steps[target];
    if (step->op == STEP_JUMP && !step->line) {
      return step->a;
    }
  }
  return target;
}

/* Follow only the nonzero edge. The comparison writes both its literal
   and result, so neither may overwrite the value being returned. */
static int zx_step_guarded_global(const ZxSteps *plan) {
  if (plan->arity || plan->async || plan->own_arguments || plan->count < 3) {
    return 0;
  }
  const ZxStep *steps = plan->steps, *test = steps + 1;
  uint32_t value = steps->a;
  if (steps->op != STEP_GLOBAL_GET ||
      (test->op != STEP_TEST_0_K && test->op != STEP_IF_0_K) || test->number != 0 ||
      test->b != value || test->a == value || test->d == value || test->c <= 1 ||
      test->c >= plan->count) {
    return 0;
  }
  uint32_t i = test->c;
  if (steps[i].op == STEP_MOVE_JUMP && steps[i].b == value && steps[i].words[0] > i) {
    value = steps[i].a;
    i = steps[i].words[0];
  } else if (steps[i].op == STEP_MOVE && steps[i].b == value) {
    value = steps[i++].a;
  }
  if (i < plan->count && steps[i].op == STEP_JUMP && steps[i].a > i) {
    i = steps[i].a;
  }
  return i < plan->count && steps[i].op == STEP_RETURN && steps[i].a == value;
}

static int zx_recursive_words(const ZxSteps *plan) {
  if (!ZX_STEP_TIDY || plan->async || plan->own_arguments || plan->arity != 1 ||
      plan->arguments != 1 || plan->steps[0].code->op != ZX_OP_I32_ARGUMENT) {
    return 0;
  }
  unsigned calls = 0;
  for (uint32_t i = 1; i < plan->count; ++i) {
    const ZxStep *s = plan->steps + i;
    if (s->op == STEP_DIRECT && s->b == plan->function && s->c == 1) {
      calls++;
    } else if (s->op != STEP_RETURN && s->op != STEP_NUMBER && s->op != STEP_MOVE &&
               !(s->op >= STEP_I32_ADD && s->op < STEP_F64_ADD)) {
      return 0;
    }
  }
  return calls != 0;
}

static __attribute__((noinline)) ZxSteps *zx_steps_build(ZxRuntime *r, uint32_t index,
                                                         ZxInstruction **tidied) {
  const ZxProgram *p = &r->program;
  const ZxFunction *f = &p->functions[index];
  if (!f->code || !f->length || f->length > UINT32_MAX / 4 ||
      (f->native && f->native != zx_interpret)) {
    return NULL;
  }
  /* Each instruction becomes at most one step. A loop entry and a line that
     falls into a shared block add at most one each. */
  size_t limit = (size_t)f->length * 3;
  if (limit > (SIZE_MAX - sizeof(ZxSteps)) / sizeof(ZxStep)) {
    return NULL;
  }
  ZxSteps *plan = malloc(sizeof *plan + limit * sizeof *plan->steps);
  /* One word per instruction: first a mark for each branch target, then the
     position of its step. */
  uint32_t *at = calloc(f->length, sizeof *at);
  if (!plan || !at) {
    free(plan);
    free(at);
    return NULL;
  }

  enum { TARGET = 1, REPEATED = 2 };

  *tidied = ZX_STEP_TIDY ? zx_steps_tidy(f) : NULL;
  *plan = (ZxSteps){.code = *tidied ? *tidied : f->code,
                    .function = index,
                    .arity = f->arity,
                    .registers = f->registers,
                    .locals = f->locals,
                    .untyped = zx_untyped_signature(f),
                    .async = f->result == ZX_RESULT_ASYNC};
  int valid = f->locals >= f->arity;
  for (uint32_t pc = 0; pc < f->length; pc++) {
    const ZxInstruction *code = &f->code[pc];
    if (code->op == ZX_OP_JUMP || code->op == ZX_OP_BRANCH) {
      uint32_t target = code->args[code->op == ZX_OP_BRANCH];
      if (target >= f->length) {
        valid = 0;
        break;
      }
      at[target] |= TARGET | (code->op == ZX_OP_JUMP && target < pc ? REPEATED : 0);
    } else if (code->op == ZX_OP_LOCAL_GET || code->op == ZX_OP_CELL_LOCAL) {
      plan->own_arguments |= code->args[1] < f->arity;
    } else if (code->op == ZX_OP_LOCAL_SET || code->op == ZX_OP_LOCAL_NEW) {
      plan->own_arguments |= code->args[0] < f->arity;
    }
  }
  ZxStepWriter w = {.plan = plan};
  for (uint32_t pc = 0; valid && pc < f->length; pc++) {
    uint32_t mark = at[pc];
    if (mark) {
      if (w.line) {
        zx_step_seen(&w, zx_step_add(&w, STEP_LINE, 0, 0, 0, 0));
      }
      w.known = 0;
      at[pc] = w.barrier = plan->count;
      if (mark & REPEATED) {
        zx_step_add(&w, STEP_LOOP, 0, pc, 0, ZX_STEP_COLD);
        w.barrier = plan->count;
      }
    }
    valid = zx_step_write(&w, p, f, pc);
  }
  /* The ordinary loop reports a body that runs off its end. */
  uint32_t end = plan->count ? plan->steps[plan->count - 1].op : STEP_ANY;
  /* A shared trap block can follow all normal returns. Keep THROW on
     the ordinary instruction path, including the frontend hook. */
  int throws = end == STEP_ANY && plan->count &&
               plan->steps[plan->count - 1].code->op == ZX_OP_THROW;
  valid = valid && (end == STEP_RETURN || end == STEP_JUMP || end == STEP_REPEAT ||
                    throws);
  /* Resolve forward jumps from the end so even a chain takes one pass.
     Keep jumps with source events and all loop entry and repeat steps. */
  for (uint32_t i = plan->count; valid && i-- > 0;) {
    ZxStep *s = &plan->steps[i];
    if (s->op == STEP_JUMP || s->op == STEP_REPEAT) {
      s->a = zx_step_forward(plan, i, at[s->b]);
    } else if (s->op == STEP_MOVE_JUMP || s->op == STEP_MOVE2_JUMP) {
      s->words[0] = zx_step_forward(plan, i, at[s->words[0]]);
    } else if (s->op == STEP_BRANCH || s->op == STEP_TEST_GLOBAL ||
               s->op == STEP_TEST_SAME || s->op == STEP_WORD_EQ ||
               s->op == STEP_WORD_NE || s->op == STEP_WORD_BOUND ||
               s->op == STEP_BYTE_EQ || s->op == STEP_BYTE_NE ||
               (s->op >= STEP_TEST_0 && s->op <= STEP_IF_9_K)) {
      s->c = zx_step_forward(plan, i, at[s->c]);
      uint32_t next = zx_step_forward(plan, i, i + 1);
      s->advance = next > i && next - i <= UINT16_MAX ? (uint16_t)(next - i) : 1;
    }
  }
  free(at);
  if (!valid) {
    free(plan);
    return NULL;
  }
#ifdef ZX_LIVE_CODE
  /* The host takes over at the end of a turn. */
  for (uint32_t i = 0; i < plan->count; i++) {
    if (plan->steps[i].op == STEP_REPEAT) {
      plan->steps[i].op = STEP_TURN;
      plan->steps[i].a++;
    }
  }
#elif !defined ZX_TRACE_LLVM
  /* A trace interprets typed words no faster than their own steps do. */
  for (uint32_t i = 0; i < plan->count; i++) {
    ZxStep *s = &plan->steps[i];
    uint32_t j = s->op == STEP_REPEAT ? s->a : i, words = 0;
    while (j < i && zx_step_plain(plan->steps[j].op)) {
      words |= plan->steps[j].op >= STEP_LOAD_U8 && plan->steps[j].op < STEP_F64_ADD;
      j++;
    }
    if (s->op == STEP_REPEAT && j == i && words) {
      zx_plan_range(plan, s->a, i);
      ZxStep *loop = plan->steps + s->a, *test = loop + 1;
      if (!loop->a && plan->registers <= 32 && i > s->a + 2 && loop->op == STEP_LOOP &&
          test->op == STEP_IF_6_K && test->advance == 1 && test->c == i + 1 &&
          test->number >= 4096 && test->number <= UINT32_MAX &&
          (uint32_t)test->number == test->number &&
          (test[1].op == STEP_I32_SHL_K || test[1].op == STEP_I32_LSHR_K ||
           test[1].op == STEP_I32_BAND_K)) {
        loop->a = RANGE_LINEAR;
      }
      s->op = STEP_JUMP;
      s->a++;
    }
  }
#endif
  /* The verifier matched each direct argument with its parameter, so those
     calls can write the leading registers without converting them again. */
  plan->ordered_arguments = 1;
  while (plan->arguments < f->arity && plan->arguments < plan->count) {
    const ZxStep *s = &plan->steps[plan->arguments];
    if (s->op != STEP_ANY || s->line ||
        (s->code->op != ZX_OP_ARGUMENT && s->code->op != ZX_OP_I32_ARGUMENT &&
         s->code->op != ZX_OP_TYPED_ARGUMENT) ||
        s->code->args[1] != plan->arguments || s->code->args[0] >= f->registers) {
      break;
    }
    if (plan->plain == plan->arguments && s->code->op == ZX_OP_ARGUMENT) {
      plan->plain++;
    }
    if (s->code->args[0] != plan->arguments) {
      plan->ordered_arguments = 0;
    }
    plan->arguments++;
  }
  plan->ordered_arguments &= plan->arguments == f->arity;
  plan->guarded_global = zx_step_guarded_global(plan);
#ifdef ZX_THREADED
  /* Bind only the final opcodes, after jump resolution and loop rewriting. */
  zx_run_steps(NULL, NULL, NULL, plan, NULL, NULL, 0);
#endif
  size_t bytes = sizeof *plan + plan->count * sizeof *plan->steps;
  size_t extra = sizeof(ZxWordCall) * ZX_WORD_CALLS;
  if (zx_recursive_words(plan) && bytes <= SIZE_MAX - extra) {
    ZxSteps *cached = realloc(plan, bytes + extra);
    if (cached) {
      cached->memo = (ZxWordCall *)((char *)cached + bytes);
      memset(cached->memo, 0, extra);
      return cached;
    }
    return plan;
  }
  ZxSteps *fit = realloc(plan, bytes);
  return fit ? fit : plan;
}

void (*zx_steps_busy)(ZxRuntime *);

static inline int zx_steps_ripe(ZxSteps *plan) {
  return __builtin_expect(!(++plan->turns % ZX_STEP_LOOK), 0);
}

static inline void zx_steps_turn(ZxRuntime *r, ZxSteps *plan) {
  if (zx_steps_ripe(plan)) {
#ifdef ZX_LIVE_CODE
    if (ZX_EXISTS(ZX_PART_LIVE)) {
      zx_live_busy(r, plan->function);
    }
#else
    if (zx_steps_busy) {
      zx_steps_busy(r);
    }
#endif
  }
}

void zx_steps_replace(ZxRuntime *r, uint32_t function,
                      ZxValue (*compiled)(ZxRuntime *, ZxValue, const ZxValue *,
                                          size_t)) {
  /* Cached native bodies can cover more functions than this run calls.
     Frame entry reads the checked body on demand, just as for full AOT. */
  r->program.functions[function].native = compiled;
  if (r->steps && function < r->steps->count) {
    ZxStepSite *site = &r->steps->sites[function];
    if (site->steps) {
      site->replaced = site->steps;
    }
    if (site->words) {
      site->replaced_words = site->words;
    }
    site->steps = NULL;
    site->words = NULL;
    site->entries = ZX_STEP_COLD;
  }
}

/* Functions without dynamic values also have a form that keeps none of their tags.
   Traces, coroutine tasks and a host that translates live need the tagged one. */
#if defined(ZX_THREADED) && defined(ZX_MEMORY_GUARDED) && !defined(ZX_RESUMABLE) &&    \
    !defined(ZX_LIVE_CODE)
#define ZX_UNTAGGED
static void zx_step_any(ZxRuntime *, ZxFrame *, const ZxInstruction *,
                        const ZxInstruction *, const ZxValue *, size_t);
static inline int zx_step_condition(const ZxValue *);
#include "words.h"

/* Keep batches, memoized recursion and calls within the same interpreter. */
static int zx_keep_steps(const ZxRuntime *r, const ZxSteps *plan) {
  /* A word loop would leave its execution engine on every call to a tagged
     function. Keep such loops together with the callee's existing steps. */
  uint32_t top = plan->count;
  for (uint32_t i = plan->count; i-- > 0;) {
    const ZxStep *s = plan->steps + i;
    if (s->op == STEP_REPEAT && s->a < top) {
      top = s->a;
    }
    if (i >= top && s->op == STEP_DIRECT && s->b != plan->function &&
        s->b < r->steps->count && r->steps->sites[s->b].steps) {
      return 1;
    }
    if (s->op == STEP_LOOP && s->a) {
      return 1;
    }
  }
  return plan->memo != NULL;
}

/* Whether the steps can be one of those. The others need no steps before their words.
 */
static int zx_steps_may_batch(const ZxFunction *f, uint32_t index) {
  for (uint32_t pc = 0; pc < f->length; pc++) {
    const ZxInstruction *code = &f->code[pc];
    if ((code->op == ZX_OP_JUMP && code->args[0] < pc) ||
        (code->op == ZX_OP_DIRECT && code->args[1] == index)) {
      return 1;
    }
  }
  return 0;
}
#endif

static int zx_words_expected(ZxRuntime *r, uint32_t index) {
#ifdef ZX_KEPT_CODE
  if (r->steps && index < r->steps->count) {
    const ZxStepSite *site = &r->steps->sites[index];
    return !site->steps && !site->words && site->entries != ZX_STEP_COLD &&
           r->program.functions[index].decoded == ZX_DECODED_TYPES && x86_room(r)->base;
  }
#endif
  (void)r;
  (void)index;
  return 0;
}

double zx_steps_work(const ZxRuntime *r, uint32_t function) {
  if (!r->steps || function >= r->steps->count) {
    return 0;
  }
  const ZxStepSite *site = &r->steps->sites[function];
#ifdef ZX_UNTAGGED
  if (site->words) {
    return (double)site->words->turns * site->words->count;
  }
#endif
  return site->steps ? (double)site->steps->turns * site->steps->count : 0;
}

int zx_steps_entered(const ZxRuntime *r, uint32_t function) {
  if (!r->steps || function >= r->steps->count) {
    return 0;
  }
  const ZxStepSite *site = &r->steps->sites[function];
  return site->entries || site->steps || site->words;
}

static int zx_steps_table(ZxRuntime *r) {
  if (!r->steps) {
    uint32_t count = r->program.function_count;
    r->steps = calloc(1, sizeof *r->steps + count * sizeof *r->steps->sites);
    if (!r->steps) {
      return 0;
    }
    r->steps->count = count;
  }
  return 1;
}

/* Counts entries and returns the repeated form once the function has earned it. Kept
   code costs nothing to make, so it comes at the first entry. */
static ZxSteps *zx_steps_earned(ZxRuntime *r, uint32_t index, uint32_t entries) {
  if (!zx_steps_table(r) || index >= r->steps->count) {
    return NULL;
  }
  ZxStepSite *site = &r->steps->sites[index];
  if (site->steps || site->words || site->entries == ZX_STEP_COLD) {
    return site->steps;
  }
#ifdef ZX_KEPT_CODE
  if (r->steps->kept && !site->entries && (site->words = word_adopt(r, index))) {
    return NULL;
  }
#endif
#ifdef ZX_UNTAGGED
  /* A short function called once per trip should have a plan by the time
     its caller chooses a loop representation. */
  if (entries == 1 && site->entries && r->program.functions[index].length <= 32) {
    entries = ZX_STEP_EDGE + 1;
  }
#endif
  site->entries += entries;
  if (site->entries < ZX_STEP_ENTRIES) {
    return NULL;
  }
#ifdef ZX_UNTAGGED
  const ZxFunction *f = &r->program.functions[index];
  int direct = f->code && !zx_steps_may_batch(f, index);
  if (direct && (site->words = zx_words_build(r, index))) {
    return NULL;
  }
#endif
  site->steps = zx_steps_build(r, index, &site->tidied);
  if (!site->steps) {
    free(site->tidied);
    site->tidied = NULL;
    site->entries = ZX_STEP_COLD;
  }
#ifdef ZX_UNTAGGED
  if (!direct && !(site->steps && zx_keep_steps(r, site->steps))) {
    site->words = zx_words_build(r, index);
    if (site->words) {
      free(site->steps);
      free(site->tidied);
      site->steps = NULL;
      site->tidied = NULL;
    }
  }
#endif
  return site->steps;
}

#ifdef ZX_KEPT_CODE
int zx_kept_call(ZxRuntime *r, ZxValue closure, const ZxValue *args, size_t argc,
                 ZxValue *result) {
  uint32_t index = closure.heap->function;
  if (index >= r->steps->count) {
    return 0;
  }
  ZxStepSite *site = &r->steps->sites[index];
  if (!site->words && !site->entries) {
    site->words = word_adopt(r, index);
  }
  return site->words && zx_words_call(r, site->words, closure, args, argc, result);
}

void zx_code_keep(ZxRuntime *r, const void *bytes, size_t size) {
  const WordKept *kept = bytes;
  if (!zx_steps_table(r) || !x86_room(r)) {
    return;
  }
  r->steps->keeps = 1;
  size_t head = word_kept_head(r->steps->count);
  if (kept && size >= head && kept->size == size &&
      !memcmp(kept->magic, word_kept_magic, sizeof kept->magic) &&
      kept->functions == r->steps->count && kept->busy == (zx_steps_busy != NULL) &&
      kept->check == word_check(&kept->check, head - offsetof(WordKept, check))) {
    r->steps->kept = kept;
    r->steps->restore_body = word_restore_body;
  }
}

void *zx_code_kept(ZxRuntime *r, uint32_t least, size_t *size) {
  if (!r->steps || !r->steps->keeps) {
    return NULL;
  }
  const WordKept *old = r->steps->kept;
  X86Room *room = r->steps->code;
  uint32_t count = r->steps->count, records = old ? old->records : 0;
  /* What ran a few times this time does so again, and then needs no decoding. */
  uint32_t news = 0;
  for (uint32_t i = 0; i < count; i++) {
    news += r->steps->sites[i].entries && !(old && old->at[i]);
  }
  if (news < least || news < records / 32) {
    return NULL;
  }
  for (uint32_t i = 0; i < count; i++) {
    if (r->steps->sites[i].entries && !(old && old->at[i])) {
      zx_steps_earned(r, i, ZX_STEP_ENTRIES);
    }
  }
  uint32_t *fresh = calloc(count, sizeof *fresh);
  if (!fresh) {
    return NULL;
  }
  size_t head = word_kept_head(count), bytes = head;
  for (uint32_t i = 0; i < room->fresh_count; i++) {
    const X86Fresh *code = &room->fresh[i];
    const ZxWords *plan = r->steps->sites[code->function].words;
    if (plan && plan->entry == code->code && !word_record(old, code->function)) {
      fresh[code->function] = i + 1;
      bytes += word_record_bytes(plan, code);
      records++;
    }
  }
  for (uint32_t i = 0; old && i < count; i++) {
    const WordRecord *record = word_record(old, i);
    bytes += record ? record->bytes : 0;
  }
  /* Machine code gets priority within the existing cache size limit. */
  for (uint32_t i = 0; i < count && bytes < X86_ROOM; i++) {
    if (!fresh[i] && r->steps->sites[i].entries && !(old && old->at[i])) {
      size_t length = word_body_bytes(&r->program.functions[i]);
      if (length && length <= X86_ROOM - bytes) {
        fresh[i] = UINT32_MAX;
        bytes += length;
        records++;
      }
    }
  }
  WordKept *kept =
      bytes / 8 <= UINT32_MAX && bytes <= X86_ROOM ? calloc(1, bytes) : NULL;
  if (kept) {
    memcpy(kept->magic, word_kept_magic, sizeof kept->magic);
    kept->functions = count;
    kept->records = records;
    kept->busy = zx_steps_busy != NULL;
    size_t at = head;
    for (uint32_t i = 0; i < count; i++) {
      const WordRecord *record = word_record(old, i);
      if (!record && !fresh[i]) {
        kept->at[i] =
            r->steps->sites[i].entries || (old && old->at[i]) ? WORD_REFUSED : 0;
        continue;
      }
      char *to = (char *)kept + at;
      kept->at[i] = (uint32_t)(at / 8);
      if (record) {
        memcpy(to, record, record->bytes);
        at += record->bytes;
      } else if (fresh[i] == UINT32_MAX) {
        const ZxFunction *f = &r->program.functions[i];
        size_t length = word_body_bytes(f);
        word_keep_body(to, i, f, length);
        at += length;
      } else {
        const ZxWords *plan = r->steps->sites[i].words;
        size_t length = word_record_bytes(plan, &room->fresh[fresh[i] - 1]);
        word_keep(to, plan, &room->fresh[fresh[i] - 1], length);
        at += length;
      }
    }
    kept->size = *size = bytes;
    kept->check = word_check(&kept->check, head - offsetof(WordKept, check));
  }
  free(fresh);
  return kept;
}
#else
int zx_kept_call(ZxRuntime *r, ZxValue closure, const ZxValue *args, size_t argc,
                 ZxValue *result) {
  (void)r;
  (void)closure;
  (void)args;
  (void)argc;
  (void)result;
  return 0;
}

void zx_code_keep(ZxRuntime *r, const void *bytes, size_t size) {
  (void)r;
  (void)bytes;
  (void)size;
}

void *zx_code_kept(ZxRuntime *r, uint32_t least, size_t *size) {
  (void)r;
  (void)least;
  (void)size;
  return NULL;
}
#endif

/* Keep the jump tables in read-only storage without one dynamic relocation
   per handler. A zero displacement (including any reserved opcode) selects
   the error path. Leave the indirect branch visible to Clang for Thumb and
   AArch64 branch target protection. */
#if (defined(__ANDROID__) && defined(__ARM_NEON)) || defined(ZX_THREADED)
#define ZX_RELATIVE_DISPATCH

static inline intptr_t zx_dispatch_offset(const int32_t *table, unsigned op) {
  intptr_t offset;
#if defined(__x86_64__)
  /* Fold the scaled index and sign extension into a single memory operand.
     Keep the branch in C so the compiler sees all targets under CET. */
  __asm__("movslq %1, %0" : "=r"(offset) : "m"(table[op]));
#elif defined(__aarch64__)
  __asm__("ldrsw %0, [%1, %w2, uxtw #2]"
          : "=r"(offset)
          : "r"(table), "r"(op), "m"(table[op]));
#else
  __asm__("ldr %0, [%1, %2, lsl #2]"
          : "=r"(offset)
          : "r"(table), "r"(op), "m"(table[op]));
#endif
  return offset;
}

#define ZX_DISPATCH(opcode)                                                            \
  do {                                                                                 \
    unsigned id = (opcode);                                                            \
    if (id >= sizeof offsets / sizeof offsets[0])                                      \
      goto bad_opcode;                                                                 \
    goto *((char *) && bad_opcode + zx_dispatch_offset(offsets, id));                  \
  bad_opcode:                                                                          \
    zx_error("unknown instruction");                                                   \
  } while (0)
#define ZX_HANDLER(name, number) op_##name:
#define ZX_END_HANDLER goto handled
#else
#define ZX_HANDLER(name, number) case number:
#define ZX_END_HANDLER break
#endif

/* The instructions without a step of their own, with the ordinary checks. */
static __attribute__((noinline)) void zx_step_any(ZxRuntime *r, ZxFrame *active,
                                                  const ZxInstruction *instruction,
                                                  const ZxInstruction *code,
                                                  const ZxValue *args, size_t argc) {
#define frame (*active)
  const ZxValue closure = frame.closure;
  const uint32_t *a = instruction->args;
  size_t count = instruction->count;
  uint32_t pc = (uint32_t)(instruction - code);
#define ZX_STRAIGHT_OPS
#ifdef ZX_RELATIVE_DISPATCH
  static const int32_t offsets[] = {
#define ZX_INSTRUCTION(name, number, ...) [number] = &&op_handler_##name - &&bad_opcode,
#include "instructions.def"
#undef ZX_INSTRUCTION
  };
  ZX_DISPATCH(instruction->op);
#else
  switch (instruction->op) {
#endif
#define ZX_INSTRUCTION(name, number, operands, ...)                                    \
  ZX_HANDLER(handler_##name, number)                                                   \
  ZX_ONLY_OPERATION(number);                                                           \
  __VA_ARGS__ ZX_END_HANDLER;
#include "instructions.def"
#undef ZX_INSTRUCTION
#ifdef ZX_RELATIVE_DISPATCH
handled:;
#else
  default:
    zx_error("unknown instruction");
  }
#endif
#undef ZX_STRAIGHT_OPS
#undef frame
}

/* A value of the wrong type. The report reads the original instructions, so the
   registers those name get their values first. */
static __attribute__((noinline)) void zx_step_unboxed(ZxRuntime *r, ZxFrame *frame,
                                                      const ZxInstruction *instruction,
                                                      const ZxSteps *plan) {
  const ZxInstruction *original = r->program.functions[plan->function].code;
  uint32_t pc = (uint32_t)(instruction - plan->code);
  ZxValue value = frame->registers[instruction->args[2]];
  for (uint32_t j = pc; j-- > 0 && pc - j <= 8;) {
    const ZxInstruction *read = &plan->code[j];
    if (original[j].op != ZX_OP_GET || original[j].args[0] != original[pc].args[2]) {
      continue;
    }
    frame->registers[original[j].args[2]] = read->op == TIDY_ELEMENT
                                                ? zx_number(read->args[2])
                                                : frame->registers[read->args[2]];
    break;
  }
  frame->registers[original[pc].args[2]] = value;
  zx_step_any(r, frame, original + pc, original, NULL, 0);
}

/* The runtime roots its direct closures until disposal. Keep the closure
   itself here because growing the function table can move its item slots.
   A plan earned by an indirect call may have no direct closure yet. */
static inline ZxValue zx_step_closure(ZxRuntime *r, ZxSteps *plan) {
  if (!plan->direct) {
    plan->direct = zx_direct_closure(r, plan->function).heap;
  }
  return (ZxValue){ZX_FUNCTION, .heap = plan->direct};
}

/* Starts a call inside the loop. NULL sends it through the ordinary entry,
   which grows the stack or reports the failure. */
static inline ZxStepFrame *zx_step_enter(ZxRuntime *r, const ZxSteps *plan,
                                         ZxValue closure, size_t extra,
                                         uint32_t initialized) {
  ZxStackChunk *caller = r->stack, *stack = caller;
  size_t used = stack->used, start = used;
  size_t slots = (size_t)plan->registers + plan->locals;
  size_t need = ZX_STEP_FRAME + slots + extra;
  if (need > stack->capacity - used) {
    stack = stack->next;
    start = 0;
    if (!stack || need > stack->capacity) {
      return NULL;
    }
  }
  if (r->depth >= ZX_CALL_DEPTH) {
    return NULL;
  }
  r->depth++;
  zx_raise_runtime(r);
  ZxStepFrame *next = (ZxStepFrame *)(void *)(stack->values + start);
  ZxValue *values = stack->values + start + ZX_STEP_FRAME;
  ZxFrame *frame = &next->frame;
  frame->parent = r->frame;
  frame->closure = closure;
  frame->registers = values;
  frame->locals = values + plan->registers;
  frame->nregisters = plan->registers;
  frame->nlocals = plan->locals;
  frame->line = 0;
  frame->stack = caller;
  frame->stack_used = used;
  frame->native = 0;
  zx_debug_enter(r, frame, &r->program.functions[plan->function]);
  stack->used = start + need;
  r->stack = stack;
  r->frame = frame;
#ifdef ZX_RESUMABLE
  zx_frame_begin(r, frame, NULL, 0);
  frame->entered = ZX_ENTERED_STEP;
#endif
  if (!plan->arity) {
    zx_clear_values(values, slots);
  } else {
    zx_clear_values(values + initialized, plan->registers - initialized);
    zx_clear_values(frame->locals + plan->arity, plan->locals - plan->arity);
  }
  return next;
}

/* Keeps what CALLER goes on with after the call at step S. */
static inline void zx_step_keep(ZxStepFrame *next, ZxFrame *caller, ZxSteps *plan,
                                ZxStep *s, const ZxValue *args, size_t argc) {
#ifdef ZX_RESUMABLE
  (void)next;
  (void)plan;
  (void)args;
  (void)argc;
  caller->at = s;
#else
  (void)caller;
  next->plan = plan;
  next->call = s;
  next->args = args;
  next->argc = argc;
#endif
}

/* Notes what FRAME runs from here on. */
static inline void zx_step_begin(ZxFrame *frame, ZxSteps *plan, const ZxValue *args,
                                 size_t argc) {
#ifdef ZX_RESUMABLE
  frame->plan = plan;
  frame->args = args;
  frame->argc = argc;
#else
  (void)frame;
  (void)plan;
  (void)args;
  (void)argc;
#endif
}

static inline void zx_step_copy(ZxValue *to, const ZxValue *from) {
  int type = from->type;
  uint64_t word = from->word;
  to->type = type;
  to->word = word;
}

/* Arithmetic updates the tag and payload separately. On x86 a wide read
   spanning those stores can stall. Read each field at its written width,
   including when a move consumes the preceding move's destination. */
static inline void zx_transfer_register(ZxValue *to, const ZxValue *from) {
#if defined(__x86_64__) && defined(ZX_RELATIVE_DISPATCH)
  uint64_t word;
  uint32_t type;
  __asm__("movl %2, %k0\n\tmovq %3, %1"
          : "=&r"(type), "=r"(word)
          : "m"(from->type), "m"(from->word));
  to->type = type;
  to->word = word;
#else
  *to = *from;
#endif
}

#if defined(__ANDROID__) && defined(__ARM_NEON)
/* Fused moves are ordered. A later source may be the previous destination.
   Copy the entire register, including its inactive padding, without touching
   the floating-point representation of the payload. */
static inline void zx_move_register(ZxValue *to, const ZxValue *from) {
  _Static_assert(sizeof(ZxValue) == 16, "NEON move requires a 128-bit register");
#ifdef __aarch64__
  __asm__("ldr q0, %1\n\tstr q0, %0" : "=m"(*to) : "m"(*from) : "v0");
#else
  __asm__("vld1.8 {d0,d1}, %1\n\tvst1.8 {d0,d1}, %0"
          : "=Q"(*to)
          : "Q"(*from)
          : "d0", "d1");
#endif
}

/* Keep addition and subtraction in the frame's exact double representation.
   Other word operations require integers. Mask shift counts on ARMv7. */
#ifdef __aarch64__
#define WORD_REGS " %w0, %w1, %w2"
#else
#define WORD_REGS " %0, %1, %2"
#endif
#define WORD(name, mnemonic, mask)                                                     \
  static inline double zx_arm_##name(double x, double y) {                             \
    uint32_t result;                                                                   \
    __asm__(mnemonic WORD_REGS                                                         \
            : "=r"(result)                                                             \
            : "r"((uint32_t)x), "r"((uint32_t)y & mask));                              \
    return result;                                                                     \
  }
WORD(MUL, "mul", UINT32_MAX)
WORD(BAND, "and", UINT32_MAX)
WORD(BOR, "orr", UINT32_MAX)
WORD(XOR, "eor", UINT32_MAX)
WORD(SHL, "lsl", 31)
WORD(LSHR, "lsr", 31)
WORD(ASHR, "asr", 31)
#undef WORD
#undef WORD_REGS

static inline ZxStep *zx_arm_word_steps(ZxStep *s, ZxValue *regs) {
#define zx_arm_ADD zx_word_add
#define zx_arm_SUB zx_word_sub
  for (;;) {
    double x, y;
    switch (s->op) {
#define X(name, expr)                                                                  \
  case STEP_I32_##name:                                                                \
    x = regs[s->b].number;                                                             \
    y = regs[s->d].number;                                                             \
    regs[s->a] = (ZxValue){ZX_NUMBER, .number = zx_arm_##name(x, y)};                  \
    break;                                                                             \
  case STEP_I32_##name##_K:                                                            \
    x = regs[s->b].number;                                                             \
    y = s->number;                                                                     \
    regs[s->d] = (ZxValue){ZX_NUMBER, .number = y};                                    \
    regs[s->a] = (ZxValue){ZX_NUMBER, .number = zx_arm_##name(x, y)};                  \
    break;
      ZX_I32_STEPS(X)
#undef X
    default:
      return s;
    }
    ++s;
  }
#undef zx_arm_ADD
#undef zx_arm_SUB
}

/* Only arithmetic steps can stay in this loop. Return to the shared dispatcher
   before a branch, source event, call or safepoint. The low opcode bit means
   the right operand was folded and its register must still be written. */
static inline ZxStep *zx_arm_float_steps(ZxStep *s, ZxValue *regs) {
  _Static_assert(STEP_F64_SUB == STEP_F64_ADD + 2 && STEP_F64_MUL == STEP_F64_ADD + 4 &&
                     STEP_F64_DIV == STEP_F64_ADD + 6 &&
                     STEP_F64_DIV_K == STEP_F64_ADD + 7,
                 "expected paired floating point steps");
  for (unsigned op = s->op - STEP_F64_ADD; op < 8; op = (++s)->op - STEP_F64_ADD) {
    double x = regs[s->b].number, y, result;
    if (op & 1) {
      y = s->number;
      regs[s->d].number = y;
      regs[s->d].type = ZX_NUMBER;
    } else {
      y = regs[s->d].number;
    }
    /* Use scalar FP even on ARMv7: NEON single precision would lose bits.
       Keep each instruction distinct, including multiply followed by add. */
#ifdef __aarch64__
    __asm__("tbnz %w[op], #2, 2f\n\t"
            "tbnz %w[op], #1, 1f\n\t"
            "fadd %d[out], %d[x], %d[y]\n\tb 4f\n"
            "1: fsub %d[out], %d[x], %d[y]\n\tb 4f\n"
            "2: tbnz %w[op], #1, 3f\n\t"
            "fmul %d[out], %d[x], %d[y]\n\tb 4f\n"
            "3: fdiv %d[out], %d[x], %d[y]\n4:"
            : [out] "=w"(result)
            : [op] "r"(op), [x] "w"(x), [y] "w"(y));
#else
    __asm__("tst %[op], #4\n\tbne 2f\n\t"
            "tst %[op], #2\n\tbne 1f\n\t"
            "vadd.f64 %P[out], %P[x], %P[y]\n\tb 4f\n"
            "1: vsub.f64 %P[out], %P[x], %P[y]\n\tb 4f\n"
            "2: tst %[op], #2\n\tbne 3f\n\t"
            "vmul.f64 %P[out], %P[x], %P[y]\n\tb 4f\n"
            "3: vdiv.f64 %P[out], %P[x], %P[y]\n4:"
            : [out] "=w"(result)
            : [op] "r"(op), [x] "w"(x), [y] "w"(y)
            : "cc");
#endif
    regs[s->a].number = result;
    regs[s->a].type = ZX_NUMBER;
  }
  return s;
}
#endif

/* The predicate and the diagnostic line are evaluated in the shared loop.
   Select the already checked target without branching on the guest value. */
static inline ZxStep *zx_step_branch(int holds, ZxStep *s, ZxStep *steps) {
  ZxStep *next = s + s->advance, *target = steps + s->c;
#if defined(__ANDROID__) && defined(__aarch64__)
  __asm__("cmp %w1, #0\n\tcsel %0, %0, %2, ne"
          : "+r"(next)
          : "r"(holds), "r"(target)
          : "cc");
#elif defined(__ANDROID__) && defined(__ARM_NEON)
  __asm__("cmp %1, #0\n\tit eq\n\tmoveq %0, %2"
          : "+r"(next)
          : "r"(holds), "r"(target)
          : "cc");
#else
  next = holds ? next : target;
#endif
  return next;
}

/* The callee's slots are disjoint from the caller's registers. Source
   indices may repeat and the receiver may already occupy the first slot. */
static inline void zx_step_arguments(ZxValue *to, const ZxValue *regs,
                                     const uint32_t *from, uint32_t start,
                                     uint32_t count) {
#if defined(__ANDROID__) && defined(__ARM_NEON)
  /* Call arguments always go to a separate frame. Gather two independent
     registers before the store, preserving duplicate indices and payload bits. */
  if (start >= count) {
    return;
  }
  to += start;
  from += start;
  count -= start;
  uint32_t pairs = count / 2;
  if (pairs) {
#ifdef __aarch64__
    __asm__ volatile("1: ldp w9, w10, [%0], #8\n\t"
                     "ldr q0, [%3, x9, lsl #4]\n\tldr q1, [%3, x10, lsl #4]\n\t"
                     "stp q0, q1, [%1], #32\n\t"
                     "subs %w2, %w2, #1\n\tb.ne 1b"
                     : "+&r"(from), "+&r"(to), "+&r"(pairs)
                     : "r"(regs)
                     : "x9", "x10", "v0", "v1", "cc", "memory");
#else
    __asm__ volatile("1: ldmia %0!, {r0,r1}\n\t"
                     "add r0, %3, r0, lsl #4\n\tadd r1, %3, r1, lsl #4\n\t"
                     "vld1.8 {d0,d1}, [r0]\n\tvld1.8 {d2,d3}, [r1]\n\t"
                     "vst1.8 {d0-d3}, [%1]!\n\t"
                     "subs %2, %2, #1\n\tbne 1b"
                     : "+&r"(from), "+&r"(to), "+&r"(pairs)
                     : "r"(regs)
                     : "r0", "r1", "q0", "q1", "cc", "memory");
#endif
  }
  if (count & 1) {
    zx_move_register(to, regs + *from);
  }
#else
  for (uint32_t i = start; i < count; i++) {
    zx_step_copy(to + i, regs + from[i]);
  }
#endif
}

enum { ZX_STEP_WRAPPED = 8 };

/* Puts what the closure of a public function takes in VALUES, as invoke_wrapped does:
   the receiver, the named arguments and an array of the others. Returns 0 when the
   ordinary call has to do that. The caller's registers keep every argument alive. */
static int zx_step_wrapped(ZxRuntime *r, const ZxSteps *callee, const ZxValue *saved,
                           const ZxValue *receiver, const ZxValue *regs,
                           const uint32_t *from, uint32_t count, ZxValue *values) {
  uint32_t arity = callee->arity, first = zx_truth(saved[1]);
  uint32_t last = arity - zx_truth(saved[2]);
  if (callee->async || arity > ZX_STEP_WRAPPED || count > ZX_STEP_WRAPPED ||
      (first && saved[1].number >= 2)) {
    return 0;
  }
  if (first) {
    values[0] = receiver ? zx_read_value(receiver) : zx_void();
  }
  uint32_t fixed = last - first, provided = fixed < count ? fixed : count;
  zx_step_arguments(values + first, regs, from, 0, provided);
  zx_clear_values(values + first + provided, fixed - provided);
  if (last < arity) {
    ZxValue others[ZX_STEP_WRAPPED];
    uint32_t skip =
        saved[2].type == ZX_NUMBER && saved[2].number == ZX_WRAP_REST ? provided : 0;
    zx_step_arguments(others, regs, from + skip, 0, count - skip);
    values[last] = zx_array(r, count > skip ? others : NULL, count - skip);
  }
  const unsigned char *types = r->program.functions[callee->function].parameters;
  for (uint32_t i = 0; !callee->untyped && i < arity; i++) {
    if (types[i] != 255 && types[i] != values[i].type) {
      return 0;
    }
  }
  return 1;
}

/* Conditions often follow separate tag and payload stores. Read the tag at
   its own width and avoid passing a whole register for primitive tests. */
static inline int zx_step_condition(const ZxValue *value) {
  if (value->type == ZX_BOOLEAN) {
    return value->number != 0;
  }
  if (value->type == ZX_NUMBER) {
    return value->number != 0 && !isnan(value->number);
  }
  return zx_truth(zx_read_value(value));
}

static inline int zx_step_same(const ZxValue *a, const ZxValue *b) {
  if (a->type != b->type) {
    return 0;
  }
  if (a->type == ZX_NUMBER) {
    return a->number == b->number;
  }
  return zx_same_value(*a, *b);
}

#ifdef ZX_THREADED
/* Both operands precede the writes, even if the register is reused. */
static inline void zx_step_add_constant(const ZxStep *s, ZxValue *regs) {
  double x = regs[s->b].number, y = s->number;
  regs[s->d] = (ZxValue){ZX_NUMBER, .number = y};
  regs[s->a] = (ZxValue){ZX_NUMBER, .number = zx_word_add(x, y)};
}
#endif

/* Runs FRAME from step S on, and then its callers up to BASE. On x86-64 ELF
   a null runtime binds the labels once while building the plan. Keep the
   static label table here so GCC cannot clone the function and change the
   target addresses between planning and execution. */
static ZxValue zx_run_steps(ZxRuntime *r, ZxFrame *base, ZxFrame *frame, ZxSteps *plan,
                            ZxStep *s, const ZxValue *args, size_t argc) {
#ifdef ZX_RELATIVE_DISPATCH
#define ZX_ENTRY(id) [id] = &&op_##id - &&bad_opcode,
  /* Cover the full byte so lookup needs no range branch. Unused entries
     have displacement zero and therefore still reach bad_opcode. */
  static const int32_t offsets[UINT8_MAX + 1] = {
      ZX_BASE_STEPS(ZX_ENTRY)
#define X(name, value) ZX_ENTRY(STEP_I32_##name) ZX_ENTRY(STEP_I32_##name##_K)
          ZX_I32_STEPS(X)
#undef X
#define X(name, value) ZX_ENTRY(STEP_COMPARE_##name) ZX_ENTRY(STEP_COMPARE_##name##_K)
              ZX_COMPARE_STEPS(X)
#undef X
#define X(name, value) ZX_ENTRY(STEP_TEST_##name) ZX_ENTRY(STEP_TEST_##name##_K)
                  ZX_COMPARE_STEPS(X)
#undef X
#define X(name, value) ZX_ENTRY(STEP_IF_##name) ZX_ENTRY(STEP_IF_##name##_K)
                      ZX_COMPARE_STEPS(X)
#undef X
#define X(name, value) ZX_ENTRY(STEP_F64_##name) ZX_ENTRY(STEP_F64_##name##_K)
                          ZX_FLOAT_STEPS(X)
#undef X
#define X(name, value) ZX_ENTRY(STEP_F32_##name)
                              ZX_FLOAT_STEPS(X)
#undef X
  };
#undef ZX_ENTRY
#ifdef ZX_THREADED
  if (!r) {
    for (uint32_t i = 0; i < plan->count; i++) {
      ZxStep *step = &plan->steps[i];
      /* Loop rewriting is complete. Keep the back edge independently
         addressable for paths that skip the induction update. */
      if (i && step[-1].op == STEP_I32_ADD_K) {
        if (step->op == STEP_REPEAT) {
          step[-1].handler = &&add_repeat;
        } else if (step->op == STEP_JUMP) {
          step[-1].handler = &&add_jump;
        }
      }
      if (i && step[-1].op == STEP_LOAD_WORD && step->op == STEP_LOAD_WORD &&
          step[-1].a == step->b) {
        step[-1].handler = &&load_pair;
      }
      step->handler = (char *) && bad_opcode + offsets[step->op];
    }
    return zx_void();
  }
#endif
#endif
  ZxValue *regs = frame->registers;
  zx_step_begin(frame, plan, args, argc);
/* The call at this step ends an instruction, so the C function may be left there. */
#ifdef ZX_RESUMABLE
#define LAST() (frame->at = s, zx_last_call(r))
#else
#define LAST() r
#endif
#define NUMBER(i, value) (regs[i].number = (value), regs[i].type = ZX_NUMBER)
#define SEEN()                                                                         \
  if (s->line) {                                                                       \
    frame->line = s->line;                                                             \
  }
#ifdef ZX_LIVE_CODE
  ZxStep finished = {.op = STEP_RETURN};
#ifdef ZX_THREADED
  finished.handler = &&op_STEP_RETURN;
#endif
/* The host may finish the call from the start of the loop on. */
#define TURN()                                                                         \
  if (ZX_EXISTS(ZX_PART_LIVE) && zx_steps_ripe(plan)) {                                \
    int result = zx_live_loop(r, frame, plan->function, s->b, args, argc);             \
    if (result >= 0) {                                                                 \
      finished.a = (uint32_t)result;                                                   \
      s = &finished;                                                                   \
      continue;                                                                        \
    }                                                                                  \
  }
#else
#define TURN() zx_steps_turn(r, plan);
#endif
#define NEXT()                                                                         \
  {                                                                                    \
    s++;                                                                               \
    continue;                                                                          \
  }
  for (;;) {
#ifdef ZX_RELATIVE_DISPATCH
#define ZX_STEP_CASE(id) op_##id:
#ifdef ZX_THREADED
    goto * s->handler;
  bad_opcode:
    zx_error("unknown instruction");
#else
    ZX_DISPATCH(s->op);
#endif
#else
#define ZX_STEP_CASE(id) case id:
    switch (s->op) {
#endif
    ZX_STEP_CASE(STEP_LINE)
    SEEN()
    NEXT()
    ZX_STEP_CASE(STEP_NUMBER)
    do {
      NUMBER(s->a, s->number);
      ++s;
    } while (s->op == STEP_NUMBER);
    continue;
#if defined(__ANDROID__) && defined(__ARM_NEON)
    ZX_STEP_CASE(STEP_MOVE2)
#endif
    ZX_STEP_CASE(STEP_MOVE3)
  move_group:
#if defined(__ANDROID__) && defined(__ARM_NEON)
    /* Dispatch adjacent triples directly, without re-entering the full switch. */
    do {
      zx_move_register(regs + s->a, regs + s->b);
      zx_move_register(regs + s->c, regs + s->d);
      if (s->op == STEP_MOVE3) {
        zx_move_register(regs + s->words[0], regs + s->words[1]);
      }
      ++s;
    } while (s->op == STEP_MOVE3);
#else
      /* Keep long parallel transfers in order. A destination can be the
         source of the very next move, including across triples. */
      do {
        zx_transfer_register(regs + s->a, regs + s->b);
        zx_transfer_register(regs + s->c, regs + s->d);
        zx_transfer_register(regs + s->words[0], regs + s->words[1]);
        ++s;
      } while (s->op == STEP_MOVE3);
      /* Finish a partial group without another trip through dispatch. */
      if (s->op == STEP_MOVE || s->op == STEP_MOVE2) {
        zx_transfer_register(regs + s->a, regs + s->b);
        if (s->op == STEP_MOVE2) {
          zx_transfer_register(regs + s->c, regs + s->d);
        }
        ++s;
      }
#endif
    if (s->op == STEP_JUMP) {
      goto transfer_jump;
    }
    continue;
#if !defined(__ANDROID__) || !defined(__ARM_NEON)
    ZX_STEP_CASE(STEP_MOVE2)
    zx_transfer_register(regs + s->a, regs + s->b);
    zx_transfer_register(regs + s->c, regs + s->d);
    NEXT()
#endif
    ZX_STEP_CASE(STEP_MOVE)
    zx_transfer_register(regs + s->a, regs + s->b);
    NEXT()
    ZX_STEP_CASE(STEP_MOVE2_CLEAR)
    zx_transfer_register(regs + s->a, regs + s->b);
    zx_transfer_register(regs + s->c, regs + s->d);
    goto clear_tail;
    ZX_STEP_CASE(STEP_MOVE_CLEAR)
    zx_transfer_register(regs + s->a, regs + s->b);
  clear_tail:
    zx_clear_values(regs + s->words[0], s->words[1]);
    NEXT()
    ZX_STEP_CASE(STEP_CLEAR)
    zx_clear_values(regs + s->a, s->b);
    NEXT()
    ZX_STEP_CASE(STEP_GLOBAL_GET)
    zx_step_copy(regs + s->a, &r->program.modules[s->b].globals[s->c]);
    NEXT()
    ZX_STEP_CASE(STEP_GLOBAL_SET)
    zx_step_copy(&r->program.modules[s->b].globals[s->c], regs + s->a);
    NEXT()
    ZX_STEP_CASE(STEP_STRING)
    zx_step_copy(regs + s->a, r->program.strings + s->b);
    NEXT()
    ZX_STEP_CASE(STEP_UNDEFINED)
    zx_clear_values(regs + s->a, 1);
    NEXT()
    ZX_STEP_CASE(STEP_SELECT)
    zx_step_copy(regs + s->a, regs + (zx_step_condition(regs + s->b) ? s->c : s->d));
    NEXT()
    ZX_STEP_CASE(STEP_CONVERT)
    SEEN()
    regs[s->a] = zx_typed_convert(s->b, s->c, s->words[0], regs[s->d]);
    NEXT()
    ZX_STEP_CASE(STEP_NEG)
    SEEN()
    NUMBER(s->a, 0u - (uint32_t)regs[s->b].number);
    NEXT()
    ZX_STEP_CASE(STEP_UNBOX)
    SEEN()
    if (!zx_unbox_matches(s->c, regs[s->b])) {
      zx_step_unboxed(r, frame, s->code, plan);
    }
    zx_step_copy(regs + s->a, regs + s->b);
    NEXT()
    ZX_STEP_CASE(STEP_GET) {
      SEEN()
      zx_heap_safepoint(r);
      ZxValue object = zx_read_value(regs + s->b), key = zx_read_value(regs + s->c);
      ZxValue *slot = zx_plain_slot(object, key);
      if (slot) {
        zx_step_copy(regs + s->a, slot);
      } else {
        regs[s->a] = zx_get(r, object, key);
      }
      NEXT()
    }
    ZX_STEP_CASE(STEP_LOOP)
#if !defined ZX_LIVE_CODE && !defined ZX_TRACE_LLVM
    if (s->a == RANGE_LINEAR) {
      zx_run_linear(s + 1, plan->steps + s[1].c - 1, regs);
      NEXT()
    }
    if (s->a) {
      if (zx_run_range(s, regs, &r->memory)) {
        SEEN()
      }
      NEXT()
    }
#endif
    /* Enter the last committed trace of this loop on its first trip. */
    if (ZX_STEP_TRACE && s->d != ZX_STEP_COLD &&
        !zx_trace_enter(r, frame, plan->function, s->b, s->d)) {
      s->d = ZX_STEP_COLD;
    }
    NEXT()
#ifdef ZX_THREADED
  add_jump:
    zx_step_add_constant(s++, regs);
    goto transfer_jump;
  add_repeat:
    zx_step_add_constant(s++, regs);
#endif
    ZX_STEP_CASE(STEP_REPEAT) {
      SEEN()
      TURN()
      ZxStep *top = plan->steps + s->a;
      if (top->d == s->c) {
        s = top;
        continue;
      }
      if (s->d == ZX_STEP_REPLAY) {
        /* The trace left the final trip to ordinary execution. */
        s->d = 0;
      } else if (s->d) {
        /* A missing key, growing map or changed element type can stop a
           batch early. Reconsider the loop now and then. */
        s->d = (s->d + 1) % ZX_STEP_RETRY;
      } else {
        int batch = ZX_STEP_TRACE ? zx_trace_batch(r, frame, s->b, s->c) : 0;
        if (batch == ZX_TRACE_COMMITTED) {
          top->d = s->c;
          s = top;
          continue;
        }
        s->d = batch ? ZX_STEP_REPLAY : 1;
      }
      s = top + 1;
      goto transfer;
    }
#ifdef ZX_LIVE_CODE
    ZX_STEP_CASE(STEP_TURN)
    SEEN()
    TURN()
    s = plan->steps + s->a;
    continue;
#endif
    ZX_STEP_CASE(STEP_MOVE_JUMP)
    ZX_STEP_CASE(STEP_MOVE2_JUMP)
    zx_transfer_register(regs + s->a, regs + s->b);
    if (s->op == STEP_MOVE2_JUMP) {
      zx_transfer_register(regs + s->c, regs + s->d);
    }
    SEEN()
    s = plan->steps + s->words[0];
    goto transfer;
    ZX_STEP_CASE(STEP_JUMP)
  transfer_jump:
    SEEN()
    s = plan->steps + s->a;
  transfer:
    /* Block parameters often start with a group of register moves. */
    if (s->op == STEP_MOVE3) {
      goto move_group;
    }
    continue;
    ZX_STEP_CASE(STEP_TEST_GLOBAL)
    zx_step_copy(regs + s->a, &r->program.modules[s->b].globals[s->d]);
    SEEN()
    s = zx_step_branch(zx_step_condition(regs + s->a), s, plan->steps);
    continue;
    ZX_STEP_CASE(STEP_BRANCH) {
      SEEN()
      s = zx_step_branch(zx_step_condition(regs + s->a), s, plan->steps);
      continue;
    }
    ZX_STEP_CASE(STEP_RETURN) {
      SEEN()
      ZxValue value = zx_read_value(regs + s->a);
      if (frame == base) {
        return zx_debug_return(r, frame, value);
      }
      if (plan->memo && argc == 1 && args[0].type == ZX_NUMBER &&
          value.type == ZX_NUMBER && args[0].number >= 0 &&
          args[0].number <= UINT32_MAX && value.number >= 0 &&
          value.number <= UINT32_MAX) {
        uint32_t key = (uint32_t)args[0].number, result = (uint32_t)value.number;
        if (key == args[0].number && result == value.number) {
          plan->memo[key % ZX_WORD_CALLS] = (ZxWordCall){key, result, r->depth};
        }
      }
      const ZxStepFrame *done = (const ZxStepFrame *)(const void *)frame;
      zx_leave_frame(r, frame);
      frame = done->frame.parent;
      frame->native = 0; /* A call through a wrapper has set it. */
      regs = frame->registers;
#ifdef ZX_RESUMABLE
      plan = frame->plan;
      s = (ZxStep *)(uintptr_t)frame->at;
      args = frame->args;
      argc = frame->argc;
#else
        plan = done->plan;
        s = done->call;
        args = done->args;
        argc = done->argc;
#endif
      regs[s->a].type = value.type;
      regs[s->a].word = value.word;
      ++s;
#ifdef ZX_THREADED
      /* A caller can test a global immediately after a direct call. */
      if (s->op == STEP_TEST_GLOBAL) {
        goto op_STEP_TEST_GLOBAL;
      }
#endif
      continue;
    }
    ZX_STEP_CASE(STEP_DIRECT) {
      SEEN()
      zx_heap_safepoint(r);
      const uint32_t *from = s->code->args + 2;
      ZxSteps *callee = s->b < r->steps->count ? r->steps->sites[s->b].steps : NULL;
      ZxStepFrame *next;
      /* Keep the safepoint above and enter normally on a busy turn, when
         the host can inspect the active frame or replace the function. */
      if (callee && callee->memo && s->c == 1 && !zx_steps_busy &&
          regs[from[0]].type == ZX_NUMBER && regs[from[0]].number >= 0 &&
          regs[from[0]].number <= UINT32_MAX) {
        double input = regs[from[0]].number;
        uint32_t key = (uint32_t)input;
        const ZxWordCall *entry = callee->memo + key % ZX_WORD_CALLS;
        if (entry->depth > r->depth && entry->argument == key && input == key) {
          callee->turns++;
          NUMBER(s->a, entry->result);
          NEXT()
        }
      }
      if (!s->c && callee && callee->guarded_global && r->depth < ZX_CALL_DEPTH &&
          (callee->turns + 1) % ZX_STEP_LOOK) {
        const ZxStep *get = callee->steps;
        ZxValue value = r->program.modules[get->b].globals[get->c];
        if (value.type == ZX_NUMBER && value.number != 0) {
          callee->turns++;
          regs[s->a] = value;
          NEXT()
        }
      }
      if (callee && s->c == callee->arity && !callee->own_arguments &&
          (next = zx_step_enter(r, callee, zx_step_closure(r, callee), 0,
                                callee->ordered_arguments ? s->c : 0))) {
        ZxValue *registers = next->frame.registers, *locals = next->frame.locals;
        if (callee->ordered_arguments) {
          /* Fill the skipped prefix before the first possible safepoint.
             Locals retain the original arguments even if registers change. */
          for (uint32_t i = 0; i < s->c; i++) {
            ZxValue value = regs[from[i]];
            registers[i] = value;
            locals[i] = value;
          }
        } else {
          zx_step_arguments(locals, regs, from, 0, callee->arity);
          for (uint32_t i = 0; i < callee->arguments; i++) {
            zx_step_copy(registers + callee->steps[i].code->args[0], regs + from[i]);
          }
        }
        zx_step_keep(next, frame, plan, s, args, argc);
        frame = &next->frame;
        regs = registers;
        plan = callee;
        zx_steps_turn(r, plan);
        args = locals;
        argc = callee->arity;
        zx_step_begin(frame, plan, args, argc);
        s = plan->steps + plan->arguments;
#ifdef ZX_THREADED
        /* Constants commonly follow the arguments of a direct call. */
        if (s->op == STEP_NUMBER) {
          goto op_STEP_NUMBER;
        }
#endif
        continue;
      }
      ZxValue values[8];
      if (s->c <= 8) {
        zx_step_arguments(values, regs, from, 0, s->c);
        regs[s->a] = zx_call_direct(LAST(), s->b, values, s->c);
      } else {
        zx_step_any(LAST(), frame, s->code, plan->code, args, argc);
      }
      NEXT()
    }
    ZX_STEP_CASE(STEP_METHOD)
    ZX_STEP_CASE(STEP_CALL) {
      SEEN()
      zx_heap_safepoint(r);
      const uint32_t *from = s->code->args + 2;
      ZxValue fn = zx_read_value(regs + s->b);
      /* One when the receiver is the callee's first argument. */
      uint32_t self = 0;
      if (s->op == STEP_METHOD) {
        from++;
        if (fn.type == ZX_OBJECT) {
          fn = zx_kind_method(r, fn, r->program.strings[s->code->args[2]]);
          if (fn.type == ZX_FUNCTION && fn.heap->builtin == ZX_HEAP_NATIVE) {
            ZxValue body = zx_receiver_body(r, fn);
            if (body.type == ZX_FUNCTION) {
              fn = body;
              self = 1;
              from--;
            }
          }
        }
      }
      const ZxValue *saved =
          fn.type == ZX_FUNCTION && !self && fn.heap->builtin == ZX_HEAP_NATIVE &&
                  (s->op != STEP_METHOD || regs[s->b].type == ZX_OBJECT)
              ? zx_wrapped_function(r, fn)
              : NULL;
      if (saved && saved[0].heap->function < r->steps->count) {
        ZxSteps *callee = r->steps->sites[saved[0].heap->function].steps;
        ZxValue values[ZX_STEP_WRAPPED];
        ZxStepFrame *next;
        if (callee &&
            zx_step_wrapped(r, callee, saved, s->op == STEP_METHOD ? regs + s->b : NULL,
                            regs, from, s->c, values) &&
            (next = zx_step_enter(r, callee, saved[0],
                                  callee->own_arguments ? callee->arity : 0, 0))) {
          uint32_t arity = callee->arity;
          ZxValue *locals = next->frame.locals, *own = locals + callee->locals;
          for (uint32_t i = 0; i < arity; i++) {
            zx_step_copy(locals + i, values + i);
            if (callee->own_arguments) {
              zx_step_copy(own + i, values + i);
            }
          }
          for (uint32_t i = 0; i < callee->plain; i++) {
            zx_step_copy(next->frame.registers + callee->steps[i].code->args[0],
                         values + i);
          }
          zx_step_keep(next, frame, plan, s, args, argc);
          /* The wrapper is a native on the caller's frame, see invoke_native. */
          frame->native = 1;
          frame = &next->frame;
          regs = frame->registers;
          plan = callee;
          zx_steps_turn(r, plan);
          args = callee->own_arguments ? own : locals;
          argc = arity;
          zx_step_begin(frame, plan, args, argc);
          s = plan->steps + plan->plain;
          continue;
        }
      }
      /* Only an ordinary function has no use for its receiver. */
      if (s->op == STEP_METHOD &&
          (fn.type != ZX_FUNCTION || fn.heap->builtin != ZX_HEAP_CLOSURE ||
           regs[s->b].type != ZX_OBJECT)) {
        zx_step_any(LAST(), frame, s->code, plan->code, args, argc);
        NEXT()
      }
      uint32_t count = s->c + self;
      ZxSteps *callee = NULL;
      if (fn.type == ZX_FUNCTION && fn.heap->builtin == ZX_HEAP_CLOSURE &&
          fn.heap->function < r->steps->count) {
        callee = r->steps->sites[fn.heap->function].steps;
      }
      if (callee && !callee->async && count >= callee->arity &&
          !(self && callee->own_arguments)) {
        /* A wrong argument type takes the ordinary entry, which reports it. */
        const unsigned char *types = r->program.functions[callee->function].parameters;
        uint32_t matched = callee->untyped ? callee->arity : 0;
        if (self && !matched && (types[0] == 255 || types[0] == ZX_OBJECT)) {
          matched = 1;
        }
        while (matched >= self && matched < callee->arity &&
               (types[matched] == 255 || regs[from[matched]].type == types[matched])) {
          matched++;
        }
        if (self) {
          count = callee->arity;
        }
        uint32_t extra = callee->own_arguments || count != callee->arity ? count : 0;
        ZxStepFrame *next;
        if (matched == callee->arity &&
            (next = zx_step_enter(r, callee, fn, extra, 0))) {
          ZxValue *locals = next->frame.locals, *own = locals + callee->locals;
          if (self) {
            zx_step_copy(locals, regs + s->b);
          }
          zx_step_arguments(locals, regs, from, self, callee->arity);
          zx_step_arguments(own, regs, from, 0, extra);
          for (uint32_t i = 0; i < callee->plain; i++) {
            zx_step_copy(next->frame.registers + callee->steps[i].code->args[0],
                         self && !i ? regs + s->b : regs + from[i]);
          }
          zx_step_keep(next, frame, plan, s, args, argc);
          frame = &next->frame;
          regs = frame->registers;
          plan = callee;
          zx_steps_turn(r, plan);
          args = extra ? own : locals;
          argc = count;
          zx_step_begin(frame, plan, args, argc);
          s = plan->steps + plan->plain;
          continue;
        }
      }
      ZxValue values[8];
      if (count <= 8 && !self) {
        zx_step_arguments(values, regs, from, 0, count);
        regs[s->a] = zx_call_values(LAST(), fn, values, count);
      } else {
        zx_step_any(LAST(), frame, s->code, plan->code, args, argc);
      }
      NEXT()
    }
    ZX_STEP_CASE(STEP_BUILTIN)
    SEEN()
    if (r->builtins[s->b].type != ZX_FUNCTION) {
      (zx_builtin)(r, s->b);
    }
    zx_step_copy(regs + s->a, r->builtins + s->b);
    NEXT()
    ZX_STEP_CASE(STEP_INTRINSIC) {
      SEEN()
      zx_heap_safepoint(r);
      const uint32_t *from = s->code->args + 2;
      ZxValue values[8];
      zx_step_arguments(values, regs, from, 0, s->c);
      /* Preserve first-use allocation and validation. A host can have put its own
         function in the place of a builtin, so only the value tells what to call. */
      ZxValue builtin = s->b < ZX_BUILTIN_COUNT ? r->builtins[s->b] : zx_void();
      if (builtin.type != ZX_FUNCTION) {
        builtin = (zx_builtin)(r, s->b);
      }
      regs[s->a] = zx_call_values(LAST(), builtin, values, s->c);
      NEXT()
    }
    ZX_STEP_CASE(STEP_TYPE)
    NUMBER(s->a, regs[s->b].type);
    NEXT()
    ZX_STEP_CASE(STEP_LENGTH) {
      SEEN()
      const ZxValue *value = regs + s->b;
      if (value->type == ZX_STRING || (value->type == ZX_ARRAY && !value->heap->data)) {
        NUMBER(s->a, (double)value->heap->length);
      } else {
        ZxValue input = *value;
        regs[s->a] = zx_call_values(r, zx_builtin(r, ZX_BUILTIN_LENGTH_OF), &input, 1);
      }
      NEXT()
    }
    ZX_STEP_CASE(STEP_SAME)
    NUMBER(s->a, zx_step_same(regs + s->b, regs + s->d));
    NEXT()
    ZX_STEP_CASE(STEP_TEST_SAME) {
      SEEN()
      int same = zx_step_same(regs + s->b, regs + s->d);
      NUMBER(s->a, same);
      s = zx_step_branch(same, s, plan->steps);
      continue;
    }
    ZX_STEP_CASE(STEP_ELEMENT) {
      SEEN()
      zx_heap_safepoint(r);
      const ZxValue *object = regs + s->b;
      const ZxHeap *array = object->type == ZX_ARRAY ? object->heap : NULL;
      if (array && !array->builtin && !array->data && !array->array_prototype &&
          s->c < array->length && array->items[s->c].type != ZX_VOID) {
        zx_step_copy(regs + s->a, array->items + s->c);
      } else {
        regs[s->a] = zx_get(r, *object, zx_number(s->c));
      }
      NEXT()
    }
    ZX_STEP_CASE(STEP_ARITHMETIC)
    SEEN()
    zx_heap_safepoint(r);
    if (s->code && !zx_arith_direct(s->c, regs[s->b], regs[s->d])) {
      zx_step_any(r, frame, s->code, plan->code, args, argc);
    } else {
      regs[s->a] = zx_eval_binary(r, s->c, regs[s->b], regs[s->d]);
    }
    NEXT()
    ZX_STEP_CASE(STEP_TAG)
    regs[s->a].number = s->number;
    regs[s->a].type = (int)s->b;
    NEXT()
    ZX_STEP_CASE(STEP_LOCAL)
    regs[s->a] = *zx_frame_local(frame, s->b);
    NEXT()
    ZX_STEP_CASE(STEP_CAPTURE)
    regs[s->a] = *zx_frame_capture(frame, s->b);
    NEXT()
    ZX_STEP_CASE(STEP_NOT) {
      const ZxValue *value = regs + s->b;
      int truth = value->type == ZX_BOOLEAN ? value->number != 0 : zx_truth(*value);
      regs[s->a].number = !truth;
      regs[s->a].type = ZX_BOOLEAN;
      NEXT()
    }
    ZX_STEP_CASE(STEP_NUMERIC)
    SEEN()
    if (regs[s->b].type == ZX_NUMBER) {
      zx_step_copy(regs + s->a, regs + s->b);
    } else if (s->code) {
      zx_heap_safepoint(r);
      zx_step_any(r, frame, s->code, plan->code, args, argc);
    } else {
      zx_heap_safepoint(r);
      regs[s->a] = zx_unary(r, 2, regs[s->b]);
    }
    NEXT()
    ZX_STEP_CASE(STEP_WHOLE) {
      SEEN()
      const ZxValue *value = regs + s->d;
      if (value->number >= 0 && value->number <= INT32_MAX) {
        NUMBER(s->a, (double)(int32_t)value->number);
      } else {
        regs[s->a] = zx_typed_convert(s->b, ZX01_F64, ZX01_I32, *value);
      }
      NEXT()
    }
    ZX_STEP_CASE(STEP_MEMORY) {
      SEEN()
      zx_heap_safepoint(r);
      uint32_t value = zx_memory_operation(
          &r->memory, s->words[0], zx_typed_address(regs[s->b]),
          zx_typed_address(regs[s->c]), zx_typed_address(regs[s->d]));
      regs[s->a] = s->words[1] ? zx_typed_value(ZX01_I32, value) : zx_void();
      NEXT()
    }
    ZX_STEP_CASE(STEP_STACK_ENTER_K)
    NUMBER(s->b, s->number);
    SEEN()
    zx_heap_safepoint(r);
    NUMBER(s->a, zx_memory_stack_enter(&r->memory, s->c));
    NEXT()
    ZX_STEP_CASE(STEP_STACK_ENTER)
    SEEN()
    zx_heap_safepoint(r);
    NUMBER(s->a, zx_memory_stack_enter(&r->memory, zx_typed_address(regs[s->b])));
    NEXT()
    ZX_STEP_CASE(STEP_STACK_LEAVE)
    SEEN()
    zx_heap_safepoint(r);
    zx_memory_stack_leave(&r->memory, zx_typed_address(regs[s->b]));
    regs[s->a] = zx_void();
    NEXT()
    ZX_STEP_CASE(STEP_I64_LITERAL)
    regs[s->a] = (ZxValue){ZX_WORD, .word = s->bits};
    NEXT()
    ZX_STEP_CASE(STEP_I64_OP_K)
    ZX_STEP_CASE(STEP_I64_OP) {
      do {
        SEEN()
        uint64_t x = regs[s->b].word, y;
        if (s->op == STEP_I64_OP_K) {
          /* Keep the literal visible to later readers and to a failing divide. */
          y = s->bits;
          regs[s->d] = (ZxValue){ZX_WORD, .word = y};
        } else {
          y = regs[s->d].word;
        }
        regs[s->a] = (ZxValue){ZX_WORD, .word = zx_i64_operation(s->c, x, y)};
        ++s;
      } while (s->op == STEP_I64_OP || s->op == STEP_I64_OP_K);
      continue;
    }
    ZX_STEP_CASE(STEP_ADD_LOAD) {
      /* Both inputs precede the address write, even when a register is reused.
         Only materialize the address if it has subsequent readers. */
      uint32_t address = (uint32_t)regs[s->b].number + (uint32_t)regs[s->d].number;
      if (!s->omitted) {
        NUMBER(s->a, address);
      }
      SEEN()
      if (s->words[0] == ZX_LOAD_U8 || s->words[0] == ZX_LOAD_S8) {
        zx_memory_check(&r->memory, address, 1);
        uint32_t byte = r->memory.base[address];
        NUMBER(s->c, s->words[0] == ZX_LOAD_U8 ? byte : (uint32_t)(int8_t)byte);
      } else if (s->words[0] == ZX_LOAD_I32 || s->words[0] == ZX_LOAD_POINTER) {
        NUMBER(s->c, zx_memory_word(&r->memory, address));
      } else if (s->words[0] == ZX_LOAD_F32) {
        regs[s->c] = zx_typed_load_at(r, ZX_LOAD_F32, address);
      } else if (s->words[0] == ZX_LOAD_U16) {
        regs[s->c] = zx_typed_load_at(r, ZX_LOAD_U16, address);
      } else if (s->words[0] == ZX_LOAD_S16) {
        regs[s->c] = zx_typed_load_at(r, ZX_LOAD_S16, address);
      } else {
        regs[s->c] = zx_typed_load_at(r, s->words[0], address);
      }
      NEXT()
    }
    ZX_STEP_CASE(STEP_LOAD_F32)
    SEEN()
    regs[s->a] = zx_typed_load(r, ZX_LOAD_F32, regs[s->b]);
    NEXT()
    ZX_STEP_CASE(STEP_LOAD_U16)
    SEEN()
    regs[s->a] = zx_typed_load(r, ZX_LOAD_U16, regs[s->b]);
    NEXT()
    ZX_STEP_CASE(STEP_LOAD_S16)
    SEEN()
    regs[s->a] = zx_typed_load(r, ZX_LOAD_S16, regs[s->b]);
    NEXT()
    ZX_STEP_CASE(STEP_LOAD_U8) {
      SEEN()
      uint32_t address = (uint32_t)regs[s->b].number;
      zx_memory_check(&r->memory, address, 1);
      NUMBER(s->a, r->memory.base[address]);
      NEXT()
    }
    ZX_STEP_CASE(STEP_BYTE_EQ)
    ZX_STEP_CASE(STEP_BYTE_NE) {
      SEEN()
      uint32_t address = (uint32_t)regs[s->b].number + (uint32_t)regs[s->d].number;
      zx_memory_check(&r->memory, address, 1);
      uint32_t byte = r->memory.base[address];
      if (s->words[0]) {
        frame->line = s->words[0];
      }
      s = zx_step_branch((byte == s->a) == (s->op == STEP_BYTE_EQ), s, plan->steps);
      continue;
    }
    ZX_STEP_CASE(STEP_WORD_EQ)
    ZX_STEP_CASE(STEP_WORD_NE) {
      SEEN()
      uint32_t word = zx_memory_word(&r->memory, (uint32_t)regs[s->b].number + s->d);
      if (s->words[0]) {
        frame->line = s->words[0];
      }
      s = zx_step_branch((word == s->a) == (s->op == STEP_WORD_EQ), s, plan->steps);
      continue;
    }
    ZX_STEP_CASE(STEP_LOAD_OFFSET_WORD) {
      /* Read the base before writing either operand. The address, constant
         and loaded result can share slots and all writes stay observable. */
      double address = zx_word_add(regs[s->b].number, s->number);
      NUMBER(s->d, s->number);
      NUMBER(s->a, address);
      SEEN()
      NUMBER(s->c, zx_memory_word(&r->memory, (uint32_t)address));
      NEXT()
    }
#ifdef ZX_THREADED
  load_pair: {
    /* Keep the intermediate pointer in an integer register. Both loads
       retain their own bounds check, location and destination. */
    SEEN()
    uint32_t word = zx_memory_word(&r->memory, (uint32_t)regs[s->b].number + s->d);
    NUMBER(s->a, word);
    ++s;
    SEEN()
    NUMBER(s->a, zx_memory_word(&r->memory, word + s->d));
    NEXT()
  }
#endif
    ZX_STEP_CASE(STEP_WORD_BOUND)
    ZX_STEP_CASE(STEP_SCALE_LOAD_WORD)
    ZX_STEP_CASE(STEP_SCALE_ADD)
    ZX_STEP_CASE(STEP_LOAD_WORD) {
      /* Keep chains of field reads, array indices and their bound or sentinel
         tests together. Each step can consume the preceding result. Preserve
         the checks, source lines and live writes even for aliased slots. */
      do {
        if (s->op == STEP_WORD_BOUND) {
          SEEN()
          uint32_t bound =
              zx_memory_word(&r->memory, (uint32_t)regs[s->b].number + s->d);
          if (s->words[0]) {
            frame->line = s->words[0];
          }
          s = zx_step_branch(regs[s->a].number < bound, s, plan->steps);
          continue;
        }
        if (s->op == STEP_LOAD_WORD) {
          SEEN()
          NUMBER(s->a, zx_memory_word(&r->memory, (uint32_t)regs[s->b].number + s->d));
        } else {
          uint32_t offset = (uint32_t)regs[s->b].number * s->words[0];
          if (!s->omitted) {
            if (s->d != s->a) {
              NUMBER(s->d, s->words[0]);
            }
            NUMBER(s->a, offset);
          }
          /* The base may alias either preceding destination. */
          uint32_t address = offset + (uint32_t)regs[s->c].number;
          if (s->omitted != 2) {
            NUMBER(s->words[1], address);
          }
          if (s->op == STEP_SCALE_LOAD_WORD) {
            SEEN()
            NUMBER(s->loaded, zx_memory_word(&r->memory, address));
          }
        }
        ++s;
        if (s->op == STEP_IF_6) {
          SEEN()
          s = zx_step_branch(regs[s->b].number < regs[s->d].number, s, plan->steps);
        } else if (s->op == STEP_IF_0_K || s->op == STEP_IF_1_K) {
          SEEN()
          double x = regs[s->b].number, y = s->number;
          s = zx_step_branch(s->op == STEP_IF_0_K ? x == y : x != y, s, plan->steps);
        } else if (s->op == STEP_TEST_6) {
          SEEN()
          int holds = regs[s->b].number < regs[s->d].number;
          regs[s->a] = (ZxValue){ZX_BOOLEAN, .number = holds};
          s = zx_step_branch(holds, s, plan->steps);
        } else if (s->op == STEP_TEST_0_K || s->op == STEP_TEST_1_K) {
          SEEN()
          double x = regs[s->b].number, y = s->number;
          NUMBER(s->d, y);
          int holds = s->op == STEP_TEST_0_K ? x == y : x != y;
          regs[s->a] = (ZxValue){ZX_BOOLEAN, .number = holds};
          s = zx_step_branch(holds, s, plan->steps);
        }
      } while (s->op == STEP_LOAD_WORD || s->op == STEP_SCALE_LOAD_WORD ||
               s->op == STEP_SCALE_ADD || s->op == STEP_WORD_BOUND);
      continue;
    }
    ZX_STEP_CASE(STEP_LOAD)
    SEEN()
    regs[s->a] = zx_typed_load(r, s->c, regs[s->b]);
    NEXT()
    ZX_STEP_CASE(STEP_STORE_I8) {
      SEEN()
      uint32_t address = (uint32_t)regs[s->a].number;
      zx_memory_check(&r->memory, address, 1);
      r->memory.base[address] = (unsigned char)(uint32_t)regs[s->b].number;
      NEXT()
    }
    ZX_STEP_CASE(STEP_STORE_OFFSET_WORD)
    ZX_STEP_CASE(STEP_STORE_OFFSET_POINTER) {
      /* The stored value may be either of the two preceding results. */
      double address = zx_word_add(regs[s->b].number, s->number);
      NUMBER(s->d, s->number);
      NUMBER(s->a, address);
      SEEN()
      if (s->op == STEP_STORE_OFFSET_POINTER) {
        zx_heap_safepoint(r);
        zx_typed_store(r, ZX_STORE_POINTER, regs[s->a], regs[s->c]);
      } else {
        zx_memory_set_word(&r->memory, (uint32_t)address, (uint32_t)regs[s->c].number);
      }
      NEXT()
    }
    ZX_STEP_CASE(STEP_STORE_POINTER)
    SEEN()
    zx_heap_safepoint(r);
    zx_typed_store(r, ZX_STORE_POINTER, regs[s->a], regs[s->b]);
    NEXT()
    ZX_STEP_CASE(STEP_STORE_WORD)
    SEEN()
    zx_memory_set_word(&r->memory, (uint32_t)regs[s->a].number,
                       (uint32_t)regs[s->b].number);
    NEXT()
    ZX_STEP_CASE(STEP_STORE)
    SEEN()
    zx_heap_safepoint(r);
    zx_typed_store(r, s->c, regs[s->a], regs[s->b]);
    NEXT()
#define X(name, value)                                                                 \
  ZX_STEP_CASE(STEP_F32_##name) {                                                      \
    NUMBER(s->a, zx_float_operation(ZX01_F32, ZX01_##name, regs[s->b].number,          \
                                    regs[s->d].number));                               \
    NEXT()                                                                             \
  }
    ZX_FLOAT_STEPS(X)
#undef X
#define OPERANDS                                                                       \
  double x = regs[s->b].number, y = regs[s->d].number;                                 \
  (void)x;                                                                             \
  (void)y;
#define CONSTANT                                                                       \
  double x = regs[s->b].number, y = s->number;                                         \
  (void)x;                                                                             \
  NUMBER(s->d, y);
#if defined(__ANDROID__) && defined(__ARM_NEON)
#define X(name, value)                                                                 \
  ZX_STEP_CASE(STEP_I32_##name)                                                        \
  ZX_STEP_CASE(STEP_I32_##name##_K)
    ZX_I32_STEPS(X)
#undef X
    s = zx_arm_word_steps(s, regs);
    continue;
#define X(name, value)                                                                 \
  ZX_STEP_CASE(STEP_F64_##name)                                                        \
  ZX_STEP_CASE(STEP_F64_##name##_K)
    ZX_FLOAT_STEPS(X)
#undef X
    s = zx_arm_float_steps(s, regs);
    continue;
#else
#define X(name, value)                                                                 \
  ZX_STEP_CASE(STEP_I32_##name) {                                                      \
    OPERANDS                                                                           \
    NUMBER(s->a, value);                                                               \
    NEXT()                                                                             \
  }                                                                                    \
  ZX_STEP_CASE(STEP_I32_##name##_K) {                                                  \
    CONSTANT                                                                           \
    NUMBER(s->a, value);                                                               \
    NEXT()                                                                             \
  }
      ZX_I32_STEPS(X)
#undef X
#define X(name, value)                                                                 \
  ZX_STEP_CASE(STEP_F64_##name) {                                                      \
    OPERANDS                                                                           \
    NUMBER(s->a, value);                                                               \
    NEXT()                                                                             \
  }                                                                                    \
  ZX_STEP_CASE(STEP_F64_##name##_K) {                                                  \
    CONSTANT                                                                           \
    NUMBER(s->a, value);                                                               \
    NEXT()                                                                             \
  }
      ZX_FLOAT_STEPS(X)
#undef X
#endif
/* Each predicate is already zero or one. Store the boolean directly and
   keep consecutive equality tests in the handler, including taken edges.
   Re-read operands and lines on every test because their slots may alias. */
#define X(name, value)                                                                 \
  ZX_STEP_CASE(STEP_COMPARE_##name) {                                                  \
    OPERANDS                                                                           \
    regs[s->a] = (ZxValue){ZX_BOOLEAN, .number = (value)};                             \
    NEXT()                                                                             \
  }                                                                                    \
  ZX_STEP_CASE(STEP_COMPARE_##name##_K) {                                              \
    CONSTANT                                                                           \
    regs[s->a] = (ZxValue){ZX_BOOLEAN, .number = (value)};                             \
    NEXT()                                                                             \
  }                                                                                    \
  ZX_STEP_CASE(STEP_IF_##name) {                                                       \
    SEEN()                                                                             \
    OPERANDS                                                                           \
    s = zx_step_branch((value), s, plan->steps);                                       \
    continue;                                                                          \
  }                                                                                    \
  ZX_STEP_CASE(STEP_IF_##name##_K) {                                                   \
    do {                                                                               \
      SEEN()                                                                           \
      double x = regs[s->b].number, y = s->number;                                     \
      s = zx_step_branch((value), s, plan->steps);                                     \
    } while (name <= 1 && s->op == STEP_IF_##name##_K);                                \
    continue;                                                                          \
  }                                                                                    \
  ZX_STEP_CASE(STEP_TEST_##name) {                                                     \
    SEEN()                                                                             \
    OPERANDS                                                                           \
    int holds = value;                                                                 \
    regs[s->a] = (ZxValue){ZX_BOOLEAN, .number = holds};                               \
    s = zx_step_branch(holds, s, plan->steps);                                         \
    continue;                                                                          \
  }                                                                                    \
  ZX_STEP_CASE(STEP_TEST_##name##_K) {                                                 \
    do {                                                                               \
      SEEN()                                                                           \
      CONSTANT                                                                         \
      int holds = value;                                                               \
      regs[s->a] = (ZxValue){ZX_BOOLEAN, .number = holds};                             \
      s = zx_step_branch(holds, s, plan->steps);                                       \
    } while (name <= 1 && s->op == STEP_TEST_##name##_K);                              \
    continue;                                                                          \
  }
    ZX_COMPARE_STEPS(X)
#undef X
#ifdef ZX_RELATIVE_DISPATCH
    ZX_STEP_CASE(STEP_ANY)
#else
    default:
#endif
    SEEN()
    zx_heap_safepoint(r);
    zx_step_any(LAST(), frame, s->code, plan->code, args, argc);
    /* A frontend throw hook can return. Match ordinary fallthrough. */
    if (s == plan->steps + plan->count - 1) {
      zx_error("function has no return");
    }
    NEXT()

#ifndef ZX_RELATIVE_DISPATCH
  }
#endif
#undef ZX_STEP_CASE
}

#undef LAST
#undef CONSTANT
#undef OPERANDS
#undef NEXT
#undef TURN
#undef SEEN
#undef NUMBER
}

/* Runs the call from instruction PC to its end. */
static ZxValue interpret_from(ZxRuntime *r, ZxFrame *active, uint32_t pc, int repeats,
                              const ZxValue *args, size_t argc) {
  r->frame = active;
#define frame (*active)
  const ZxValue closure = frame.closure;
  const uint32_t index = closure.heap->function;
#ifdef ZIRAN_GUEST_PROFILE
  ZxGuest *guest = r->guest_parent ? zx_guest_state(r) : NULL;
#endif
  uint64_t declined_loops = 0;
  uint8_t declined_edges = 0;
  uint64_t final_iterations = 0;
  uint32_t hot_top = UINT32_MAX, hot_tail = UINT32_MAX;
  /* Keep the active closure's instruction buffer for the duration of the
     call, independently of its function table entry. */
  const ZxInstruction *code = r->program.functions[index].code;
  const uint32_t *lines = r->program.functions[index].code_lines;
  uint32_t length = r->program.functions[index].length;
  for (; pc < length; pc++) {
    if (lines && lines[pc]) {
      frame.line = lines[pc];
    }
    zx_heap_safepoint(r);
    const ZxInstruction *instruction = &code[pc];
#ifdef ZX_RESUMABLE
    frame.at = instruction;
#endif
    const uint32_t *a = instruction->args;
    size_t count = instruction->count;
    /* Enter the last successful scalar loop on its first trip as well.
       A colliding site or a failed guard resumes at this same instruction. */
    if (ZX_STEP_TRACE && pc == hot_top &&
        !zx_trace_enter(r, &frame, index, hot_top, hot_tail)) {
      hot_top = hot_tail = UINT32_MAX;
    }
    if (instruction->op == ZX_OP_JUMP && a[0] < pc && pc != hot_tail) {
#ifdef ZIRAN_GUEST_PROFILE
      if (guest) {
        zx_guest_hit(guest, index, 1);
      }
#endif
      if (repeats) {
        ZxSteps *plan = zx_steps_earned(r, index, ZX_STEP_EDGE);
#ifdef ZX_UNTAGGED
        ZxValue result;
        if (index < r->steps->count && r->steps->sites[index].words &&
            zx_words_loop(r, r->steps->sites[index].words, &frame, a[0], &result)) {
          return zx_debug_return(r, &frame, result);
        }
#endif
        /* The loop entry is the only step that keeps an instruction index. */
        for (uint32_t i = 0; plan && i < plan->count; i++) {
          if (plan->steps[i].op == STEP_LOOP && plan->steps[i].b == a[0]) {
            return zx_run_steps(r, &frame, &frame, plan, plan->steps + i, args, argc);
          }
        }
        repeats = !plan && r->steps && index < r->steps->count &&
                  r->steps->sites[index].entries < ZX_STEP_ENTRIES;
      }
      /* A collision only declines an optimization in this call. */
      uint64_t bit = UINT64_C(1) << (pc & 63);
      if (final_iterations & bit) {
        final_iterations &= ~bit;
      } else if (declined_loops & bit) {
        /* A missing key, growing map or changed element type can stop a
           batch early. Periodically reconsider hot paths after ordinary
           execution has handled those operations, without planning on every
           backedge of an unsupported loop. */
        if (++declined_edges == 0) {
          declined_loops = 0;
        }
      } else {
        int batch = ZX_STEP_TRACE ? zx_trace_batch(r, &frame, a[0], pc) : 0;
        if (batch == ZX_TRACE_COMMITTED) {
          hot_top = a[0];
          hot_tail = pc;
        } else if (batch) {
          final_iterations |= bit;
        } else {
          declined_loops |= bit;
        }
      }
    }
#ifdef ZX_RELATIVE_DISPATCH
    static const int32_t offsets[] = {
#define ZX_INSTRUCTION(name, number, ...) [number] = &&op_handler_##name - &&bad_opcode,
#include "instructions.def"
#undef ZX_INSTRUCTION
    };
    ZX_DISPATCH(instruction->op);
#else
      switch (instruction->op) {
#endif
#define ZX_INSTRUCTION(name, number, operands, ...)                                    \
  ZX_HANDLER(handler_##name, number)                                                   \
  ZX_ONLY_OPERATION(number);                                                           \
  if ((number) == ZX_OP_DIRECT || (number) == ZX_OP_CALL)                              \
    frame.root_pc = pc + 1;                                                            \
  __VA_ARGS__                                                                          \
  if ((number) == ZX_OP_DIRECT || (number) == ZX_OP_CALL)                              \
    frame.root_pc = 0;                                                                 \
  ZX_END_HANDLER;
#include "instructions.def"
#undef ZX_INSTRUCTION
#ifdef ZX_RELATIVE_DISPATCH
  handled:;
#else
      default:
        zx_error("unknown instruction");
      }
#endif
  }
  zx_error("function has no return");
#undef frame
}

ZxValue zx_interpret(ZxRuntime *r, ZxValue closure, const ZxValue *args, size_t argc) {
  const uint32_t index = closure.heap->function;
#ifdef ZIRAN_GUEST_PROFILE
  ZxGuest *guest = r->guest_parent ? zx_guest_state(r) : NULL;
  if (guest) {
    zx_guest_hit(guest, index, 0);
  }
#endif
  /* Profiles count every entry and loop edge in the ordinary loop. */
  int repeats = 1;
#ifdef ZIRAN_GUEST_PROFILE
  repeats = !guest;
#endif
#ifdef ZIRAN_POSIX_RUNNER
  repeats = repeats && !zx_execution_profile;
#endif
  ZxSteps *plan = repeats ? zx_steps_earned(r, index, 1) : NULL;
#ifdef ZX_UNTAGGED
  ZxValue value;
  if (repeats && r->steps && index < r->steps->count && r->steps->sites[index].words &&
      zx_words_call(r, r->steps->sites[index].words, closure, args, argc, &value)) {
    return value;
  }
#endif
  const ZxFunction *function = &r->program.functions[index];
#ifdef ZX_RESUMABLE
  ZxStackChunk *stack;
  size_t used;
  ZxFrame *frame = zx_stack_record(r, sizeof *frame, &stack, &used);
#else
    ZxFrame own, *frame = &own;
#endif
  zx_enter_checked(r, frame, closure, args, argc, function);
#ifdef ZX_RESUMABLE
  frame->stack = stack;
  frame->stack_used = used;
#endif
  if (plan) {
    r->frame = frame;
    zx_steps_turn(r, plan);
    return zx_run_steps(r, frame, frame, plan, plan->steps, args, argc);
  }
  return interpret_from(r, frame, 0, repeats, args, argc);
}

#ifdef ZX_RESUMABLE
/* Goes on with FRAME, whose callee has returned VALUE, and with its callers in the same
   loop. */
ZxValue zx_interpret_on(ZxRuntime *r, ZxFrame *frame, ZxValue value) {
  ZxFrame *base = frame;
  ZxStep *s = frame->plan ? (ZxStep *)(uintptr_t)frame->at : NULL;
  const ZxInstruction *at = s ? s->code : frame->at;
  const uint32_t index = frame->closure.heap->function;
  const ZxInstruction *code = r->program.functions[index].code;
  *zx_frame_register(frame, at->args[0]) = value;
  r->depth++;
#ifdef ZX_LIVE_CODE
  if (ZX_EXISTS(ZX_PART_LIVE) &&
      zx_live_on(r, frame, index, (uint32_t)(at - code) + 1, &value)) {
    return value;
  }
#endif
  if (!s) {
    return interpret_from(r, frame, (uint32_t)(at - code) + 1, 1, frame->args,
                          frame->argc);
  }
  while (base->entered == ZX_ENTERED_STEP) {
    base = base->parent;
    r->depth++;
  }
  return zx_run_steps(r, base, frame, frame->plan, s + 1, frame->args, frame->argc);
}
#endif

#ifdef ZX_LIVE_CODE
ZxValue zx_interpret_rest(ZxRuntime *r, ZxFrame *frame, uint32_t pc,
                          const ZxValue *args, size_t argc) {
  /* Both the interpreter and the owner of the frame leave it. */
  size_t used = frame->stack->used;
  r->depth++;
  ZxFrame own = *frame;
  ZxValue result = interpret_from(r, &own, pc, 1, args, argc);
  r->frame = frame;
  frame->stack->used = used;
  return result;
}
#endif
#undef R
#undef S
#undef ZX_VALUES
#undef ZX_COUNT
#undef ZX_VALUE_COUNT
