/* Tidies the instructions of a function that keeps running, before they become
 * steps. A compiler writes one instruction per small thought: load a builtin,
 * copy its argument, call it, check the result, convert it. Within a straight
 * run this pass follows constants, copies and exact number forms, names builtin
 * calls and typed operations directly and drops writes that nothing reads.
 *
 * The result keeps one entry per original instruction, so branch targets and
 * source lines stay valid. Loop traces still run the original instructions:
 * every register those read at a loop entry keeps its value. */

/* Entries that exist only here. */
enum {
  TIDY_NOTHING = 200,
  TIDY_INTRINSIC,     /* result, builtin, arguments... */
  TIDY_ELEMENT,       /* result, object, constant index */
  TIDY_SCALAR,        /* result, step, left, right, optional last-use mask */
  TIDY_CONSTANT,      /* result, step, left, right as two words */
  TIDY_ARITHMETIC,    /* result, operator, left, right */
  TIDY_NUMERIC,       /* result, operand */
  TIDY_LAST_LOAD,     /* typed load whose address dies here */
  TIDY_LAST_CONSTANT, /* left operand dies at the comparison */
  TIDY_LAST_BOUND,    /* right operand dies at the less-than comparison */
  TIDY_LAST_BRANCH    /* neither successor reads the condition */
};

enum { TIDY_ANY, TIDY_NUMBER, TIDY_WORD, TIDY_SMALL };

#define TIDY_NONE UINT32_MAX

typedef struct {
  uint32_t copy, builtin, written;
  uint8_t kind, constant;
  double value;
} TidyFact;

/* The register an instruction writes, and which operands it reads. */
typedef struct {
  uint32_t target;
  uint32_t first, end; /* Operands read one after another. */
  uint32_t skip;       /* An operand among them that names no register. */
  int extra;           /* One more operand read, or -1. */
  int known;           /* Else it may read any register. */
  int pure;            /* Without a reader the instruction can go. */
} TidyShape;

typedef struct {
  const ZxFunction *f;
  ZxInstruction *code;
  TidyFact *facts;
  uint64_t *live, *now;
  uint32_t *label; /* Position of each branch target's live set, or TIDY_NONE. */
  uint32_t words;
} Tidy;

static int zx_step_registers(const ZxFunction *f, const uint32_t *a, unsigned first,
                             unsigned end);

