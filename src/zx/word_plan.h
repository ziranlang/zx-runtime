/* A compact form for functions whose values have static portable types.
 *
 * The general steps keep every register as a tagged 16-byte value, so an i32 is
 * converted from and to a double at each use. The image already states the type of
 * every result. Here a register is eight raw bytes: an i32 or bool is a
 * zero-extended word, an i64 its bits, and an f32 or f64 the bits of a double.
 *
 * The writer follows constants, copies, addresses and comparisons through each
 * block and writes a step only when a value has to exist. An address becomes part
 * of its load or store and a comparison part of its branch. Loads, stores, calls
 * and failing operations keep their order and their source lines.
 *
 * Values of a dynamic type live in a second, tagged area of the frame under the
 * same register number, where the collector finds them. The few operations on them
 * run as ordinary instructions on that area. */

#define ZX_WORD_BINARY(X)                                                              \
  X(ADD, x + y)                                                                        \
  X(SUB, x - y)                                                                        \
  X(MUL, x *y)                                                                         \
  X(BAND, x &y)                                                                        \
  X(BOR, x | y)                                                                        \
  X(XOR, x ^ y)                                                                        \
  X(SHL, x << (y & WORD_SHIFT))                                                        \
  X(LSHR, x >> (y & WORD_SHIFT))

/* Predicates in portable order. SIGNED reads a word so. */
#define ZX_WORD_COMPARE(X)                                                             \
  X(0, x == y)                                                                         \
  X(1, x != y)                                                                         \
  X(2, SIGNED(x) < SIGNED(y))                                                          \
  X(3, SIGNED(x) <= SIGNED(y))                                                         \
  X(4, SIGNED(x) > SIGNED(y))                                                          \
  X(5, SIGNED(x) >= SIGNED(y))                                                         \
  X(6, x < y)                                                                          \
  X(7, x <= y)                                                                         \
  X(8, x > y)                                                                          \
  X(9, x >= y)

/* Load kinds in portable order: name, bytes, C type, register value. */
#define ZX_WORD_LOADS(X)                                                               \
  X(U8, 1, uint8_t, v)                                                                 \
  X(S8, 1, int8_t, (uint32_t)(int32_t)v)                                               \
  X(U16, 2, uint16_t, v)                                                               \
  X(S16, 2, int16_t, (uint32_t)(int32_t)v)                                             \
  X(I32, 4, uint32_t, v)                                                               \
  X(I64, 8, uint64_t, v)                                                               \
  X(F32, 4, float, word_bits(v))                                                       \
  X(F64, 8, uint64_t, v)

/* Store kinds in portable order. A pointer has eight bytes in memory. */
#define ZX_WORD_STORES(X)                                                              \
  X(I8, 1, uint8_t, (uint8_t)w)                                                        \
  X(I16, 2, uint16_t, (uint16_t)w)                                                     \
  X(I32, 4, uint32_t, (uint32_t)w)                                                     \
  X(I64, 8, uint64_t, w)                                                               \
  X(F32, 4, float, (float)word_double(w))                                              \
  X(F64, 8, uint64_t, w)                                                               \
  X(POINTER, 8, uint64_t, w)

#define ZX_WORD_CALLS_OF(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8)

/* clang-format off */
#define ZX_WORD_OPS(X)                                                                 \
  X(CONST) X(CONST64) X(MOVE) X(MOVE2) X(MOVE3) X(MOVE_JUMP) X(MOVE2_JUMP)             \
  X(CONST_JUMP) X(ADDK) X(ADDK_JUMP) X(SHLK_ADD) X(SCALE) X(SUM) X(RSUBK) X(ASHR)      \
  X(ASHRK) X(ASHR64) X(ASHRK64) X(SDIV) X(UDIV) X(SREM) X(UREM) X(WIDE) X(NEG64)       \
  X(TRUNC) X(SEXT) X(SIGNED_F64) X(WORD_F64) X(CONVERT) X(F64_ADD) X(F64_SUB)          \
  X(F64_MUL) X(F64_DIV) X(F64_NEG) X(F32_ADD) X(F32_SUB) X(F32_MUL) X(F32_DIV)         \
  X(F64_EQ) X(F64_NE) X(F64_LT) X(F64_LE) X(F64_GT) X(F64_GE) X(SELECT) X(JUMP)        \
  X(TURN) X(IF_FALSE) X(IF_TRUE) X(UNLESS_DYN) X(IF_DYN) X(UNLESS_GLOBAL)              \
  X(IF_GLOBAL) X(GLOBAL_WORD) X(GLOBAL_BITS) X(GLOBAL_DYN) X(SET_WORD) X(SET_BITS)     \
  X(COPY_DYN) X(CLEAR_DYN) X(LINE) X(ENTER) X(ENTERK) X(LEAVE) X(LEAVEK) X(MEMORY)     \
  X(MEMORY_VOID) X(ANY) X(CALLN) X(RETURN) X(RETURNK) X(RETURN_DYN) X(IF_LOADED_EQ)    \
  X(IF_LOADED_NE) X(IF_BYTE_EQ) X(IF_BYTE_NE)
/* clang-format on */

#define ZX_WORD_ENTRY(name) WORD_##name,

enum {
  ZX_WORD_OPS(ZX_WORD_ENTRY)

#define X(name, value)                                                                 \
  WORD_I32_##name, WORD_I32_##name##_K, WORD_I64_##name, WORD_I64_##name##_K,
      ZX_WORD_BINARY(X)
#undef X
#define X(name, value) WORD_IS_##name, WORD_IS_##name##_K,
          ZX_WORD_COMPARE(X)
#undef X
#define X(name, value) WORD_IF_##name, WORD_IF_##name##_K,
              ZX_WORD_COMPARE(X)
#undef X
#define X(name, value) WORD_IS64_##name, WORD_IS64_##name##_K,
                  ZX_WORD_COMPARE(X)
#undef X
#define X(name, value) WORD_IF64_##name, WORD_IF64_##name##_K,
                      ZX_WORD_COMPARE(X)
#undef X
#define X(name, ...) WORD_LOAD_##name, WORD_LOADX_##name,
                          ZX_WORD_LOADS(X)
#undef X
#define X(name, ...) WORD_STORE_##name, WORD_STOREX_##name, WORD_STOREK_##name,
                              ZX_WORD_STORES(X)
#undef X
#define X(count) WORD_CALL##count,
                                  ZX_WORD_CALLS_OF(X)
#undef X
                                      WORD_COUNT
};
#undef ZX_WORD_ENTRY

typedef struct {
  /* The operation while the plan is written, then the distance to its handler. */
  int32_t go;
  uint16_t a, b;

  union {
    struct {
      uint16_t c, d;
    };

    /* A distance in steps, or a call's place in the table of functions. */
    int32_t t;
  };

  union {
    uint32_t k;

    struct {
      uint16_t e, f;
    };
  };
} ZxWordStep;

_Static_assert(sizeof(ZxWordStep) == 16, "a word step has sixteen bytes");

/* The operands of a call or the 64-bit literal of the step before. */
typedef union {
  ZxWordStep step;
  uint16_t registers[8];
  uint64_t bits;
} ZxWordMore;

typedef struct {
  uint32_t reg;
  uint32_t type;
} ZxWordBox;

/* A loop that a call already in progress can continue in: the instruction and the
   step where it begins, and the registers it reads as a run of boxes. */
typedef struct {
  uint32_t pc, step, first, count;
  const void *code; /* The machine code of the step. */
} ZxWordLoop;

static inline uint64_t word_bits(double value) {
  uint64_t bits;
  memcpy(&bits, &value, sizeof bits);
  return bits;
}

struct ZxWords {
  uint64_t turns;
  /* Bytes that a frame needs after its caller's. */
  uint32_t bytes;
  /* Tagged registers, or zero when no value of the function is dynamic. */
  uint32_t boxed;
  /* Raw registers, a multiple of two, and the values of both areas together. */
  uint32_t registers, units;
  uint32_t function, arity, count, loop_count;
  uint8_t result;
  /* Machine code, if the host allows it: for calls from such code, and behind the part
     that prepares the frame. */
  const void *entry, *start;
  unsigned char *parameters; /* Portable types. */
  ZxHeap *closure;
  uint32_t *lines; /* The source line of each step. */
  ZxWordBox *boxes;
  ZxWordLoop *loops;
  /* The steps also hold 64-bit literals and are followed by ZxWordLoop. */
  ZxWordStep steps[];
};

/* A frame starts with its record and its raw registers follow. The runtime sees
   FRAME only once it is linked. */
typedef struct ZxWordFrame ZxWordFrame;

struct ZxWordFrame {
  ZxFrame frame;
  uint64_t *caller;
  const ZxWords *plan;
  const ZxWordStep *at;
  uint64_t linked;
};

enum {
  WORD_HEAD = (sizeof(ZxWordFrame) + 15) / 16 * 16,
  WORD_NONE = UINT32_MAX,
  /* The line of a step that ways with different lines lead to. The frame has it. */
  WORD_LINE_KEPT = UINT32_MAX,
  /* Registers beyond this go to the general steps. */
  WORD_REGISTERS = 4096,
  WORD_DYNAMIC = ZX01_DYN
};

typedef enum { WORD_REG, WORD_VALUE, WORD_ADDRESS, WORD_TEST } WordKind;

/* A value that no step has written yet. Registers named here are read from the
   frame as it is when the value is needed. */
typedef struct {
  uint8_t kind, predicate, wide, literal, dies;
  uint32_t base, index, scale;
  uint64_t bits; /* The constant, the offset or the right side of a test. */
} WordPending;

/* A register that holds what memory has at an address. */
typedef struct {
  WordPending at;
  uint32_t reg, kind;
} WordHeld;

typedef struct {
  uint32_t first, end;
} WordBlock;

/* A block to write later, with the values that its only way in leaves unwritten. */
typedef struct {
  uint32_t block, label, line, count, fixed, held;
  uint8_t *types;
  uint32_t *regs; /* Those with a value, then constants that have a register. */
  WordPending *values;
  WordHeld loads[];
} WordLater;

enum { WORD_HELD = 12 };

typedef struct {
  const ZxProgram *p;
  const ZxFunction *f;
  ZxWords *plan;
  WordHeld held[WORD_HELD];
  uint32_t held_count, held_next;
  const WordBlock *blocks;
  const uint32_t *block_of;
  const uint64_t *live;
  uint8_t **entry;
  uint8_t *shared, *top, *done, *asked, *keeps;
  uint32_t *line_at; /* The source line in which each block begins. */
  WordLater **later;
  uint32_t later_count, later_capacity, labels, label_capacity, block_count;
  uint32_t capacity, barrier, line, registers, spare;
  WordPending *pending;
  uint32_t *refs, *active, *position, active_count;
  uint8_t *busy;
  /* Registers with one constant for the whole function. */
  uint8_t *fixed;
  uint64_t *fixed_bits;
  uint32_t *made, block;
  /* Liveness: one set per block, then the operands that die at each instruction. */
  uint64_t *dies;
  uint8_t *dead;
  uint8_t *types;  /* The type each register holds now. */
  uint32_t *label; /* Instruction to step, filled per block. */
  ZxWordBox *boxes;
  uint32_t box_count, box_capacity;
  int mixed, tags, failed;
} WordWriter;

/* The portable type of each instruction's result, which the reader keeps. */
static const unsigned char *word_results(const ZxFunction *f) {
  return (const unsigned char *)(f->code + f->length);
}

/* The type that instruction PC writes, where registers hold TYPES. The reader leaves
   the copies it adds itself untyped: such a copy has the type of its source. */
static uint8_t word_written(const ZxFunction *f, uint32_t pc, const uint8_t *types) {
  uint8_t type = word_results(f)[pc];
  return !type && f->code[pc].op == ZX_OP_MOVE ? types[f->code[pc].args[1]] : type;
}