static TidyShape tidy_shape(const ZxInstruction *code) {
  const uint32_t *a = code->args;
  uint32_t n = code->count;
  TidyShape s = {.target = TIDY_NONE, .skip = TIDY_NONE, .extra = -1, .known = 1};
#define WRITES(from, to, free)                                                         \
  s.target = a[0];                                                                     \
  s.first = (from);                                                                    \
  s.end = (to);                                                                        \
  s.pure = (free);                                                                     \
  break
#define READS(from, to)                                                                \
  s.first = (from);                                                                    \
  s.end = (to);                                                                        \
  break
  switch (code->op) {
  case TIDY_NOTHING:
  case ZX_OP_LINE:
  case ZX_OP_JUMP:
  case ZX_OP_CLEAR:
    break;
  case ZX_OP_UNDEFINED:
  case ZX_OP_NUMBER:
  case ZX_OP_BOOLEAN:
  case ZX_OP_NULL:
  case ZX_OP_BUILTIN:
    WRITES(0, 0, 1);
  case ZX_OP_CLOSURE:
    if (n > 2) {
      s.known = 0; /* It captures. */
    }
    WRITES(0, 0, 0);
  case ZX_OP_STRING:
  case ZX_OP_SERVICE:
  case ZX_OP_NATIVE:
  case ZX_OP_VALUE_SERVICE:
  case ZX_OP_ARGUMENT:
  case ZX_OP_GLOBAL_GET:
  case ZX_OP_LOCAL_GET:
  case ZX_OP_CAPTURE_GET:
  case ZX_OP_I32_ARGUMENT:
  case ZX_OP_TYPED_ARGUMENT:
  case ZX_OP_TYPED_CONST:
    WRITES(0, 0, 0);
  case ZX_OP_MOVE:
    WRITES(1, 2, 1);
  case ZX_OP_GLOBAL_SET:
    READS(2, 3);
  case ZX_OP_LOCAL_SET:
  case ZX_OP_CAPTURE_SET:
    READS(1, 2);
  /* A longer form names a function for inputs that are not numbers. */
  case ZX_OP_ARITH:
    s.skip = 4;
    WRITES(2, n, 0);
  case ZX_OP_UNARY:
    s.skip = 3;
    WRITES(2, n, 0);
  case TIDY_LAST_BRANCH:
  case ZX_OP_BRANCH:
  case ZX_OP_RETURN:
    READS(0, 1);
  case ZX_OP_CALL:
    WRITES(1, n, 0);
  case ZX_OP_DIRECT:
    WRITES(2, n, 0);
  case ZX_OP_METHOD:
    s.extra = 1;
    WRITES(3, n, 0);
  case ZX_OP_GET:
    WRITES(1, 3, 0);
  case ZX_OP_SET:
    READS(0, 3);
  case ZX_OP_I32:
    /* A division can fail. */
    WRITES(3, 5, zx_i32_step(a[1]) || (a[1] == ZX01_COMPARE && a[2] < 10));
  case ZX_OP_TYPED:
    WRITES(3, 5, a[1] == ZX01_F64 && zx_f64_step(a[2]));
  case ZX_OP_TYPED_COMPARE:
    WRITES(3, 5, 0);
  case ZX_OP_TYPED_CONVERT:
    WRITES(4, 5, 0);
  case ZX_OP_TYPED_SELECT:
    WRITES(1, 4, 0);
  case ZX_OP_TYPED_UNBOX:
  case TIDY_LAST_LOAD:
  case ZX_OP_TYPED_LOAD:
    WRITES(2, 3, 0);
  case ZX_OP_TYPED_MEMORY:
    /* The decoder repeats the first input in unused operand slots. The
       operation can allocate, mutate memory or trap even for a dead result. */
    WRITES(2, 5, 0);
  case ZX_OP_TYPED_STORE:
    READS(1, 3);
  case TIDY_INTRINSIC:
    WRITES(2, n, a[1] == ZX_BUILTIN_VALUE_TYPE || a[1] == ZX_BUILTIN_SAME_VALUE);
  case TIDY_ELEMENT:
    WRITES(1, 2, 0);
  case TIDY_LAST_BOUND:
  case TIDY_SCALAR:
    WRITES(2, 4, 1);
  case TIDY_LAST_CONSTANT:
  case TIDY_CONSTANT:
    WRITES(2, 3, 1);
  case TIDY_ARITHMETIC:
    WRITES(2, 4, 0);
  case TIDY_NUMERIC:
    WRITES(1, 2, 0);
  default:
    /* Every instruction outside this list writes its first operand or none. */
    s.known = 0;
    s.target = n ? a[0] : TIDY_NONE;
  }
#undef WRITES
#undef READS
  return s;
}

/* Copies are local to a straight run. A newer assignment to the source
   invalidates a copy without scanning every register at each write. */
static uint32_t tidy_source(const Tidy *t, uint32_t reg) {
  const TidyFact *fact = &t->facts[reg];
  uint32_t from = fact->copy;
  return from != TIDY_NONE && t->facts[from].written <= fact->written ? from : reg;
}

static void tidy_forget(Tidy *t, uint32_t target, uint32_t pc) {
  if (target < t->f->registers) {
    t->facts[target] =
        (TidyFact){.copy = TIDY_NONE, .builtin = TIDY_NONE, .written = pc};
  }
}

static void tidy_restart(Tidy *t) {
  for (uint32_t i = 0; i < t->f->registers; i++) {
    /* A register with one write in the whole function keeps its constant. */
    if (t->facts[i].constant != 2) {
      t->facts[i] = (TidyFact){.copy = TIDY_NONE, .builtin = TIDY_NONE};
    }
  }
}

static double tidy_number(const uint32_t *a) {
  return zx_literal_number((uint64_t)a[0] | ((uint64_t)a[1] << 32)).number;
}

static uint8_t tidy_kind(double value) {
  if (!(value >= 0 && value <= UINT32_MAX) || value != (double)(uint32_t)value ||
      signbit(value)) {
    return TIDY_NUMBER;
  }
  return value <= INT32_MAX ? TIDY_SMALL : TIDY_WORD;
}

static void tidy_load(ZxInstruction *code, double value) {
  uint64_t bits;
  memcpy(&bits, &value, sizeof bits);
  code->op = ZX_OP_NUMBER;
  code->count = 3;
  code->args[1] = (uint32_t)bits;
  code->args[2] = (uint32_t)(bits >> 32);
}

static void tidy_copy(ZxInstruction *code, uint32_t source) {
  code->op = ZX_OP_MOVE;
  code->count = 2;
  code->args[1] = source;
}

/* A scalar operation, with its constant input inside when it has one. */
static void tidy_scalar(Tidy *t, ZxInstruction *code, uint32_t step, uint32_t x,
                        uint32_t y, int commutes) {
  const TidyFact *facts = t->facts;
  if (commutes && facts[x].constant && !facts[y].constant) {
    uint32_t swap = x;
    x = y;
    y = swap;
  }
  uint32_t *a = code->args;
  a[1] = step;
  a[2] = x;
  if (facts[y].constant) {
    uint64_t bits;
    memcpy(&bits, &facts[y].value, sizeof bits);
    code->op = TIDY_CONSTANT;
    code->count = 5;
    a[3] = (uint32_t)bits;
    a[4] = (uint32_t)(bits >> 32);
  } else {
    code->op = TIDY_SCALAR;
    code->count = 4;
    a[3] = y;
  }
}

/* Rewrites one instruction with what is known about its operands, and returns
 * what is known about its result. */
static TidyFact tidy_rewrite(Tidy *t, ZxInstruction *code) {
  TidyFact out = {.copy = TIDY_NONE, .builtin = TIDY_NONE};
  TidyFact *facts = t->facts;
  uint32_t *a = code->args;
  switch (code->op) {
  case ZX_OP_NUMBER:
    out.constant = 1;
    out.value = tidy_number(a + 1);
    out.kind = tidy_kind(out.value);
    break;
  case ZX_OP_BUILTIN:
    out.builtin = a[1];
    break;
  case ZX_OP_CALL: {
    uint32_t id = facts[a[1]].builtin, count = code->count - 2;
    if (id == TIDY_NONE || count > 8) {
      break;
    }
    code->op = TIDY_INTRINSIC;
    a[1] = id;
    if (id == ZX_BUILTIN_VALUE_TYPE || id == ZX_BUILTIN_SAME_VALUE) {
      out.kind = TIDY_SMALL;
    } else if (id == ZX_BUILTIN_LENGTH_OF) {
      out.kind = TIDY_WORD;
    }
    break;
  }
  case ZX_OP_GET:
    if (facts[a[2]].constant && facts[a[2]].kind == TIDY_SMALL) {
      code->op = TIDY_ELEMENT;
      a[2] = (uint32_t)facts[a[2]].value;
    }
    break;
  case ZX_OP_UNARY:
    if (a[1] == 2) {
      if (facts[a[2]].kind) {
        tidy_copy(code, a[2]);
        out.kind = TIDY_NUMBER;
      } else if (code->count == 3) {
        code->op = TIDY_NUMERIC;
        code->count = 2;
        a[1] = a[2];
        out.kind = TIDY_NUMBER;
      }
    }
    break;
  case ZX_OP_ARITH: {
    uint32_t op = a[1], x = a[2], y = a[3];
    int numbers = facts[x].kind && facts[y].kind;
    if (numbers && op < 4) {
      static const uint32_t steps[] = {STEP_F64_ADD, STEP_F64_SUB, STEP_F64_MUL,
                                       STEP_F64_DIV};
      tidy_scalar(t, code, steps[op], x, y, op == 0 || op == 2);
      out.kind = TIDY_NUMBER;
    } else if (numbers && op >= 6 && op <= 11) {
      static const uint32_t steps[] = {STEP_COMPARE_0, STEP_COMPARE_1, STEP_COMPARE_6,
                                       STEP_COMPARE_7, STEP_COMPARE_8, STEP_COMPARE_9};
      tidy_scalar(t, code, steps[op - 6], x, y, op < 8);
    } else if (code->count == 4) {
      code->op = TIDY_ARITHMETIC;
    }
    break;
  }
  case ZX_OP_I32: {
    uint32_t op = a[1], mode = a[2], x = a[3], y = a[4];
    int step = zx_i32_step(op);
    if (op == ZX01_COMPARE && mode < 10) {
      tidy_scalar(t, code, STEP_COMPARE_0 + 2 * mode, x, y, mode < 2);
    } else if (step) {
      if (facts[x].constant && facts[y].constant && facts[x].kind >= TIDY_WORD &&
          facts[y].kind >= TIDY_WORD) {
        double value =
            zx_i32(op, mode, zx_number(facts[x].value), zx_number(facts[y].value))
                .number;
        tidy_load(code, value);
        out.constant = 1;
        out.value = value;
        out.kind = tidy_kind(value);
        break;
      }
      int small = op == ZX01_BAND &&
                  (facts[x].kind == TIDY_SMALL || facts[y].kind == TIDY_SMALL);
      tidy_scalar(t, code, (uint32_t)step, x, y,
                  op == ZX01_ADD || op == ZX01_MUL || op == ZX01_BAND ||
                      op == ZX01_BOR || op == ZX01_XOR);
      out.kind = small ? TIDY_SMALL : TIDY_WORD;
    }
    break;
  }
  case ZX_OP_TYPED: {
    uint32_t op = a[2];
    int step = a[1] == ZX01_F64 ? zx_f64_step(op) : 0;
    if (step) {
      tidy_scalar(t, code, (uint32_t)step, a[3], a[4],
                  op == ZX01_ADD || op == ZX01_MUL);
      out.kind = TIDY_NUMBER;
    }
    break;
  }
  case ZX_OP_TYPED_UNBOX:
    if (a[1] == ZX01_F64) {
      uint8_t kind = facts[a[2]].kind;
      if (kind) {
        tidy_copy(code, a[2]);
      } else {
        facts[a[2]].kind = TIDY_NUMBER;
      }
      out.kind = kind ? kind : TIDY_NUMBER;
    }
    break;
  case ZX_OP_TYPED_CONVERT: {
    uint32_t mode = a[1], from = a[2], to = a[3];
    uint8_t kind = facts[a[4]].kind;
    int word = (mode == 6 && from == ZX01_F64 && to == ZX01_I32) ||
               (mode == 4 && from == ZX01_I32 && to == ZX01_F64);
    int small = (mode == 5 && from == ZX01_F64 && to == ZX01_I32) ||
                (mode == 3 && from == ZX01_I32 && to == ZX01_F64);
    if ((word && kind >= TIDY_WORD) || (small && kind == TIDY_SMALL)) {
      tidy_copy(code, a[4]);
      out.kind = kind;
    } else if (to == ZX01_I32 && from != ZX01_I64) {
      out.kind = TIDY_WORD;
    } else if (word) {
      out.kind = TIDY_WORD;
    } else if (to == ZX01_F64) {
      out.kind = TIDY_NUMBER;
    }
    break;
  }
  }
  if (code->op == ZX_OP_MOVE) {
    uint32_t from = a[1];
    out = facts[from];
    out.constant = facts[from].constant ? 1 : 0;
    out.copy = from;
    if (out.constant) {
      out.copy = TIDY_NONE;
      tidy_load(code, out.value);
    } else if (from == a[0]) {
      code->op = TIDY_NOTHING;
      code->count = 0;
    }
  }
  return out;
}