static uint32_t word_type_of_parameter(const ZxFunction *f, uint32_t i) {
  if (f->signature) {
    return f->signature[i];
  }
  return f->parameters[i] == (unsigned char)ZX_NUMBER    ? ZX01_F64
         : f->parameters[i] == (unsigned char)ZX_BOOLEAN ? ZX01_BOOL
                                                         : ZX01_DYN;
}

static uint32_t word_type_of_result(const ZxFunction *f) {
  if (f->signature) {
    return f->signature[f->arity];
  }
  return f->result == (unsigned char)ZX_VOID      ? ZX01_VOID
         : f->result == (unsigned char)ZX_NUMBER  ? ZX01_F64
         : f->result == (unsigned char)ZX_BOOLEAN ? ZX01_BOOL
                                                  : ZX01_DYN;
}

static ZxWordStep *word_add(WordWriter *w, uint32_t op, uint32_t a, uint32_t b,
                            uint32_t c, uint32_t d, uint32_t k) {
  if (w->plan->count + 4 > w->capacity) {
    w->capacity *= 2;
    ZxWords *plan = realloc(w->plan, sizeof *plan + w->capacity * sizeof *plan->steps);
    uint32_t *lines =
        plan ? realloc(plan->lines, w->capacity * sizeof *plan->lines) : NULL;
    if (!plan || !lines) {
      zx_error("out of memory");
    }
    plan->lines = lines;
    w->plan = plan;
  }
  if (a > UINT16_MAX || b > UINT16_MAX || c > UINT16_MAX || d > UINT16_MAX) {
    w->failed = 1;
  }
  ZxWordStep *s = &w->plan->steps[w->plan->count];
  w->plan->lines[w->plan->count++] = w->line;
  *s = (ZxWordStep){.go = (int32_t)op,
                    .a = (uint16_t)a,
                    .b = (uint16_t)b,
                    .c = (uint16_t)c,
                    .d = (uint16_t)d,
                    .k = k};
  return s;
}

static ZxWordStep *word_last(WordWriter *w) {
  return w->plan->count > w->barrier ? &w->plan->steps[w->plan->count - 1] : NULL;
}

static void word_move(WordWriter *w, uint32_t to, uint32_t from) {
  if (to == from) {
    return;
  }
  ZxWordStep *last = word_last(w);
  if (last && last->go == WORD_MOVE && to <= UINT16_MAX) {
    last->go = WORD_MOVE2;
    last->c = (uint16_t)to;
    last->d = (uint16_t)from;
  } else if (last && last->go == WORD_MOVE2 && to <= UINT16_MAX) {
    last->go = WORD_MOVE3;
    last->e = (uint16_t)to;
    last->f = (uint16_t)from;
  } else {
    word_add(w, WORD_MOVE, to, from, 0, 0, 0);
  }
}

static void word_literal(WordWriter *w, uint32_t to, uint64_t bits) {
  if (bits <= UINT32_MAX) {
    word_add(w, WORD_CONST, to, 0, 0, 0, (uint32_t)bits);
  } else {
    word_add(w, WORD_CONST64, to, 0, 0, 0, 0);
    ZxWordMore more = {.bits = bits};
    ZxWordStep *next = word_add(w, 0, 0, 0, 0, 0, 0);
    *next = more.step;
    w->barrier = w->plan->count; /* Data, not a step to merge with. */
  }
}

static void word_refs(WordWriter *w, const WordPending *v, int change) {
  if (v->kind == WORD_ADDRESS || v->kind == WORD_TEST) {
    if (v->base != WORD_NONE) {
      w->refs[v->base] += (uint32_t)change;
    }
    if (v->index != WORD_NONE) {
      w->refs[v->index] += (uint32_t)change;
    }
  }
}

static void word_drop(WordWriter *w, uint32_t reg) {
  WordPending *v = &w->pending[reg];
  if (v->kind == WORD_REG) {
    return;
  }
  word_refs(w, v, -1);
  v->kind = WORD_REG;
  uint32_t at = w->position[reg], last = w->active[--w->active_count];
  w->active[at] = last;
  w->position[last] = at;
}

static void word_define(WordWriter *w, uint32_t reg, WordPending v) {
  word_refs(w, &v, 1); /* The new value may read what the old one names. */
  word_drop(w, reg);
  w->pending[reg] = v;
  w->position[reg] = w->active_count;
  w->active[w->active_count++] = reg;
}

static void word_forget_load(WordWriter *w, uint32_t i) {
  w->held[i] = w->held[--w->held_count];
}

/* REG gets another value. */
static void word_forget(WordWriter *w, uint32_t reg) {
  for (uint32_t i = w->held_count; i-- > 0;) {
    const WordHeld *h = &w->held[i];
    if (h->reg == reg || h->at.base == reg || h->at.index == reg) {
      word_forget_load(w, i);
    }
  }
}

static void word_hold(WordWriter *w, const WordPending *at, uint32_t kind,
                      uint32_t reg) {
  if (reg == at->base || reg == at->index) {
    return;
  }
  uint32_t i = w->held_count;
  if (i == WORD_HELD) {
    i = w->held_next++ % WORD_HELD;
  } else {
    w->held_count++;
  }
  w->held[i] = (WordHeld){.at = *at, .kind = kind, .reg = reg};
}

static int word_reads(const WordPending *v, uint32_t reg) {
  return (v->kind == WORD_ADDRESS || v->kind == WORD_TEST) &&
         (v->base == reg || v->index == reg);
}

static void word_make(WordWriter *w, uint32_t to, const WordPending *v) {
  if (v->kind == WORD_VALUE) {
    word_literal(w, to, v->bits);
  } else if (v->kind == WORD_TEST) {
    uint32_t op = (v->wide ? WORD_IS64_0 : WORD_IS_0) + 2 * v->predicate + v->literal;
    word_add(w, op, to, v->base, v->literal ? 0 : v->index, 0, (uint32_t)v->bits);
  } else {
    uint32_t offset = (uint32_t)v->bits;
    if (v->index == WORD_NONE) {
      if (offset) {
        word_add(w, WORD_ADDK, to, v->base, 0, 0, offset);
      } else {
        word_move(w, to, v->base);
      }
    } else if (v->base == WORD_NONE) {
      word_add(w, WORD_SCALE, to, 0, v->index, v->scale, offset);
    } else if (v->scale == 1 && !offset) {
      word_add(w, WORD_I32_ADD, to, v->base, v->index, 0, 0);
    } else if (!offset && !(v->scale & (v->scale - 1))) {
      word_add(w, WORD_SHLK_ADD, to, v->base, v->index,
               (uint32_t)__builtin_ctz(v->scale), 0);
    } else {
      word_add(w, WORD_SUM, to, v->base, v->index, v->scale, offset);
    }
  }
}

static void word_force(WordWriter *w, uint32_t reg);

/* Before REG is written, every other value that still reads it gets its own
   register. Registers in SKIP read it in the very step that writes it. */
static void word_clobber(WordWriter *w, uint32_t reg, const uint32_t *skip,
                         uint32_t skipped) {
  word_forget(w, reg);
  for (uint32_t i = 0; w->refs[reg] && i < w->active_count;) {
    uint32_t other = w->active[i];
    WordPending *v = &w->pending[other];
    int keep = other == reg || !word_reads(v, reg);
    for (uint32_t j = 0; !keep && j < skipped; j++) {
      keep = skip[j] == other;
    }
    if (keep) {
      i++;
      continue;
    }
    if (w->busy[other]) {
      /* Two registers trade places. Move one out of the way. */
      uint32_t spare = w->registers + w->spare++;
      if (w->spare > 64) {
        w->failed = 1;
        w->spare = 0;
        return;
      }
      word_move(w, spare, reg);
      word_refs(w, v, -1);
      v->base = v->base == reg ? spare : v->base;
      v->index = v->index == reg ? spare : v->index;
      word_refs(w, v, 1);
    } else {
      word_force(w, other);
    }
    i = 0;
  }
}

/* Writes the value of REG into the frame. */
static void word_force(WordWriter *w, uint32_t reg) {
  if (w->pending[reg].kind == WORD_REG) {
    return;
  }
  w->busy[reg] = 1;
  word_clobber(w, reg, NULL, 0);
  w->busy[reg] = 0;
  WordPending v = w->pending[reg];
  word_drop(w, reg);
  word_make(w, reg, &v);
}

static int word_constant(const WordWriter *w, uint32_t reg, uint64_t *bits) {
  const WordPending *v = &w->pending[reg];
  if (v->kind == WORD_VALUE) {
    *bits = v->bits;
    return 1;
  }
  if (v->kind == WORD_REG && w->fixed[reg]) {
    *bits = w->fixed_bits[reg];
    return 1;
  }
  return 0;
}

static int word_is_copy(const WordPending *v) {
  return v->kind == WORD_ADDRESS && v->index == WORD_NONE && !v->bits;
}

/* The value of REG can be read from one register from here on. */
static void word_need(WordWriter *w, uint32_t reg) {
  const WordPending *v = &w->pending[reg];
  if (v->kind == WORD_REG) {
    if (w->fixed[reg] && w->made[reg] != w->block) {
      w->made[reg] = w->block;
      word_literal(w, reg, w->fixed_bits[reg]);
    }
  } else if (!word_is_copy(v)) {
    word_force(w, reg);
  }
}

static uint32_t word_place(const WordWriter *w, uint32_t reg) {
  const WordPending *v = &w->pending[reg];
  return v->kind == WORD_REG ? reg : v->base;
}

static WordPending word_copy_of(const WordWriter *w, uint32_t reg) {
  uint64_t bits;
  if (word_constant(w, reg, &bits)) {
    return (WordPending){.kind = WORD_VALUE, .bits = bits};
  }
  WordPending v = w->pending[reg];
  if (v.kind == WORD_REG) {
    v = (WordPending){
        .kind = WORD_ADDRESS, .base = reg, .index = WORD_NONE, .scale = 1};
  }
  v.dies = 0;
  return v;
}

/* The sum of two words as one address: at most one plain and one scaled register. */
static int word_sum(WordPending x, WordPending y, WordPending *out) {
  if (x.kind == WORD_TEST || y.kind == WORD_TEST) {
    return 0;
  }
  uint32_t reg[4], scale[4], n = 0;
  const WordPending *parts[] = {&x, &y};
  for (int i = 0; i < 2; i++) {
    if (parts[i]->kind == WORD_ADDRESS) {
      if (parts[i]->base != WORD_NONE) {
        reg[n] = parts[i]->base;
        scale[n++] = 1;
      }
      if (parts[i]->index != WORD_NONE) {
        reg[n] = parts[i]->index;
        scale[n++] = parts[i]->scale;
      }
    }
  }
  if (n > 2 || (n == 2 && scale[0] != 1 && scale[1] != 1)) {
    return 0;
  }
  *out = (WordPending){.kind = n ? WORD_ADDRESS : WORD_VALUE,
                       .base = WORD_NONE,
                       .index = WORD_NONE,
                       .scale = 1,
                       .bits = (uint32_t)(x.bits + y.bits)};
  for (uint32_t i = 0; i < n; i++) {
    if (scale[i] == 1 && out->base == WORD_NONE) {
      out->base = reg[i];
    } else {
      out->index = reg[i];
      out->scale = scale[i];
    }
  }
  return 1;
}