static void tidy_mark(const Tidy *t, uint64_t *set, uint32_t reg) {
  if (reg < t->f->registers) {
    set[reg / 64] |= UINT64_C(1) << (reg % 64);
  }
}

/* Applies one instruction to the live set, backwards. Returns whether its result
 * has a reader. */
static int tidy_before(const Tidy *t, const ZxInstruction *code, uint64_t *now) {
  if (code->op == ZX_OP_CLEAR) {
    return 1;
  }
  TidyShape s = tidy_shape(code);
  int read = 1;
  if (s.target < t->f->registers) {
    uint64_t bit = UINT64_C(1) << (s.target % 64);
    read = (now[s.target / 64] & bit) != 0;
    if (s.known) {
      now[s.target / 64] &= ~bit;
    }
  }
  if (!s.known) {
    memset(now, 255, t->words * sizeof *now);
    return 1;
  }
  /* The original interpreter still reads operands of unused pure results. */
  if (read || !s.pure || !t->code) {
    for (uint32_t i = s.first; i < s.end; i++) {
      if (i != s.skip) {
        tidy_mark(t, now, code->args[i]);
      }
    }
    if (s.extra >= 0) {
      tidy_mark(t, now, code->args[s.extra]);
    }
  }
  return read;
}

/* Finds the registers read after each branch target. With REMOVE the final walk
 * also drops writes without a reader. */
static void tidy_live(Tidy *t, const ZxInstruction *code, ZxInstruction *remove,
                      const unsigned char *loops, int has_loop) {
  size_t bytes = t->words * sizeof *t->now;
  /* A reverse walk reaches every forward target before its predecessors.
     Only a change at a backward target can affect earlier work in the walk.
     Without back edges even dead writes can go on the first visit. */
  for (int again = 1, last = remove && !has_loop; again || last;) {
    int changed = 0;
    memset(t->now, 0, bytes);
    for (uint32_t pc = t->f->length; pc-- > 0;) {
      const ZxInstruction *at = &code[pc];
      if (at->op == ZX_OP_RETURN) {
        memset(t->now, 0, bytes);
      } else if (at->op == ZX_OP_JUMP || at->op == ZX_OP_BRANCH) {
        const uint64_t *target =
            t->live + (size_t)t->label[at->args[at->op == ZX_OP_BRANCH]] * t->words;
        for (uint32_t i = 0; i < t->words; i++) {
          t->now[i] = target[i] | (at->op == ZX_OP_BRANCH ? t->now[i] : 0);
        }
      }
      /* The final walk knows every successor, including trace loop entries.
         Mark the last use before adding the operand to the live set. */
      if (last && at->op == ZX_OP_TYPED_LOAD && at->count == 3) {
        uint32_t address = at->args[2];
        if (address == at->args[0] || !(t->now[address / 64] >> (address % 64) & 1)) {
          remove[pc].op = TIDY_LAST_LOAD;
        }
      }
      if (last && at->op == TIDY_SCALAR && at->args[1] == STEP_I32_ADD) {
        /* Either input can be the scaled index. The spare fifth operand
           records which inputs have no readers after this addition. */
        uint32_t dead = 0;
        for (unsigned i = 0; i < 2; i++) {
          uint32_t id = at->args[2 + i];
          if (id == at->args[0] || !(t->now[id / 64] >> (id % 64) & 1)) {
            dead |= 1u << i;
          }
        }
        remove[pc].args[4] = dead;
        remove[pc].count = 5;
      }
      if (last && at->op == TIDY_SCALAR && at->args[1] == STEP_COMPARE_6 &&
          at->args[2] != at->args[3]) {
        uint32_t bound = at->args[3];
        if (bound == at->args[0] || !(t->now[bound / 64] >> (bound % 64) & 1)) {
          remove[pc].op = TIDY_LAST_BOUND;
        }
      }
      if (last && at->op == TIDY_CONSTANT &&
          (at->args[1] == STEP_COMPARE_0 || at->args[1] == STEP_COMPARE_1)) {
        uint32_t input = at->args[2];
        if (input == at->args[0] || !(t->now[input / 64] >> (input % 64) & 1)) {
          remove[pc].op = TIDY_LAST_CONSTANT;
        }
      }
      if (last && at->op == ZX_OP_BRANCH) {
        uint32_t condition = at->args[0];
        if (!(t->now[condition / 64] >> (condition % 64) & 1)) {
          remove[pc].op = TIDY_LAST_BRANCH;
        }
      }
      if (!tidy_before(t, at, t->now) && last && tidy_shape(at).pure) {
        remove[pc].op = TIDY_NOTHING;
        remove[pc].count = 0;
      }
      if (t->label[pc] != TIDY_NONE) {
        uint64_t *set = t->live + (size_t)t->label[pc] * t->words;
        for (uint32_t i = 0; i < t->words; i++) {
          if (loops[pc / 8] & (1u << (pc % 8))) {
            changed |= (t->now[i] & ~set[i]) != 0;
          }
          set[i] |= t->now[i];
          t->now[i] = set[i];
        }
      }
    }
    if (last) {
      break;
    }
    again = changed;
    last = !again && remove != NULL;
  }
}

/* A collector in linear memory also cares about addresses in numeric registers.
 * Scope exits only release tagged references. Ask the ordinary liveness pass
 * about the unmodified caller, including its current arguments. Do this only
 * when collecting, without changing the caller or its cached instructions. */