static int word_scaled(WordPending x, uint32_t factor, WordPending *out) {
  if (x.kind == WORD_TEST || x.kind == WORD_VALUE || !factor) {
    return 0;
  }
  if (x.base != WORD_NONE && x.index != WORD_NONE) {
    return 0;
  }
  uint64_t scale = (uint64_t)factor * (x.index != WORD_NONE ? x.scale : 1);
  if (scale > UINT16_MAX) {
    return 0;
  }
  *out = (WordPending){.kind = WORD_ADDRESS,
                       .base = scale == 1 ? x.base : WORD_NONE,
                       .index = scale == 1             ? WORD_NONE
                                : x.index != WORD_NONE ? x.index
                                                       : x.base,
                       .scale = (uint32_t)scale,
                       .bits = (uint32_t)(x.bits * factor)};
  return 1;
}

/* What one instruction reads and writes, and which of its operands end there. */
typedef struct {
  const ZxInstruction *code;
  TidyShape shape;
  uint64_t dies;
  uint32_t pc, target;
  uint8_t type, dead;
} WordInstruction;

static int word_dies(const WordInstruction *in, uint32_t operand) {
  return operand < 64 && (in->dies >> operand & 1);
}

/* Starts a step that writes REG: whoever still reads its old value goes first. */
static void word_begin(WordWriter *w, const WordInstruction *in, uint32_t reg) {
  uint32_t skip[8], n = 0;
  for (uint32_t j = in->shape.first; j < in->shape.end && n < 8; j++) {
    if (word_dies(in, j)) {
      skip[n++] = in->code->args[j];
    }
  }
  word_clobber(w, reg, skip, n);
}

/* The step has written REG. */
static void word_wrote(WordWriter *w, uint32_t reg) {
  word_drop(w, reg);
}

/* The address operand of a load or store as base, index, scale and offset. */
static WordPending word_address(WordWriter *w, uint32_t reg) {
  WordPending v = word_copy_of(w, reg);
  if (v.kind != WORD_ADDRESS || v.base == WORD_NONE) {
    word_need(w, reg);
    v = word_copy_of(w, reg);
    if (v.kind != WORD_ADDRESS) { /* A constant address that now has a register. */
      v = (WordPending){
          .kind = WORD_ADDRESS, .base = reg, .index = WORD_NONE, .scale = 1};
    }
  }
  return v;
}

static int word_holds(uint32_t predicate, uint32_t x, uint32_t y) {
  switch (predicate) {
#define SIGNED(value) ((int32_t)(value))
#define X(name, value)                                                                 \
  case name:                                                                           \
    return value;
    ZX_WORD_COMPARE(X)
#undef X
#undef SIGNED
  default:
    return 0;
  }
}

static const uint8_t word_opposite[] = {1, 0, 5, 4, 3, 2, 9, 8, 7, 6};

/* The test V, or its opposite. */
static WordPending word_when(WordPending v, int same) {
  v.predicate = same ? v.predicate : word_opposite[v.predicate];
  return v;
}

static void word_test(WordWriter *w, const WordInstruction *in, uint32_t predicate,
                      uint32_t x, uint32_t y, int wide) {
  static const uint8_t swapped[] = {0, 1, 4, 5, 2, 3, 8, 9, 6, 7};
  uint64_t bits, other;
  int dies = word_dies(in, 3), literal = 0;
  if (!wide && word_constant(w, x, &bits) && word_constant(w, y, &other)) {
    int holds = word_holds(predicate, (uint32_t)bits, (uint32_t)other);
    word_define(w, in->target,
                (WordPending){.kind = WORD_VALUE, .bits = (uint64_t)holds});
    return;
  }
  if (!wide && predicate < 2 && w->pending[x].kind == WORD_TEST &&
      word_constant(w, y, &bits) && bits < 2) {
    word_define(w, in->target,
                word_when(w->pending[x], (predicate == 0) == (bits == 1)));
    return;
  }
#define FITS(value) (wide ? (int64_t)(value) == (int32_t)(uint32_t)(value) : 1)
  if (word_constant(w, y, &bits) && FITS(bits)) {
    literal = 1;
  } else if (word_constant(w, x, &bits) && FITS(bits)) {
    uint32_t swap = x;
    x = y;
    y = swap;
    predicate = swapped[predicate];
    dies = word_dies(in, 4);
    literal = 1;
  }
#undef FITS
  word_need(w, x);
  if (!literal) {
    word_need(w, y);
    word_need(w, x); /* Writing Y may have needed the register X was read from. */
  }
  WordPending v = {.kind = WORD_TEST,
                   .predicate = (uint8_t)predicate,
                   .wide = (uint8_t)wide,
                   .literal = (uint8_t)literal,
                   .base = word_place(w, x),
                   .index = literal ? WORD_NONE : word_place(w, y),
                   .bits = literal ? bits : 0};
  v.dies = dies && v.base == x;
  word_define(w, in->target, v);
}

/* A step with two register operands. */
static void word_pair(WordWriter *w, const WordInstruction *in, uint32_t op, uint32_t x,
                      uint32_t y, uint32_t d, uint32_t k) {
  word_begin(w, in, in->target);
  word_need(w, x);
  word_need(w, y);
  word_need(w, x);
  word_add(w, op, in->target, word_place(w, x), word_place(w, y), d, k);
  word_wrote(w, in->target);
}

static void word_single(WordWriter *w, const WordInstruction *in, uint32_t op,
                        uint32_t x, uint32_t k) {
  word_begin(w, in, in->target);
  word_need(w, x);
  word_add(w, op, in->target, word_place(w, x), 0, 0, k);
  word_wrote(w, in->target);
}

static int word_binary_op(uint32_t op) {
  switch (op) {
#define X(name, value)                                                                 \
  case ZX01_##name:                                                                    \
    return WORD_I32_##name;
    ZX_WORD_BINARY(X)
#undef X
  default:
    return -1;
  }
}

static void word_i32(WordWriter *w, const WordInstruction *in, uint32_t op, uint32_t x,
                     uint32_t y) {
  uint64_t a = 0, b = 0;
  int left = word_constant(w, x, &a), right = word_constant(w, y, &b);
  WordPending out;
  if (op == ZX01_ADD && word_sum(word_copy_of(w, x), word_copy_of(w, y), &out)) {
    word_define(w, in->target, out);
    return;
  }
  if (op == ZX01_SUB && right) {
    WordPending minus = {.kind = WORD_VALUE, .bits = 0u - (uint32_t)b};
    if (word_sum(word_copy_of(w, x), minus, &out)) {
      word_define(w, in->target, out);
      return;
    }
  }
  if ((op == ZX01_MUL && right && word_scaled(word_copy_of(w, x), (uint32_t)b, &out)) ||
      (op == ZX01_MUL && left && word_scaled(word_copy_of(w, y), (uint32_t)a, &out)) ||
      (op == ZX01_SHL && right &&
       word_scaled(word_copy_of(w, x), UINT32_C(1) << (b & 31), &out))) {
    word_define(w, in->target, out);
    return;
  }
  if (op == ZX01_SUB && left) {
    word_single(w, in, WORD_RSUBK, y, (uint32_t)a);
    return;
  }
  if (left && !right &&
      (op == ZX01_MUL || op == ZX01_BAND || op == ZX01_BOR || op == ZX01_XOR)) {
    uint32_t swap = x;
    x = y;
    y = swap;
    b = a;
    right = 1;
  }
  if (op == ZX01_ASHR) {
    if (right) {
      word_single(w, in, WORD_ASHRK, x, (uint32_t)b & 31);
    } else {
      word_pair(w, in, WORD_ASHR, x, y, 0, 0);
    }
    return;
  }
  uint32_t step = (uint32_t)word_binary_op(op);
  if (right) {
    word_single(w, in, step + 1, x, (uint32_t)b);
  } else {
    word_pair(w, in, step, x, y, 0, 0);
  }
}

static void word_i64(WordWriter *w, const WordInstruction *in, uint32_t op, uint32_t x,
                     uint32_t y) {
  uint64_t b;
  int right = word_constant(w, y, &b) && (int64_t)b == (int32_t)(uint32_t)b;
  if (op == ZX01_ASHR) {
    if (right) {
      word_single(w, in, WORD_ASHRK64, x, (uint32_t)b & 63);
    } else {
      word_pair(w, in, WORD_ASHR64, x, y, 0, 0);
    }
    return;
  }
  int step = word_binary_op(op);
  if (step < 0) {
    word_pair(w, in, op == ZX01_NEG ? WORD_NEG64 : WORD_WIDE, x, y, op, 0);
  } else if (right) {
    word_single(w, in, (uint32_t)step + 3, x, (uint32_t)b);
  } else {
    word_pair(w, in, (uint32_t)step + 2, x, y, 0, 0);
  }
}

static void word_box(WordWriter *w, uint32_t reg, uint32_t type) {
  if (w->box_count == w->box_capacity) {
    w->box_capacity = w->box_capacity ? 2 * w->box_capacity : 16;
    w->boxes = realloc(w->boxes, w->box_capacity * sizeof *w->boxes);
    if (!w->boxes) {
      zx_error("out of memory");
    }
  }
  w->boxes[w->box_count++] = (ZxWordBox){reg, type};
}

/* Runs the instruction itself on tagged copies of its operands. */
static void word_any(WordWriter *w, const WordInstruction *in) {
  w->held_count = 0;
  const uint32_t *a = in->code->args;
  int writes = in->target != TIDY_NONE && in->type && in->type < WORD_DYNAMIC;
  if (!in->shape.known || !w->tags) {
    w->failed = 1;
    return;
  }
  if (writes) {
    word_begin(w, in, in->target);
  }
  uint32_t first = w->box_count;
  for (uint32_t j = in->shape.first; j < in->shape.end; j++) {
    if (j != in->shape.skip && w->types[a[j]] < WORD_DYNAMIC) {
      /* The tagged copy keeps the register's number, so the value has to be in
         the register itself. */
      word_need(w, a[j]);
      if (w->pending[a[j]].kind != WORD_REG) {
        word_force(w, a[j]);
      }
      word_box(w, a[j], w->types[a[j]]);
    }
  }
  if (in->shape.extra >= 0) {
    w->failed = 1;
  }
  uint32_t boxes = w->box_count - first;
  /* The instruction follows its boxes, so that kept code needs no decoded body. */
  word_box(w, in->code->op, in->code->count);
  for (uint32_t j = 0; j < in->code->count; j += 2) {
    word_box(w, a[j], j + 1 < in->code->count ? a[j + 1] : 0);
  }
  word_add(w, WORD_ANY, in->target == TIDY_NONE ? 0 : in->target, boxes,
           writes ? in->type : 0, 0, in->pc);
  ZxWordStep *more = word_add(w, 0, 0, 0, 0, 0, first);
  (void)more;
  w->barrier = w->plan->count;
  if (writes) {
    word_wrote(w, in->target);
  }
}

static void word_call(WordWriter *w, const WordInstruction *in) {
  const uint32_t *a = in->code->args;
  const ZxFunction *callee = &w->p->functions[a[1]];
  uint32_t n = in->code->count - 2, result = word_type_of_result(callee);
  int plain = n == callee->arity && callee->result != ZX_RESULT_ASYNC &&
              callee->result != ZX_RESULT_PACK && n <= 32 && result == in->type;
  for (uint32_t i = 0; plain && i < n; i++) {
    plain = (word_type_of_parameter(callee, i) < WORD_DYNAMIC) ==
            (w->types[a[i + 2]] < WORD_DYNAMIC);
  }
  if (!plain) {
    word_any(w, in);
    return;
  }
  w->held_count = 0;
  word_begin(w, in, in->target);
  /* Constants and sums go straight to the callee's register. Everything else is
     copied by the call. */
  for (uint32_t i = 0; i < n; i++) {
    uint64_t bits;
    WordPending *v = &w->pending[a[i + 2]];
    if (w->types[a[i + 2]] >= WORD_DYNAMIC) {
      continue;
    }
    if (!word_constant(w, a[i + 2], &bits) && v->kind == WORD_TEST) {
      word_need(w, a[i + 2]);
    }
  }
  uint16_t from[32];
  uint32_t out = WORD_NONE;
  w->plan->boxed |= result >= WORD_DYNAMIC;
  /* The distance is known once every register is, so mark such operands. */
  for (uint32_t i = 0; i < n; i++) {
    if (w->types[a[i + 2]] >= WORD_DYNAMIC) {
      /* The call copies it from the tagged area. */
      from[i] = (uint16_t)a[i + 2];
      continue;
    }
    WordPending v = word_copy_of(w, a[i + 2]);
    if (v.kind == WORD_ADDRESS && word_is_copy(&v)) {
      from[i] = (uint16_t)v.base;
      continue;
    }
    uint32_t to = w->registers + 64 + WORD_HEAD / 8 + i;
    out = to;
    ZxWordStep *last = word_last(w);
    uint32_t barrier = w->barrier;
    if (last) {
      w->barrier = w->plan->count;
    }
    word_make(w, to, &v);
    if (w->barrier == w->plan->count && last && v.bits <= UINT32_MAX) {
      w->barrier = barrier;
    }
    from[i] = (uint16_t)to;
  }
  (void)out;
  uint32_t slots = 1 + (n + 7) / 8;
  uint32_t op = n <= 8 ? WORD_CALL0 + n : (uint32_t)WORD_CALLN;
  ZxWordStep *s = word_add(w, op, in->target, slots, 0, 0, 0);
  s->t = (int32_t)a[1];
  for (uint32_t i = 0; i < n; i += 8) {
    ZxWordMore more = {.bits = 0};
    memset(&more, 0, sizeof more);
    memcpy(more.registers, from + i, (n - i < 8 ? n - i : 8) * sizeof *from);
    ZxWordStep *next = word_add(w, 0, 0, 0, 0, 0, 0);
    *next = more.step;
  }
  w->barrier = w->plan->count;
  if (result < WORD_DYNAMIC) {
    word_wrote(w, in->target);
  }
}

static const uint8_t word_load_width[] = {1, 1, 2, 2, 4, 8, 4, 8, 4};

static void word_load(WordWriter *w, const WordInstruction *in) {
  const uint32_t *a = in->code->args;
  uint32_t kind = a[1] == ZX_LOAD_POINTER ? (uint32_t)ZX_LOAD_I32 : a[1];
  if (kind >= ZX_LOAD_POINTER) {
    word_any(w, in);
    return;
  }
  WordPending seen = word_copy_of(w, a[2]);
  for (uint32_t i = 0; i < w->held_count; i++) {
    const WordHeld *h = &w->held[i];
    if (h->kind == kind && seen.kind == WORD_ADDRESS && h->at.base == seen.base &&
        h->at.index == seen.index && h->at.scale == seen.scale &&
        h->at.bits == seen.bits) {
      if (h->reg != a[0]) {
        word_define(
            w, a[0],
            (WordPending){
                .kind = WORD_ADDRESS, .base = h->reg, .index = WORD_NONE, .scale = 1});
      } else {
        word_drop(w, a[0]);
      }
      return;
    }
  }
  word_begin(w, in, a[0]);
  WordPending v = word_address(w, a[2]);
  uint32_t op = WORD_LOAD_U8 + 2 * kind;
  if (v.index != WORD_NONE) {
    word_add(w, op + 1, a[0], v.base, v.index, v.scale, (uint32_t)v.bits);
  } else {
    word_add(w, op, a[0], v.base, 0, 0, (uint32_t)v.bits);
  }
  word_wrote(w, a[0]);
  word_hold(w, &v, kind, a[0]);
}

static const uint8_t word_store_width[] = {1, 2, 4, 8, 4, 8, 8};

/* Forgets what a store of BYTES at an address may change. */
static void word_stored(WordWriter *w, const WordPending *v, uint32_t bytes) {
  for (uint32_t i = w->held_count; i-- > 0;) {
    const WordHeld *h = &w->held[i];
    uint32_t below = (uint32_t)(v->bits - h->at.bits),
             above = (uint32_t)(h->at.bits - v->bits);
    if (h->at.base != v->base || h->at.index != v->index || h->at.scale != v->scale ||
        (below < word_load_width[h->kind] || above < bytes)) {
      word_forget_load(w, i);
    }
  }
}

static void word_store(WordWriter *w, const WordInstruction *in) {
  const uint32_t *a = in->code->args;
  uint64_t bits;
  if (a[0] >= ZX_STORE_VALUE || a[0] >= ZX_STORE_KINDS) {
    word_any(w, in);
    return;
  }
  uint32_t op = WORD_STORE_I8 + 3 * a[0];
  int constant = word_constant(w, a[2], &bits) && bits <= UINT32_MAX;
  if (!constant) {
    word_need(w, a[2]);
  }
  WordPending v = word_address(w, a[1]);
  word_stored(w, &v, word_store_width[a[0]]);
  if (constant && v.index == WORD_NONE && (uint32_t)v.bits <= UINT16_MAX) {
    word_add(w, op + 2, v.base, (uint32_t)v.bits, 0, 0, (uint32_t)bits);
    return;
  }
  word_need(w, a[2]);
  v = word_address(w, a[1]);
  word_stored(w, &v, word_store_width[a[0]]);
  uint32_t value = word_place(w, a[2]);
  if (v.index != WORD_NONE) {
    word_add(w, op + 1, v.base, value, v.index, v.scale, (uint32_t)v.bits);
  } else {
    word_add(w, op, v.base, value, 0, 0, (uint32_t)v.bits);
  }
  if (a[0] == ZX_STORE_I32 || a[0] == ZX_STORE_POINTER) {
    word_hold(w, &v, ZX_LOAD_I32, value);
  } else if (a[0] == ZX_STORE_I64) {
    word_hold(w, &v, ZX_LOAD_I64, value);
  }
}

static void word_memory(WordWriter *w, const WordInstruction *in) {
  w->held_count = 0;
  const uint32_t *a = in->code->args;
  uint64_t bits;
  uint32_t op = a[1];
  if (op == ZX_MEMORY_ENTER) {
    if (word_constant(w, a[2], &bits)) {
      word_begin(w, in, a[0]);
      word_add(w, WORD_ENTERK, a[0], 0, 0, 0, (uint32_t)bits);
      word_wrote(w, a[0]);
    } else {
      word_single(w, in, WORD_ENTER, a[2], 0);
    }
    return;
  }
  if (op == ZX_MEMORY_LEAVE) {
    if (word_constant(w, a[2], &bits)) {
      word_add(w, WORD_LEAVEK, 0, 0, 0, 0, (uint32_t)bits);
    } else {
      word_need(w, a[2]);
      word_add(w, WORD_LEAVE, 0, word_place(w, a[2]), 0, 0, 0);
    }
    return;
  }
  if (!zx_memory_plain(op)) {
    word_any(w, in);
    return;
  }
  uint32_t types[3], result = 0;
  zx01_memory_shape(op, types, &result);
  if (result) {
    word_begin(w, in, a[0]);
  }
  for (int round = 0; round < 2; round++) {
    for (uint32_t j = 2; j < 5; j++) {
      word_need(w, a[j]);
    }
  }
  word_add(w, result ? WORD_MEMORY : WORD_MEMORY_VOID, a[0], word_place(w, a[2]),
           word_place(w, a[3]), word_place(w, a[4]), op);
  if (result) {
    word_wrote(w, a[0]);
  }
}

/* The raw form of a constant, or zero when the instruction is none. */
static int word_constant_of(const ZxInstruction *code, uint32_t type, uint64_t *bits) {
  const uint32_t *a = code->args;
  if (code->op == ZX_OP_NUMBER) {
    double value = tidy_number(a + 1);
    *bits = type == ZX01_I32 ? (uint32_t)value : word_bits(value);
    return type == ZX01_I32 || type == ZX01_F64 || type == ZX01_F32;
  }
  if (code->op == ZX_OP_TYPED_CONST) {
    ZxValue value = zx_typed_const(a[1], a[2], a[3]);
    *bits = a[1] == ZX01_I32    ? (uint32_t)value.number
            : a[1] == ZX01_I64  ? value.word
            : a[1] == ZX01_BOOL ? value.number != 0
                                : word_bits(value.number);
    return type == a[1];
  }
  if (code->op == ZX_OP_BOOLEAN && type == ZX01_BOOL) {
    *bits = a[1] != 0;
    return 1;
  }
  return 0;
}