uint64_t *zx_call_roots(const ZxFunction *f, uint32_t pc) {
  if (!f->code || !f->decoded || f->debug_scope || !f->registers || pc >= f->length ||
      f->length > 65536 || (uint64_t)f->length * f->registers > 4000000 ||
      (f->code[pc].op != ZX_OP_DIRECT && f->code[pc].op != ZX_OP_CALL)) {
    return NULL;
  }
  Tidy t = {.f = f, .words = (f->registers + 63) / 64};
  t.label = malloc(f->length * sizeof *t.label);
  unsigned char *loops = calloc(f->length / 8 + 1, 1);
  if (t.label && loops) {
    memset(t.label, 255, f->length * sizeof *t.label);
    t.label[pc] = 1;
    uint32_t labels = 2;
    for (uint32_t i = 0; i < f->length; ++i) {
      const ZxInstruction *op = f->code + i;
      if (op->op == ZX_OP_JUMP || op->op == ZX_OP_BRANCH) {
        uint32_t dest = op->args[op->op == ZX_OP_BRANCH];
        if (dest >= f->length) {
          goto done;
        }
        if (t.label[dest] == TIDY_NONE) {
          t.label[dest] = labels++;
        }
        if (dest <= i) {
          loops[dest / 8] |= 1u << (dest % 8);
        }
      }
    }
    t.live = calloc((size_t)labels * t.words, sizeof *t.live);
    if (t.live) {
      t.now = t.live;
      tidy_live(&t, f->code, NULL, loops, 1);
      memcpy(t.live, t.live + t.words, t.words * sizeof *t.live);
    }
  }
done:
  free(loops);
  free(t.label);
  return t.live;
}

/* A result that is only copied goes straight to the register of the copy. */
static void tidy_land(Tidy *t) {
  size_t bytes = t->words * sizeof *t->now;
  ZxInstruction *copy = NULL;
  for (uint32_t pc = t->f->length; pc-- > 0;) {
    ZxInstruction *at = &t->code[pc];
    if (at->op == ZX_OP_RETURN) {
      memset(t->now, 0, bytes);
    } else if (at->op == ZX_OP_JUMP || at->op == ZX_OP_BRANCH) {
      const uint64_t *target =
          t->live + (size_t)t->label[at->args[at->op == ZX_OP_BRANCH]] * t->words;
      for (uint32_t i = 0; i < t->words; i++) {
        t->now[i] = target[i] | (at->op == ZX_OP_BRANCH ? t->now[i] : 0);
      }
    }
    TidyShape s = tidy_shape(at);
    if (copy && s.known && s.target == copy->args[1]) {
      at->args[0] = copy->args[0];
      t->now[s.target / 64] &= ~(UINT64_C(1) << (s.target % 64));
      tidy_mark(t, t->now, at->args[0]);
      copy->op = TIDY_NOTHING;
      copy->count = 0;
    }
    if (at->op != ZX_OP_LINE && at->op != TIDY_NOTHING) {
      copy = NULL;
    }
    if (at->op == ZX_OP_MOVE && at->args[0] != at->args[1] &&
        !(t->now[at->args[1] / 64] >> (at->args[1] % 64) & 1)) {
      copy = at;
    }
    tidy_before(t, at, t->now);
    if (t->label[pc] != TIDY_NONE) {
      memcpy(t->now, t->live + (size_t)t->label[pc] * t->words, bytes);
      copy = NULL;
    }
  }
}

/* Returns a tidied copy of the instructions with their operands in one block, or
 * NULL when the function keeps its own. */