/* Writes the steps of one instruction inside a block. */
static void word_instruction(WordWriter *w, const WordInstruction *in) {
  const ZxInstruction *code = in->code;
  const uint32_t *a = code->args;
  uint32_t type = in->type, x, y;
  uint64_t bits;
  /* A value of a scalar type can still be in its tagged form, when the image
     only proved what a dynamic value holds. A call passes both forms. */
  if (w->mixed && in->shape.known && code->op != ZX_OP_DIRECT) {
    for (uint32_t j = in->shape.first; j < in->shape.end; j++) {
      if (j != in->shape.skip && w->types[a[j]] >= WORD_DYNAMIC) {
        if (code->op == ZX_OP_MOVE && type >= WORD_DYNAMIC) {
          word_add(w, WORD_COPY_DYN, a[0], a[1], 0, 0, 0);
          return;
        }
        word_any(w, in);
        return;
      }
    }
  }
  switch (code->op) {
  case ZX_OP_LINE:
    w->line = a[0];
    return;
  case TIDY_NOTHING:
    return;
  case ZX_OP_CLEAR:
    if (w->mixed && a[1]) {
      word_add(w, WORD_CLEAR_DYN, a[0], a[1], 0, 0, 0);
    }
    return;
  case ZX_OP_I32_ARGUMENT:
  case ZX_OP_TYPED_ARGUMENT:
  case ZX_OP_ARGUMENT:
    /* The entry has put them there. */
    if (a[1] != a[0] || a[1] >= w->f->arity) {
      w->failed = 1;
    }
    return;
  case ZX_OP_UNDEFINED:
    if (type >= WORD_DYNAMIC) {
      word_any(w, in);
    } else {
      word_define(w, a[0], (WordPending){.kind = WORD_VALUE});
    }
    return;
  case ZX_OP_NUMBER:
  case ZX_OP_TYPED_CONST:
  case ZX_OP_BOOLEAN:
    if (!word_constant_of(code, type, &bits)) {
      word_any(w, in);
    } else if (!w->fixed[a[0]]) {
      word_define(w, a[0], (WordPending){.kind = WORD_VALUE, .bits = bits});
    }
    return;
  case ZX_OP_MOVE:
    if (type >= WORD_DYNAMIC) {
      word_any(w, in);
    } else {
      word_define(w, a[0], word_copy_of(w, a[1]));
    }
    return;
  case ZX_OP_GLOBAL_GET:
    if (type != ZX01_I32) {
      if (type < WORD_DYNAMIC) {
        word_begin(w, in, a[0]);
      }
      word_add(w,
               type >= WORD_DYNAMIC ? WORD_GLOBAL_DYN
               : type == ZX01_BOOL  ? (w->failed = 1, WORD_GLOBAL_BITS)
                                    : WORD_GLOBAL_BITS,
               a[0], 0, a[2], 0, a[1]);
    } else {
      word_begin(w, in, a[0]);
      word_add(w, WORD_GLOBAL_WORD, a[0], 0, a[2], 0, a[1]);
    }
    if (type < WORD_DYNAMIC) {
      word_wrote(w, a[0]);
    }
    return;
  case ZX_OP_GLOBAL_SET: {
    const ZxModule *m = &w->p->modules[a[0]];
    uint32_t held = m->types ? m->types[a[1]] : ZX01_DYN;
    if (held != ZX01_I32 && held != ZX01_I64 && held != ZX01_F64) {
      word_any(w, in);
      return;
    }
    word_need(w, a[2]);
    word_add(w, held == ZX01_I32 ? WORD_SET_WORD : WORD_SET_BITS, word_place(w, a[2]),
             held == ZX01_I64, a[1], 0, a[0]);
    return;
  }
  case ZX_OP_I32:
    x = a[3];
    y = a[4];
    if (a[1] == ZX01_COMPARE) {
      word_test(w, in, a[2], x, y, 0);
    } else if (a[1] == ZX01_NEG) {
      word_single(w, in, WORD_RSUBK, x, 0);
    } else if (a[1] == ZX01_CONVERT) {
      if (a[2] == 3 || a[2] == 4) {
        word_single(w, in, a[2] == 3 ? WORD_SIGNED_F64 : WORD_WORD_F64, x, 0);
      } else {
        word_any(w, in);
      }
    } else if (a[1] >= ZX01_SDIV && a[1] <= ZX01_UREM) {
      uint64_t divisor;
      if ((a[1] == ZX01_UDIV || a[1] == ZX01_UREM) && word_constant(w, y, &divisor) &&
          divisor && divisor <= UINT32_MAX && !(divisor & (divisor - 1))) {
        if (a[1] == ZX01_UREM) {
          word_single(w, in, WORD_I32_BAND_K, x, (uint32_t)divisor - 1);
        } else {
          unsigned shift = 0;
          while (divisor > 1) {
            divisor >>= 1;
            shift++;
          }
          word_single(w, in, WORD_I32_LSHR_K, x, shift);
        }
      } else {
        word_pair(w, in, WORD_SDIV + (a[1] - ZX01_SDIV), x, y, 0, 0);
      }
    } else if (a[1] == ZX01_ASHR || word_binary_op(a[1]) >= 0) {
      word_i32(w, in, a[1], x, y);
    } else {
      w->failed = 1;
    }
    return;
  case ZX_OP_TYPED:
    if (a[1] == ZX01_I64) {
      word_i64(w, in, a[2], a[3], a[4]);
    } else if ((a[1] == ZX01_F64 || a[1] == ZX01_F32) &&
               (a[2] == ZX01_DIV || (a[2] >= ZX01_ADD && a[2] <= ZX01_MUL))) {
      word_pair(w, in,
                (a[1] == ZX01_F64 ? WORD_F64_ADD : WORD_F32_ADD) +
                    (a[2] == ZX01_DIV ? 3 : a[2] - ZX01_ADD),
                a[3], a[4], 0, 0);
    } else {
      word_any(w, in);
    }
    return;
  case ZX_OP_ARITH:
    if (code->count == 4 && a[1] <= 3 && type == ZX01_F64) {
      word_pair(w, in, WORD_F64_ADD + a[1], a[2], a[3], 0, 0);
    } else if (code->count == 4 && a[1] >= 6 && a[1] <= 11 && type == ZX01_BOOL &&
               w->types[a[2]] == ZX01_F64 && w->types[a[3]] == ZX01_F64) {
      word_pair(w, in, WORD_F64_EQ + (a[1] - 6), a[2], a[3], 0, 0);
    } else {
      word_any(w, in);
    }
    return;
  case ZX_OP_UNARY:
    if (code->count == 3 && a[1] == 1 && type == ZX01_F64) {
      word_single(w, in, WORD_F64_NEG, a[2], 0);
    } else {
      word_any(w, in);
    }
    return;
  case ZX_OP_TYPED_COMPARE:
    if (a[1] == ZX01_I64 || a[1] == ZX01_I32 || a[1] == ZX01_BOOL) {
      word_test(w, in, a[2], a[3], a[4], a[1] == ZX01_I64);
    } else if (a[2] < 2 || (a[2] >= 10 && a[2] <= 13)) {
      word_pair(w, in, WORD_F64_EQ + (a[2] < 2 ? a[2] : a[2] - 8), a[3], a[4], 0, 0);
    } else {
      w->failed = 1;
    }
    return;
  case ZX_OP_TYPED_CONVERT:
    if (a[1] == 2 && a[2] == ZX01_I32 && a[3] == ZX01_I64) {
      word_define(w, a[0], word_copy_of(w, a[4]));
      if (w->pending[a[0]].kind == WORD_ADDRESS && !word_is_copy(&w->pending[a[0]])) {
        word_force(w, a[0]); /* Sums belong to words. */
      }
    } else if (a[1] == 1 && a[2] == ZX01_I32 && a[3] == ZX01_I64) {
      word_single(w, in, WORD_SEXT, a[4], 0);
    } else if (a[1] == 0 && a[3] == ZX01_I32) {
      word_single(w, in, WORD_TRUNC, a[4], 0);
    } else if ((a[1] == 3 || a[1] == 4) && a[2] == ZX01_I32 && a[3] == ZX01_F64) {
      word_single(w, in, a[1] == 3 ? WORD_SIGNED_F64 : WORD_WORD_F64, a[4], 0);
    } else if ((a[1] == 7 && type == ZX01_F64) ||
               (a[1] == 9 && (type == ZX01_F64 || type == ZX01_I64))) {
      word_define(w, a[0], word_copy_of(w, a[4]));
    } else {
      word_single(w, in, WORD_CONVERT, a[4], a[1] | a[2] << 8 | a[3] << 16);
    }
    return;
  case ZX_OP_TYPED_SELECT:
    if (!type || type >= WORD_DYNAMIC) {
      word_any(w, in);
      return;
    }
    if (w->types[a[1]] != ZX01_BOOL && w->types[a[1]] != ZX01_I32) {
      w->failed = 1;
    }
    uint64_t yes, no;
    if (word_constant(w, a[1], &bits)) {
      word_define(w, a[0], word_copy_of(w, bits ? a[2] : a[3]));
      return;
    }
    if (w->pending[a[1]].kind == WORD_TEST && word_constant(w, a[2], &yes) &&
        word_constant(w, a[3], &no) && yes + no == 1) {
      word_define(w, a[0], word_when(w->pending[a[1]], yes == 1));
      return;
    }
    word_begin(w, in, a[0]);
    for (int round = 0; round < 3; round++) {
      word_need(w, a[1]);
      word_need(w, a[2]);
      word_need(w, a[3]);
    }
    word_add(w, WORD_SELECT, a[0], word_place(w, a[1]), word_place(w, a[2]),
             word_place(w, a[3]), 0);
    word_wrote(w, a[0]);
    return;
  case ZX_OP_TYPED_LOAD:
    word_load(w, in);
    return;
  case ZX_OP_TYPED_STORE:
    word_store(w, in);
    return;
  case ZX_OP_TYPED_MEMORY:
    word_memory(w, in);
    return;
  case ZX_OP_DIRECT:
    word_call(w, in);
    return;
  case ZX_OP_STRING:
  case ZX_OP_SERVICE:
  case ZX_OP_NATIVE:
  case ZX_OP_VALUE_SERVICE:
  case ZX_OP_CLOSURE:
  case ZX_OP_NULL:
  case ZX_OP_BUILTIN:
  case ZX_OP_CALL:
  case ZX_OP_TYPED_UNBOX:
    word_any(w, in);
    return;
  default:
    w->failed = 1;
  }
}

static int word_lives(const uint64_t *live, uint32_t reg) {
  return (int)(live[reg / 64] >> (reg % 64) & 1);
}

/* Writes every value that LIVE names into its register. */
static void word_settle(WordWriter *w, const uint64_t *live) {
  for (uint32_t i = 0; i < w->active_count;) {
    uint32_t reg = w->active[i];
    if (word_lives(live, reg)) {
      word_force(w, reg);
      i = 0;
    } else {
      i++;
    }
  }
}

/* Forgets the values that no one reads from here on. */
static void word_prune(WordWriter *w, const uint64_t *live) {
  for (uint32_t i = 0; i < w->active_count;) {
    uint32_t reg = w->active[i];
    if (word_lives(live, reg)) {
      i++;
    } else {
      word_drop(w, reg);
    }
  }
}

static void word_jump(WordWriter *w, uint32_t target) {
  ZxWordStep *last = word_last(w);
  uint32_t op = !last                    ? 0
                : last->go == WORD_MOVE  ? WORD_MOVE_JUMP
                : last->go == WORD_MOVE2 ? WORD_MOVE2_JUMP
                : last->go == WORD_ADDK  ? WORD_ADDK_JUMP
                : last->go == WORD_CONST ? WORD_CONST_JUMP
                                         : 0;
  if (op) {
    last->go = (int32_t)op;
    if (op == WORD_MOVE2_JUMP) {
      last->k = target;
    } else {
      last->t = (int32_t)target;
    }
    return;
  }
  word_add(w, WORD_JUMP, 0, 0, 0, 0, 0)->t = (int32_t)target;
}

/* Writes the step that leaves the path when the register REG is true, or when it is
   false. Returns its place. The caller sets where it goes. */
static uint32_t word_branch(WordWriter *w, uint32_t reg, int when, int live) {
  ZxWordStep *last = word_last(w);
  if (w->types[reg] >= WORD_DYNAMIC) {
    if (last && last->go == WORD_GLOBAL_DYN && last->a == reg && !live) {
      last->go = when ? WORD_IF_GLOBAL : WORD_UNLESS_GLOBAL;
      last->b = last->c;
      last->a = (uint16_t)last->k;
      if (last->k > UINT16_MAX) {
        w->failed = 1;
      }
      last->k = 0;
    } else {
      word_add(w, when ? WORD_IF_DYN : WORD_UNLESS_DYN, reg, 0, 0, 0, 0);
    }
    return w->plan->count - 1;
  }
  if (w->types[reg] != ZX01_BOOL && w->types[reg] != ZX01_I32) {
    w->failed = 1;
  }
  WordPending v = w->pending[reg];
  if (v.kind != WORD_TEST) {
    word_need(w, reg);
    word_add(w, when ? WORD_IF_TRUE : WORD_IF_FALSE, word_place(w, reg), 0, 0, 0, 0);
    return w->plan->count - 1;
  }
  uint32_t predicate = when ? v.predicate : word_opposite[v.predicate];
  /* The word was loaded just for this test. */
  if (last && v.literal && !v.wide && v.dies && predicate < 2 && last->a == v.base &&
      w->refs[v.base] == 1) {
    uint32_t loaded = v.base;
    if (last->go == WORD_LOAD_I32 && last->k <= UINT16_MAX) {
      last->go = predicate ? WORD_IF_LOADED_NE : WORD_IF_LOADED_EQ;
      last->a = last->b;
      last->b = (uint16_t)last->k;
      last->k = (uint32_t)v.bits;
      word_forget(w, loaded);
      return w->plan->count - 1;
    }
    if (last->go == WORD_LOADX_U8 && last->d == 1 && !last->k && v.bits <= UINT8_MAX) {
      last->a = last->b;
      last->b = last->c;
      last->go = predicate ? WORD_IF_BYTE_NE : WORD_IF_BYTE_EQ;
      last->k = (uint32_t)v.bits;
      word_forget(w, loaded);
      return w->plan->count - 1;
    }
  }
  /* Two registers and a distance fill the step, a literal takes the rest. */
  word_add(w, (v.wide ? WORD_IF64_0 : WORD_IF_0) + 2 * predicate + v.literal, v.base,
           v.literal ? 0 : v.index, 0, 0, (uint32_t)v.bits);
  return w->plan->count - 1;
}

static uint32_t word_operands(const TidyShape *shape, const ZxInstruction *code,
                              const ZxFunction *f) {
  /* A function without a result returns no register. */
  return code->op == ZX_OP_RETURN && word_type_of_result(f) == ZX01_VOID ? shape->first
                                                                         : shape->end;
}

/* Which registers are read before they are written, from each block on. */
static uint64_t *word_liveness(WordWriter *w, const WordBlock *blocks, uint32_t count,
                               const uint32_t *block_of) {
  const ZxFunction *f = w->f;
  uint32_t words = (w->registers + 63) / 64;
  /* For each block: live at entry, live at exit. */
  uint64_t *live = calloc((size_t)count * words * 2 + words, sizeof *live);
  if (!live) {
    zx_error("out of memory");
  }
  uint64_t *now = live + (size_t)count * words * 2;
  for (int again = 1, last = 0; again || !last;) {
    last = !again;
    again = 0;
    for (uint32_t b = count; b-- > 0;) {
      uint64_t *in = live + (size_t)b * words * 2, *out = in + words;
      const ZxInstruction *end = &f->code[blocks[b].end - 1];
      if (end->op != ZX_OP_RETURN) {
        uint32_t next[2], n = 0;
        if (end->op != ZX_OP_JUMP && b + 1 < count) {
          next[n++] = b + 1;
        }
        if (end->op == ZX_OP_JUMP || end->op == ZX_OP_BRANCH) {
          next[n++] = block_of[end->args[end->op == ZX_OP_BRANCH]];
        }
        for (uint32_t i = 0; i < n; i++) {
          for (uint32_t j = 0; j < words; j++) {
            out[j] |= live[(size_t)next[i] * words * 2 + j];
          }
        }
      }
      memcpy(now, out, words * sizeof *now);
      for (uint32_t pc = blocks[b].end; pc-- > blocks[b].first;) {
        const ZxInstruction *code = &f->code[pc];
        TidyShape shape = tidy_shape(code);
        uint32_t target = shape.target, stop = word_operands(&shape, code, f);
        if (target != TIDY_NONE && target < w->registers) {
          if (last) {
            w->dead[pc] = !(now[target / 64] >> (target % 64) & 1);
          }
          now[target / 64] &= ~(UINT64_C(1) << (target % 64));
        }
        if (last) {
          uint64_t dies = 0;
          for (uint32_t j = shape.first; j < stop && j < 64; j++) {
            uint32_t reg = code->args[j];
            if (j != shape.skip && !(now[reg / 64] >> (reg % 64) & 1)) {
              dies |= UINT64_C(1) << j;
            }
          }
          w->dies[pc] = dies;
        }
        for (uint32_t j = shape.first; j < stop; j++) {
          if (j != shape.skip) {
            now[code->args[j] / 64] |= UINT64_C(1) << (code->args[j] % 64);
          }
        }
      }
      for (uint32_t j = 0; j < words; j++) {
        again |= in[j] != now[j];
        in[j] = now[j];
      }
    }
  }
  return live;
}

/* Finds the portable type in each register at the start of each block, which
   dynamic operations and calls in progress need. A block that no earlier one leads
   to stays NULL. Returns zero when two ways to a block leave a register that it reads
   in different types. */
static int word_types_at(const ZxFunction *f, const uint32_t *block_of,
                         const WordBlock *blocks, uint32_t count, uint8_t **entry,
                         const uint64_t *live) {
  uint32_t words = (f->registers + 63) / 64;
  int agrees = 1;
  uint8_t *now = calloc(f->registers + 1u, 1);
  if (!now) {
    zx_error("out of memory");
  }
  for (uint32_t i = 0; i < f->arity; i++) {
    now[i] = (uint8_t)word_type_of_parameter(f, i);
  }
  for (uint32_t b = 0; b < count; b++) {
    if (b) {
      if (!entry[b]) {
        continue;
      }
      memcpy(now, entry[b], f->registers);
    } else {
      entry[0] = malloc(f->registers + 1u);
      if (!entry[0]) {
        zx_error("out of memory");
      }
      memcpy(entry[0], now, f->registers);
    }
    for (uint32_t pc = blocks[b].first; pc < blocks[b].end; pc++) {
      TidyShape shape = tidy_shape(&f->code[pc]);
      if (shape.target != TIDY_NONE && shape.target < f->registers) {
        now[shape.target] = word_written(f, pc, now);
      }
    }
    const ZxInstruction *end = &f->code[blocks[b].end - 1];
    uint32_t next[2], n = 0;
    if (end->op != ZX_OP_JUMP && end->op != ZX_OP_RETURN && b + 1 < count) {
      next[n++] = b + 1;
    }
    if (end->op == ZX_OP_JUMP || end->op == ZX_OP_BRANCH) {
      next[n++] = block_of[end->args[end->op == ZX_OP_BRANCH]];
    }
    for (uint32_t i = 0; i < n; i++) {
      if (!entry[next[i]]) {
        entry[next[i]] = malloc(f->registers + 1u);
        if (!entry[next[i]]) {
          zx_error("out of memory");
        }
        memcpy(entry[next[i]], now, f->registers);
      }
      const uint64_t *needs = live + (size_t)next[i] * words * 2;
      for (uint32_t reg = 0; agrees && reg < f->registers; reg++) {
        agrees =
            entry[next[i]][reg] == now[reg] || !(needs[reg / 64] >> (reg % 64) & 1);
      }
    }
  }
  free(now);
  return agrees;
}

/* Splits the function into blocks. Returns their number, or 0 for code that this
   form does not take. */
static uint32_t word_blocks(const ZxProgram *p, const ZxFunction *f, uint32_t *block_of,
                            WordBlock *blocks, int *mixed) {
  uint32_t dynamic = 0;
  for (uint32_t pc = 0; pc < f->length; pc++) {
    const ZxInstruction *code = &f->code[pc];
    TidyShape shape = tidy_shape(code);
    if (code->op == ZX_OP_JUMP || code->op == ZX_OP_BRANCH) {
      uint32_t target = code->args[code->op == ZX_OP_BRANCH];
      if (target >= f->length) {
        return 0;
      }
      block_of[target] = 1;
      if (pc + 1 < f->length) {
        block_of[pc + 1] = 1;
      }
    } else if (code->op == ZX_OP_RETURN && pc + 1 < f->length) {
      block_of[pc + 1] = 1;
    } else if (code->op == ZX_OP_CLEAR) {
      if (code->count != 2 || code->args[0] > f->registers ||
          code->args[1] > f->registers - code->args[0]) {
        return 0;
      }
      continue;
    } else if (code->op == ZX_OP_LINE) {
      continue;
    } else if (!shape.known) {
      return 0;
    }
    if ((shape.target != TIDY_NONE && shape.target >= f->registers) ||
        shape.extra >= 0) {
      return 0;
    }
    for (uint32_t j = shape.first; j < shape.end; j++) {
      if (j >= code->count || (j != shape.skip && code->args[j] >= f->registers)) {
        return 0;
      }
    }
    switch (code->op) {
    case ZX_OP_GLOBAL_GET:
      if (code->args[1] >= p->module_count ||
          code->args[2] >= p->modules[code->args[1]].slots ||
          code->args[2] > UINT16_MAX) {
        return 0;
      }
      *mixed |= word_results(f)[pc] >= WORD_DYNAMIC;
      break;
    case ZX_OP_GLOBAL_SET:
      if (code->args[0] >= p->module_count ||
          code->args[1] >= p->modules[code->args[0]].slots ||
          code->args[1] > UINT16_MAX) {
        return 0;
      }
      *mixed |= !p->modules[code->args[0]].types ||
                p->modules[code->args[0]].types[code->args[1]] >= WORD_DYNAMIC;
      break;
    case ZX_OP_DIRECT:
      if (code->args[1] >= p->function_count) {
        return 0;
      }
      *mixed |= word_results(f)[pc] >= WORD_DYNAMIC;
      break;
    case ZX_OP_GET:
    case ZX_OP_SET:
    case ZX_OP_METHOD:
    case ZX_OP_LOCAL_GET:
    case ZX_OP_LOCAL_SET:
    case ZX_OP_CAPTURE_GET:
    case ZX_OP_CAPTURE_SET:
      return 0;
    case ZX_OP_CLOSURE:
    case ZX_OP_STRING:
    case ZX_OP_SERVICE:
    case ZX_OP_VALUE_SERVICE:
    case ZX_OP_NULL:
    case ZX_OP_BUILTIN:
    case ZX_OP_CALL:
    case ZX_OP_TYPED_UNBOX:
      dynamic++;
      *mixed = 1;
      break;
    case ZX_OP_NATIVE: /* Part of the call that follows. */
      *mixed = 1;
      break;
    default:
      *mixed |= word_results(f)[pc] >= WORD_DYNAMIC;
    }
  }
  /* An initializer runs once. Its code pays off by saving the next launch the work of
     decoding it, whatever it does. */
  if (dynamic > 1 && dynamic > f->length / 8 &&
      p->modules[f->module].init != f - p->functions) {
    return 0;
  }
  block_of[0] = 1;
  uint32_t count = 0;
  for (uint32_t pc = 0; pc < f->length; pc++) {
    if (block_of[pc]) {
      if (count) {
        blocks[count - 1].end = pc;
      }
      blocks[count++].first = pc;
    }
    block_of[pc] = count - 1;
  }
  blocks[count - 1].end = f->length;
  uint32_t end = f->code[f->length - 1].op;
  return end == ZX_OP_RETURN || end == ZX_OP_JUMP ? count : 0;
}

/* Whether an instruction that the raw loop has no step for works on tagged copies. */
static int word_needs_tags(const ZxFunction *f, uint32_t pc) {
  const ZxInstruction *code = &f->code[pc];
  const uint32_t *a = code->args;
  switch (code->op) {
  case ZX_OP_I32:
    return a[1] == ZX01_CONVERT && a[2] >= 5;
  case ZX_OP_TYPED:
    return a[1] != ZX01_I64;
  case ZX_OP_ARITH:
  case ZX_OP_UNARY:
  case ZX_OP_TYPED_SELECT:
  case ZX_OP_DIRECT:
  case ZX_OP_GLOBAL_SET:
    return 1;
  case ZX_OP_TYPED_LOAD:
    return a[1] == ZX_LOAD_VALUE;
  case ZX_OP_TYPED_STORE:
    return a[0] == ZX_STORE_VALUE;
  case ZX_OP_TYPED_MEMORY:
    return !zx_memory_plain(a[1]) && a[1] != ZX_MEMORY_ENTER && a[1] != ZX_MEMORY_LEAVE;
  default:
    return 0;
  }
}

static uint32_t word_follow(const ZxWords *plan, uint32_t at) {
  for (int i = 0; i < 8 && plan->steps[at].go == WORD_JUMP; i++) {
    at = (uint32_t)plan->steps[at].t;
  }
  return at;
}

/* Whether T of a step names a place, and K for a step whose T is in use. */
static int word_goes(int32_t op) {
  return op == WORD_MOVE_JUMP || op == WORD_ADDK_JUMP || op == WORD_CONST_JUMP ||
         op == WORD_JUMP || op == WORD_IF_FALSE || op == WORD_IF_TRUE ||
         op == WORD_UNLESS_DYN || op == WORD_IF_DYN || op == WORD_UNLESS_GLOBAL ||
         op == WORD_IF_GLOBAL || (op >= WORD_IF_LOADED_EQ && op <= WORD_IF_BYTE_NE) ||
         (op >= WORD_IF_0 && op <= WORD_IF_9_K) ||
         (op >= WORD_IF64_0 && op <= WORD_IF64_9_K);
}

static int word_extra(const ZxWordStep *s) {
  return s->go == WORD_CONST64 || s->go == WORD_ANY   ? 1
         : s->go >= WORD_CALL0 || s->go == WORD_CALLN ? s->b - 1
                                                      : 0;
}

static int zx_words_finish(ZxRuntime *, ZxWords *);

static const uint64_t *word_live_at(const WordWriter *w, uint32_t b) {
  return w->live + (size_t)b * ((w->registers + 63) / 64) * 2;
}

static int word_ends(const ZxInstruction *code) {
  return code->op == ZX_OP_JUMP || code->op == ZX_OP_BRANCH || code->op == ZX_OP_RETURN;
}