static ZxInstruction *zx_steps_tidy(const ZxFunction *f) {
  /* Names of locals point at registers of the original code. */
  if (f->debug_scope || !f->registers || f->length > 65536 ||
      (uint64_t)f->length * f->registers > 4000000) {
    return NULL;
  }
  size_t operands = 0, targets = 0;
  for (uint32_t pc = 0; pc < f->length; pc++) {
    const ZxInstruction *code = &f->code[pc];
    operands += code->count < 5 ? 5 : code->count;
    if (code->op == ZX_OP_JUMP || code->op == ZX_OP_BRANCH) {
      if (code->count <= (code->op == ZX_OP_BRANCH) ||
          code->args[code->op == ZX_OP_BRANCH] >= f->length) {
        return NULL;
      }
      targets++;
    }
  }
  uint32_t words = (f->registers + 63) / 64;
  Tidy t = {.f = f, .words = words};
  size_t bytes = f->length * sizeof *t.code + operands * sizeof(uint32_t);
  t.code = malloc(bytes);
  t.facts = calloc(f->registers, sizeof *t.facts);
  t.label = malloc(f->length * sizeof *t.label);
  t.live = calloc((targets + 1) * words, sizeof *t.live);
  uint32_t *writes = calloc(f->registers, sizeof *writes);
  unsigned char *loops = calloc(f->length / 8 + 1, 1);
  int valid = t.code && t.facts && t.label && t.live && writes && loops;
  t.now = t.live;
  uint32_t *next = valid ? (uint32_t *)(void *)(t.code + f->length) : NULL;
  uint32_t labels = 1, entry = f->length;
  int has_loop = 0;
  for (uint32_t pc = 0; valid && pc < f->length; pc++) {
    t.label[pc] = TIDY_NONE;
  }
  for (uint32_t pc = 0; valid && pc < f->length; pc++) {
    const ZxInstruction *code = &f->code[pc];
    t.code[pc] = (ZxInstruction){code->op, code->count, next};
    memcpy(next, code->args, code->count * sizeof *next);
    next += code->count < 5 ? 5 : code->count;
    if (code->op == ZX_OP_JUMP || code->op == ZX_OP_BRANCH) {
      uint32_t target = code->args[code->op == ZX_OP_BRANCH];
      if (t.label[target] == TIDY_NONE) {
        t.label[target] = labels++;
      }
      if (target <= pc) {
        has_loop = 1;
        loops[target / 8] |= (unsigned char)(1u << (target % 8));
      }
      entry = entry < pc ? entry : pc;
      entry = entry < target ? entry : target;
    }
    if (code->op == ZX_OP_CLEAR) {
      valid = code->count == 2 && code->args[0] <= f->registers &&
              code->args[1] <= f->registers - code->args[0];
      for (uint32_t i = 0; valid && i < code->args[1]; i++) {
        writes[code->args[0] + i] = 2;
      }
      continue;
    }
    /* The tidied form reads operands without the checks of the first form. */
    TidyShape s = tidy_shape(code);
    if (s.known) {
      valid =
          s.first <= s.end && s.end <= code->count &&
          (s.target == TIDY_NONE || s.target < f->registers) &&
          (s.extra < 0 || code->args[s.extra] < f->registers) &&
          zx_step_registers(f, code->args, s.first, s.skip < s.end ? s.skip : s.end) &&
          (s.skip >= s.end || zx_step_registers(f, code->args, s.skip + 1, s.end));
    }
    if (valid && s.target < f->registers) {
      writes[s.target]++;
    }
  }
  if (valid) {
    /* Traces enter loops with the registers the original code reads there. The
       sets of the tidied code grow from these. */
    tidy_live(&t, f->code, NULL, loops, has_loop);
    memset(t.now, 0, words * sizeof *t.now);
    tidy_land(&t);
    for (uint32_t pc = 0; pc < f->length; pc++) {
      if (t.label[pc] != TIDY_NONE && !(loops[pc / 8] & (1u << (pc % 8)))) {
        memset(t.live + (size_t)t.label[pc] * words, 0, words * sizeof *t.live);
      }
    }
    for (uint32_t i = 0; i < f->registers; i++) {
      t.facts[i] = (TidyFact){.copy = TIDY_NONE, .builtin = TIDY_NONE};
    }
    for (uint32_t pc = 0; pc < f->length; pc++) {
      ZxInstruction *code = &t.code[pc];
      if (t.label[pc] != TIDY_NONE) {
        tidy_restart(&t);
      }
      if (code->op == ZX_OP_CLEAR) {
        for (uint32_t i = 0; i < code->args[1]; i++) {
          tidy_forget(&t, code->args[0] + i, pc);
        }
        continue;
      }
      TidyShape s = tidy_shape(code);
      if (!s.known) {
        tidy_forget(&t, s.target, pc);
        continue;
      }
      for (uint32_t i = s.first; i < s.end; i++) {
        if (i != s.skip) {
          code->args[i] = tidy_source(&t, code->args[i]);
        }
      }
      if (s.extra >= 0) {
        code->args[s.extra] = tidy_source(&t, code->args[s.extra]);
      }
      TidyFact fact = tidy_rewrite(&t, code);
      if (s.target != TIDY_NONE && code->op != TIDY_NOTHING) {
        fact.written = pc;
        if (fact.copy == s.target) {
          fact.copy = TIDY_NONE;
        }
        if (fact.constant && pc < entry && writes[s.target] == 1) {
          fact.constant = 2;
        }
        t.facts[s.target] = fact;
      }
    }
    tidy_live(&t, t.code, t.code, loops, has_loop);
  }
  free(t.facts);
  free(t.label);
  free(t.live);
  free(writes);
  free(loops);
  if (!valid) {
    free(t.code);
    return NULL;
  }
  return t.code;
}