/* Where a jump to block B ends up. A host that counts the turns of a loop needs the
   jump back itself. */
static uint32_t word_resolve(const WordWriter *w, uint32_t b) {
  for (int i = 0; i < 8; i++) {
    const WordBlock *block = &w->blocks[b];
    const ZxInstruction *code = &w->f->code[block->first];
    if (block->end != block->first + 1 || code->op != ZX_OP_JUMP) {
      break;
    }
    uint32_t next = w->block_of[code->args[0]];
    if (next <= b) {
      break;
    }
    b = next;
  }
  return b;
}

/* Fills NEXT with the blocks that B leads to: the way on, then the target of a branch.
 */
static uint32_t word_successors(const WordWriter *w, uint32_t b, uint32_t next[2]) {
  const ZxInstruction *end = &w->f->code[w->blocks[b].end - 1];
  if (end->op == ZX_OP_RETURN) {
    return 0;
  }
  next[0] = word_resolve(w, end->op == ZX_OP_JUMP ? w->block_of[end->args[0]] : b + 1);
  if (end->op != ZX_OP_BRANCH) {
    return 1;
  }
  next[1] = word_resolve(w, w->block_of[end->args[1]]);
  return 2;
}

/* Whether a few steps can stand in for a jump to block B. */
static int word_short(const WordWriter *w, uint32_t b) {
  const WordBlock *block = &w->blocks[b];
  const ZxInstruction *code = w->f->code;
  if (block->end - block->first > 6 || !word_ends(&code[block->end - 1])) {
    return 0;
  }
  for (uint32_t pc = block->first; pc < block->end; pc++) {
    if (code[pc].op == ZX_OP_DIRECT || code[pc].op == ZX_OP_TYPED_MEMORY) {
      return 0;
    }
  }
  return 1;
}

static uint32_t word_new_label(WordWriter *w) {
  if (w->labels == w->label_capacity) {
    w->label_capacity *= 2;
    w->label = realloc(w->label, w->label_capacity * sizeof *w->label);
    if (!w->label) {
      zx_error("out of memory");
    }
  }
  w->label[w->labels] = WORD_NONE;
  return w->labels++;
}

/* Writes block B at some later point. With VALUES it goes on from what is known now,
   else from registers alone. Returns its label. */
static uint32_t word_ask(WordWriter *w, uint32_t b, int values) {
  if (!values && w->asked[b]) {
    return b;
  }
  uint32_t fixed = 0, n = w->registers;
  if (values) {
    for (uint32_t reg = 0; reg < n; reg++) {
      fixed += w->fixed[reg] && w->made[reg] == w->block;
    }
  }
  uint32_t count = values ? w->active_count : 0, held = values ? w->held_count : 0;
  size_t head = sizeof(WordLater) + held * sizeof(WordHeld);
  WordLater *later = malloc(head + count * sizeof(WordPending) +
                            (count + fixed) * sizeof(uint32_t) + n);
  if (w->later_count == w->later_capacity) {
    w->later_capacity = w->later_capacity ? 2 * w->later_capacity : 16;
    w->later = realloc(w->later, w->later_capacity * sizeof *w->later);
  }
  if (!later || !w->later) {
    zx_error("out of memory");
  }
  *later = (WordLater){.block = b,
                       .label = b,
                       .line = w->line,
                       .count = count,
                       .fixed = fixed,
                       .held = held};
  later->values = (WordPending *)(void *)((char *)later + head);
  later->regs = (uint32_t *)(void *)(later->values + count);
  later->types = (uint8_t *)(later->regs + count + fixed);
  if (values) {
    later->label = word_new_label(w);
    memcpy(later->loads, w->held, held * sizeof *w->held);
    memcpy(later->types, w->types, n);
    for (uint32_t i = 0; i < count; i++) {
      later->regs[i] = w->active[i];
      later->values[i] = w->pending[w->active[i]];
    }
    for (uint32_t reg = 0, i = count; reg < n; reg++) {
      if (w->fixed[reg] && w->made[reg] == w->block) {
        later->regs[i++] = reg;
      }
    }
  } else {
    w->asked[b] = 1;
  }
  w->later[w->later_count++] = later;
  return later->label;
}

/* Finds the line in which each block begins. Code without a line of its own keeps that
   of the way that led to it. */
static void word_lines(WordWriter *w) {
  const ZxFunction *f = w->f;
  uint32_t count = w->block_count;
  uint32_t *at = w->line_at, *last = at + count;
  for (uint32_t b = 0; b < count; b++) {
    at[b] = WORD_NONE; /* Not known yet, or with KEEPS more than one. */
    for (uint32_t pc = w->blocks[b].first; pc < w->blocks[b].end; pc++) {
      uint32_t line = f->code[pc].op == ZX_OP_LINE ? f->code[pc].args[0]
                      : f->code_lines              ? f->code_lines[pc]
                                                   : 0;
      last[b] = line ? line : last[b];
    }
  }
  at[0] = 0;
  for (int again = 1; again;) {
    again = 0;
    for (uint32_t b = 0; b < count; b++) {
      if (at[b] == WORD_NONE && !w->keeps[b]) {
        continue;
      }
      uint32_t line = last[b] ? last[b] : at[b], next[2],
               n = word_successors(w, b, next);
      for (uint32_t i = 0; i < n; i++) {
        uint32_t to = next[i];
        if (w->keeps[to] || at[to] == line) {
          continue;
        }
        again = 1;
        w->keeps[to] = at[to] != WORD_NONE || line == WORD_NONE;
        at[to] = w->keeps[to] ? WORD_LINE_KEPT : line;
      }
    }
  }
}

/* Records the line for block B when that depends on the way there. */
static void word_keep_line(WordWriter *w, uint32_t b) {
  if (w->keeps[b] && w->line != WORD_LINE_KEPT) {
    word_add(w, WORD_LINE, 0, 0, 0, 0, w->line);
  }
}

/* Everything that is known now came from registers. */
static void word_fresh(WordWriter *w, uint32_t label) {
  while (w->active_count) {
    word_drop(w, w->active[0]);
  }
  w->held_count = 0;
  w->line = label < w->block_count ? w->line_at[label] : w->line;
  w->block++;
  w->barrier = w->plan->count;
  w->label[label] = w->plan->count;
}

static void word_return(WordWriter *w, uint32_t reg) {
  uint32_t result = word_type_of_result(w->f);
  uint64_t bits;
  if (result == ZX01_VOID) {
    word_add(w, WORD_RETURNK, 0, 0, 0, 0, 0);
  } else if (result >= WORD_DYNAMIC) {
    word_add(w, WORD_RETURN_DYN, reg, 0, 0, 0, 0);
    if (w->types[reg] < WORD_DYNAMIC) {
      w->failed = 1;
    }
  } else if (w->types[reg] != result) {
    w->failed = 1;
  } else if (word_constant(w, reg, &bits) && bits <= UINT32_MAX) {
    word_add(w, WORD_RETURNK, 0, 0, 0, 0, (uint32_t)bits);
  } else {
    word_need(w, reg);
    word_add(w, WORD_RETURN, word_place(w, reg), 0, 0, 0, 0);
  }
}

/* Writes the instructions of block B up to the one that leaves it. */
static void word_body(WordWriter *w, uint32_t b) {
  const ZxFunction *f = w->f;
  for (uint32_t pc = w->blocks[b].first; !w->failed && pc < w->blocks[b].end; pc++) {
    const ZxInstruction *code = &f->code[pc];
    if (f->code_lines && f->code_lines[pc]) {
      w->line = f->code_lines[pc];
    }
    if (word_ends(code)) {
      break;
    }
    WordInstruction in = {.code = code,
                          .shape = tidy_shape(code),
                          .dies = w->dies[pc],
                          .pc = pc,
                          .type = word_written(f, pc, w->types),
                          .dead = w->dead[pc]};
    in.target = in.shape.target;
    word_instruction(w, &in);
    if (in.target != TIDY_NONE) {
      w->types[in.target] = in.type;
      if (in.dead) {
        word_drop(w, in.target);
      }
    }
    for (uint32_t j = in.shape.first; j < in.shape.end; j++) {
      if (word_dies(&in, j) && code->args[j] != in.target) {
        word_drop(w, code->args[j]);
      }
    }
  }
}

/* Writes the blocks of one path until it returns or joins another. Values that no
   register holds yet stay with the path, also where it copies a short block. */
static void word_path(WordWriter *w, uint32_t b) {
  for (uint32_t copied = 0; !w->failed;) {
    word_body(w, b);
    if (w->failed) {
      return;
    }
    const ZxInstruction *end = &w->f->code[w->blocks[b].end - 1];
    uint32_t next[2], count = word_successors(w, b, next), on = next[0];
    if (!count) {
      word_return(w, end->args[0]);
      return;
    }
    uint64_t bits;
    if (count == 2 && word_constant(w, end->args[0], &bits) &&
        w->types[end->args[0]] < WORD_DYNAMIC) {
      on = next[bits == 0];
      if (w->types[end->args[0]] != ZX01_BOOL) {
        w->failed = 1;
      }
    } else if (count == 2 && next[0] != next[1]) {
      /* Leave for the block that already stands elsewhere, go on with the other. */
      int when = w->done[next[0]] && !w->done[next[1]];
      uint32_t away = next[!when], reg = end->args[0];
      on = next[when];
      const uint64_t *needs = word_live_at(w, away);
      int alone = !w->shared[away] && !w->done[away] && w->registers <= 512;
      if (!alone) {
        word_settle(w, needs);
        word_keep_line(w, away);
      }
      int live = word_lives(needs, reg) || word_lives(word_live_at(w, on), reg);
      uint32_t at = word_branch(w, reg, when, live);
      uint32_t label = word_ask(w, away, alone);
      w->plan->steps[at].t = (int32_t)label;
      if (alone) {
        w->done[away] = 1;
      }
    } else if (end->op == ZX_OP_JUMP && zx_steps_busy && on <= b) {
      word_add(w, WORD_TURN, 0, 0, 0, 0, 0)->t = 1;
      w->barrier = w->plan->count;
    }
    word_prune(w, word_live_at(w, on));
    int copy =
        word_short(w, on) && copied < 4 && w->plan->count < 4 * w->f->length + 64;
    if (w->done[on]) {
      if (!copy) {
        word_settle(w, word_live_at(w, on));
        word_keep_line(w, on);
        word_jump(w, word_ask(w, on, 0));
        return;
      }
      copied++;
    } else if (w->shared[on]) {
      if (copy && !w->top[on]) {
        copied++;
      } else {
        word_settle(w, word_live_at(w, on));
        word_keep_line(w, on);
        word_fresh(w, on);
        w->done[on] = w->asked[on] = 1;
        copied = 0;
      }
    } else {
      w->done[on] = 1;
      copied = 0;
    }
    b = on;
  }
}

/* Writes every block that something leads to. */
static void word_write(WordWriter *w) {
  uint32_t n = w->registers;
  uint32_t *edges = calloc(w->block_count, sizeof *edges);
  if (!edges) {
    zx_error("out of memory");
  }
  for (uint32_t b = 0; b < w->block_count; b++) {
    uint32_t next[2], count = word_successors(w, b, next);
    if (b && word_resolve(w, b) != b) {
      continue;
    }
    for (uint32_t i = 0; i < count; i++) {
      edges[next[i]]++;
      w->top[next[i]] |= next[i] <= b;
    }
  }
  w->shared[0] = 1;
  for (uint32_t b = 0; b < w->block_count; b++) {
    w->shared[b] |= edges[b] > 1 || w->top[b];
  }
  /* The copies of a short block all lead to the same blocks. */
  for (int again = 1; again;) {
    again = 0;
    for (uint32_t b = 0; b < w->block_count; b++) {
      uint32_t next[2],
          count = w->shared[b] && word_short(w, b) ? word_successors(w, b, next) : 0;
      for (uint32_t i = 0; i < count; i++) {
        again |= !w->shared[next[i]];
        w->shared[next[i]] = 1;
      }
    }
  }
  free(edges);
  word_lines(w);
  word_ask(w, 0, 0);
  while (!w->failed && w->later_count) {
    WordLater *later = w->later[--w->later_count];
    uint32_t b = later->block;
    if (later->label != b || !w->done[b]) {
      word_fresh(w, later->label);
      w->done[b] = 1;
      if (later->label != b) {
        memcpy(w->types, later->types, n);
        for (uint32_t i = 0; i < later->count; i++) {
          word_define(w, later->regs[i], later->values[i]);
        }
        for (uint32_t i = 0; i < later->fixed; i++) {
          w->made[later->regs[later->count + i]] = w->block;
        }
        w->line = later->line;
        memcpy(w->held, later->loads, later->held * sizeof *w->held);
        w->held_count = later->held;
        word_prune(w, word_live_at(w, b));
      } else if (w->entry[b]) {
        memcpy(w->types, w->entry[b], n);
      } else {
        w->failed = 1; /* No earlier block tells what its registers hold. */
      }
      word_path(w, b);
    }
    free(later);
  }
  while (w->active_count) {
    word_drop(w, w->active[0]);
  }
  while (w->later_count) {
    free(w->later[--w->later_count]);
  }
}

/* Moves a finished plan and its tables into one allocation. */
static ZxWords *word_pack(const ZxWords *plan, const ZxFunction *f, uint32_t boxes) {
  size_t steps = plan->count * sizeof *plan->steps;
  size_t loops = plan->loop_count * sizeof *plan->loops;
  size_t lines = plan->count * sizeof *plan->lines;
  size_t boxed = boxes * sizeof *plan->boxes;
  ZxWords *whole = malloc(sizeof *whole + steps + loops + lines + boxed + f->arity);
  if (!whole) {
    zx_error("out of memory");
  }
  memcpy(whole, plan, sizeof *whole + steps);
  whole->loops = (ZxWordLoop *)(void *)(whole->steps + plan->count);
  whole->boxes = (ZxWordBox *)(void *)(whole->loops + plan->loop_count);
  whole->lines = (uint32_t *)(void *)(whole->boxes + boxes);
  whole->parameters = (unsigned char *)(whole->lines + plan->count);
  if (loops) {
    memcpy(whole->loops, plan->loops, loops);
  }
  if (boxed) {
    memcpy(whole->boxes, plan->boxes, boxed);
  }
  memcpy(whole->lines, plan->lines, lines);
  for (uint32_t i = 0; i < f->arity; i++) {
    whole->parameters[i] = (unsigned char)word_type_of_parameter(f, i);
  }
  return whole;
}

static ZxWords *zx_words_build(ZxRuntime *r, uint32_t index) {
  const ZxProgram *p = &r->program;
  const ZxFunction *f = &p->functions[index];
  if (!f->code || !f->length || f->decoded != ZX_DECODED_TYPES || f->debug_scope ||
      f->registers >= WORD_REGISTERS || f->arity > f->registers || f->captures ||
      f->length > UINT32_MAX / 64) {
    return NULL;
  }
  uint32_t *block_of = calloc(f->length, sizeof *block_of);
  WordBlock *blocks = malloc(f->length * sizeof *blocks);
  if (!block_of || !blocks) {
    zx_error("out of memory");
  }
  int mixed = word_type_of_result(f) >= WORD_DYNAMIC;
  for (uint32_t i = 0; i < f->arity; i++) {
    mixed |= word_type_of_parameter(f, i) >= WORD_DYNAMIC;
  }
  uint32_t count = word_blocks(p, f, block_of, blocks, &mixed);
  if (!count) {
    free(block_of);
    free(blocks);
    return NULL;
  }
  int tags = mixed;
  for (uint32_t pc = 0; !tags && pc < f->length; pc++) {
    tags = word_needs_tags(f, pc);
  }
  uint32_t n = f->registers, all = n + 64 + 1;
  WordWriter w = {.p = p,
                  .f = f,
                  .capacity = f->length + 16,
                  .registers = n,
                  .mixed = mixed,
                  .tags = tags};
  w.plan = calloc(1, sizeof *w.plan + w.capacity * sizeof *w.plan->steps);
  w.pending = calloc(all, sizeof *w.pending);
  w.refs = calloc((size_t)all * 4, sizeof *w.refs);
  w.busy = calloc((size_t)all * 3, 1);
  w.fixed_bits = calloc(all, sizeof *w.fixed_bits);
  w.dies = calloc(f->length, sizeof *w.dies);
  w.dead = calloc(f->length, 1);
  w.label = malloc((size_t)count * sizeof *w.label);
  uint8_t **entry = calloc(count, sizeof *entry);
  uint32_t *lines = w.plan ? malloc(w.capacity * sizeof *lines) : NULL;
  if (!w.plan || !w.pending || !w.refs || !w.busy || !w.fixed_bits || !w.dies ||
      !w.dead || !w.label || !entry || !lines) {
    zx_error("out of memory");
  }
  w.plan->lines = lines;
  w.active = w.refs + all;
  w.position = w.active + all;
  w.made = w.position + all;
  w.fixed = w.busy + all;
  w.types = w.fixed + all;
  uint64_t *live = word_liveness(&w, blocks, count, block_of);
  uint32_t words = (n + 63) / 64;
  w.blocks = blocks;
  w.block_of = block_of;
  w.block_count = w.labels = count;
  w.label_capacity = count;
  w.live = live;
  w.entry = entry;
  w.shared = calloc((size_t)count * 5, 1);
  w.line_at = calloc((size_t)count * 2, sizeof *w.line_at);
  if (!w.shared || !w.line_at) {
    zx_error("out of memory");
  }
  w.top = w.shared + count;
  w.done = w.top + count;
  w.asked = w.done + count;
  w.keeps = w.asked + count;
  for (uint32_t b = 0; b < count; b++) {
    w.label[b] = WORD_NONE;
  }
  w.failed = !word_types_at(f, block_of, blocks, count, entry, live);
  /* A register whose only write is a constant in the first block holds it
     wherever it is read. */
  for (uint32_t pc = 0; pc < f->length; pc++) {
    uint32_t target = tidy_shape(&f->code[pc]).target;
    if (target != TIDY_NONE && target < n) {
      w.position[target]++;
    }
  }
  for (uint32_t pc = 0; pc < blocks[0].end; pc++) {
    uint32_t target = tidy_shape(&f->code[pc]).target;
    if (target != TIDY_NONE && target < n && w.position[target] == 1 &&
        target >= f->arity &&
        word_constant_of(&f->code[pc], word_results(f)[pc], &w.fixed_bits[target])) {
      w.fixed[target] = 1;
    }
  }
  memset(w.position, 0, all * sizeof *w.position);
  if (zx_steps_busy) {
    /* A host that compiles busy functions wants to know how often this one runs. */
    word_add(&w, WORD_TURN, 0, 0, 0, 0, 0)->t = 1;
  }
  if (!w.failed) {
    word_write(&w);
  }
  ZxWords *plan = w.plan;
  if (!w.failed) {
    /* Raw registers, the spare ones that were used, and room for alignment. */
    plan->registers = (n + w.spare + 1) & ~1u;
    plan->boxed = tags ? n : 0;
    plan->units = plan->registers / 2 + plan->boxed;
    plan->bytes = WORD_HEAD + 16 * plan->units;
    plan->function = index;
    plan->arity = f->arity;
    plan->result = (uint8_t)word_type_of_result(f);
    uint32_t marked = n + 64 + WORD_HEAD / 8;
    uint32_t moved = 2 * plan->units + WORD_HEAD / 8;
    if (moved + 32 > UINT16_MAX) {
      w.failed = 1;
    }
    for (uint32_t i = 0; !w.failed && i < plan->count; i++) {
      ZxWordStep *s = &plan->steps[i];
      if (word_goes(s->go)) {
        s->t = (int32_t)w.label[s->t];
      } else if (s->go == WORD_MOVE2_JUMP) {
        s->k = w.label[s->k];
      } else if (s->go >= WORD_CALL0 || s->go == WORD_CALLN) {
        s->k = plan->bytes;
        s->t =
            (int32_t)(sizeof(struct ZxStepTable) + (size_t)s->t * sizeof(ZxStepSite) +
                      offsetof(ZxStepSite, words));
        for (int j = 1; j < s->b; j++) {
          uint16_t *from =
              ((ZxWordMore *)(void *)&plan->steps[i + (uint32_t)j])->registers;
          for (int o = 0; o < 8; o++) {
            from[o] =
                from[o] >= marked ? (uint16_t)(from[o] - marked + moved) : from[o];
          }
        }
      } else if (s->a >= marked) {
        s->a = (uint16_t)(s->a - marked + moved);
      }
      if (s->go == WORD_MOVE2 || s->go == WORD_MOVE3) {
        s->c = s->c >= marked ? (uint16_t)(s->c - marked + moved) : s->c;
      }
      if (s->go == WORD_MOVE3) {
        s->e = s->e >= marked ? (uint16_t)(s->e - marked + moved) : s->e;
      }
      i += (uint32_t)word_extra(s);
    }
  }
  if (!w.failed) {
    /* Jumps to jumps, then distances. */
    for (uint32_t i = 0; i < plan->count; i++) {
      ZxWordStep *s = &plan->steps[i];
      if (word_goes(s->go)) {
        s->t = (int32_t)word_follow(plan, (uint32_t)s->t);
      } else if (s->go == WORD_MOVE2_JUMP) {
        s->k = word_follow(plan, s->k);
      }
      i += (uint32_t)word_extra(s);
    }
    for (uint32_t i = 0; i < plan->count; i++) {
      ZxWordStep *s = &plan->steps[i];
      if (word_goes(s->go)) {
        s->t -= (int32_t)i;
      } else if (s->go == WORD_MOVE2_JUMP) {
        s->k -= i;
      }
      i += (uint32_t)word_extra(s);
    }
    plan->loops = malloc(count * sizeof *plan->loops);
    if (!plan->loops) {
      zx_error("out of memory");
    }
    for (uint32_t b = 0; b < count; b++) {
      const ZxInstruction *end = &f->code[blocks[b].end - 1];
      uint32_t top = end->op == ZX_OP_JUMP ? block_of[end->args[0]] : count;
      if (top <= b && entry[top] && w.label[top] != WORD_NONE) {
        const uint64_t *needs = live + (size_t)top * words * 2;
        ZxWordLoop *loop = &plan->loops[plan->loop_count++];
        *loop = (ZxWordLoop){
            .pc = end->args[0], .step = w.label[top], .first = w.box_count};
        for (uint32_t reg = 0; reg < n; reg++) {
          if (needs[reg / 64] >> (reg % 64) & 1) {
            word_box(&w, reg, entry[top][reg]);
          }
        }
        loop->count = w.box_count - loop->first;
      }
    }
    plan->boxes = w.boxes;
    plan->closure = zx_direct_closure(r, index).heap;
  }
  for (uint32_t b = 0; b < count; b++) {
    free(entry[b]);
  }
  free(entry);
  free(live);
  free(w.pending);
  free(w.refs);
  free(w.busy);
  free(w.fixed_bits);
  free(w.dies);
  free(w.dead);
  free(w.label);
  free(w.later);
  free(w.shared);
  free(w.line_at);
  free(block_of);
  free(blocks);
  ZxWords *whole = w.failed ? NULL : word_pack(plan, f, w.box_count);
  free(w.boxes);
  free(plan->loops);
  free(plan->lines);
  free(plan);
  if (whole && !zx_words_finish(r, whole)) {
    free(whole);
    return NULL;
  }
  return whole;
}
