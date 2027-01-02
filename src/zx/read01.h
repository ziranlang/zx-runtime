/* Included by load.c. Decode to the common execution IR only after checking
 * each typed operation. No wire bytes are reinterpreted as host structs. */
#include "typed.h"
#include "ops01.h"
#include "descriptors.h"
#include "signatures.h"
#include "ssa.h"
#include "sha256.h"

typedef struct {
  uint32_t arity, result, pack;
  int async;
  const unsigned char *types;
  unsigned char *parameters, *signature;
} Signature01;

typedef struct {
  uint32_t slot;
  /* Block tags occupy one byte and instruction tags occupy five bits. */
  unsigned char type, known, capture, undefined;
} Result01;

/* Keep lifetime information in the SSA table across decoder passes. Only
   the result description travels between producers and consumers. */
typedef struct {
  Result01 result;
  uint32_t block, last;
  /* The first pass collects cross-block uses. Once homes01 has walked
   * a list, replay only needs the assigned register. Zero means neither. */
  union {
    uint32_t uses, saved;
  } shared;
} Value01;

typedef struct {
  uint32_t block, next;
} Use01;

typedef struct {
  uint32_t start, edges[2], count;
  int seen, signature;
  uint32_t params, first, *types, *slots;
  uint32_t scratch, high, clear;
  int looped;
} Block01;

typedef struct {
  uint32_t op, name;
  int android;
} Binding01;

typedef struct {
  uint32_t len;
  size_t offset;
} Blob01;

static int equal01(ZxValue text, const char *ascii) {
  if (text.heap->length != strlen(ascii)) {
    return 0;
  }
  for (size_t i = 0; ascii[i]; i++) {
    if (text.heap->text[i] != (unsigned char)ascii[i]) {
      return 0;
    }
  }
  return 1;
}

static unsigned char parameter01(uint32_t type) {
  switch (type) {
  case ZX01_DYN:
    return 255;
  case ZX01_BOOL:
    return ZX_BOOLEAN;
  case ZX01_TEXT:
    return ZX_STRING;
  case ZX01_FN:
    return ZX_FUNCTION;
  case ZX01_I32:
  case ZX01_F32:
  case ZX01_F64:
    return ZX_NUMBER;
  case ZX01_I64:
    /* Checked by TYPED_ARGUMENT against its internal word tag. */
    return 255;
  case ZX01_ARRAY:
    return ZX_ARRAY;
  case ZX01_OBJECT:
    return ZX_OBJECT;
  case ZX01_NULL_VALUE:
    return ZX_NULL;
  default:
    refuse_image(IMAGE_UNCLEAR, "ZX01 unsupported parameter type %u", type);
  }
  return 255;
}

/* Reuse scratch space across functions. Decoding can expand a branch into
   several parallel moves, so its final instruction count is not known until
   both the control flow and the live shared definitions have been checked. */
typedef struct {
  uint32_t *words;
  size_t capacity;
} Words01;

typedef struct {
  Block01 *blocks;
  uint32_t *work;
  uint32_t capacity;
  uint32_t *readers, reader_capacity;
} Graph01;

/* Only storage crosses function boundaries. Each value and emitted type is
   written before use, including forward declarations. */
typedef struct {
  Graph01 graph;
  Words01 operands;
  Value01 *values;
  unsigned char *result_types;
  uint32_t capacity, result_capacity;
} Scratch01;

/* The builtins that an image refers to, each once in the order of the first reference.
 * SEEN has a bit for each of the first ids, which include all that exist. */
typedef struct {
  uint32_t *ids;
  uint32_t count, capacity;
  uint64_t seen[16];
} Builtins01;

/* What a resident image keeps for lazy per-function decoding: the wire
   signature table, the retained import bindings and byte blobs, and where
   the two string pools split. Owned by the program, freed at disposal. */
typedef struct ZxImageReader {
  const unsigned char *image;
  size_t size;
  Signature01 *sig;
  Binding01 *imports;
  Blob01 *blobs;
  uint32_t sig_count, import_count, blob_count, text;
  Builtins01 builtins;
  Scratch01 scratch;
  uint32_t scratch_busy;
} ZxImageReader;

typedef struct {
  Graph01 *graph;
  Words01 *operands;
  size_t used;
  Reader *in;
  ZxRuntime *runtime;
  Binding01 *imports;
  uint32_t import_count;
  Blob01 *blobs;
  ZxProgram *program;
  ZxFunction *fn;
  Signature01 signature;
  Value01 *values;
  uint32_t count, capacity, block, blocks, text, reg, code_capacity;
  uint32_t base, declared, position;
  uint32_t *ends;      /* per temporary, the position of its last use */
  uint32_t first_home; /* the register of the first persistent home */
  uint32_t *pending_operands;
  Use01 *uses;
  uint32_t use_count, use_capacity;
  size_t body_start;
  int initializer, environment, shared, references;
  /* The image has lines, perhaps also of this function. */
  int lines;
  /* Set once a value or effect falls outside bool, integer and float. */
  int nonscalar;
  /* Result type of each emitted instruction, and the first instruction
     emitted for the operation being decoded. */
  unsigned char *result_types;
  uint32_t op_start, result_capacity;
  ZxSsaDominator *dom;
  Block01 *cfg;
  /* For each shared register, the blocks in which it holds a value, then those that
   * such a value enters. The last word is 0 without a value to free yet, 1 with one,
   * else 2 and the block whose scope exit freed it. */
  uint32_t **homes, home_count;
} Decode01;

static void borrow_scratch01(Decode01 *d, Scratch01 *s) {
  d->graph = &s->graph;
  d->operands = &s->operands;
  d->values = s->values;
  d->capacity = s->capacity;
  d->result_types = s->result_types;
  d->result_capacity = s->result_capacity;
}

static void return_scratch01(Scratch01 *s, const Decode01 *d) {
  s->values = d->values;
  s->capacity = d->capacity;
  s->result_types = d->result_types;
  s->result_capacity = d->result_capacity;
}

static void free_scratch01(Scratch01 *s) {
  free(s->values);
  free(s->result_types);
  free(s->operands.words);
  free(s->graph.blocks);
  free(s->graph.work);
  free(s->graph.readers);
  *s = (Scratch01){0};
}

/* Do not let a large function pin its peak working set for the image's
   lifetime. The parallel-copy scheduler stores three vectors per reader. */
static int retain_scratch01(const Scratch01 *s) {
  const Graph01 *g = &s->graph;
  uint64_t bytes = (uint64_t)g->capacity * (sizeof *g->blocks + sizeof *g->work) +
                   (uint64_t)g->reader_capacity * 3 * sizeof *g->readers +
                   (uint64_t)s->capacity * sizeof *s->values + s->result_capacity +
                   (uint64_t)s->operands.capacity * sizeof *s->operands.words;
  return bytes <= 128 * 1024;
}

static uint32_t vector01(Reader *in, uint32_t width) {
  uint32_t n = word(in);
  if (n > (in->length - in->at) / width) {
    refuse_image(IMAGE_UNCLEAR, "ZX01 truncated vector at byte %zu", in->at - 4);
  }
  return n;
}

/* Set while decoding an image whose digest a caller verified against a
   recorded value (checked once at install or by the launch digest store).
   The byte reads still run, so the decoder cannot desync; only the error
   branches are skipped. */
static int trusted01;

/* Some checks consume wire words. Evaluate the condition exactly once,
   even on a trusted header. Only a failed check needs a diagnostic call. */
static void invalid01(Reader *in, const char *message) {
  if (!trusted01) {
    refuse_image(IMAGE_UNCLEAR, "ZX01 %s at byte %zu", message, in->at);
  }
}

#define require01(reader, condition, message)                                          \
  do {                                                                                 \
    if (!(condition)) {                                                                \
      invalid01((reader), (message));                                                  \
    }                                                                                  \
  } while (0)

/* A number below LIMIT was in use once; its slot is never given away again. */
static void require_kept01(Reader *in, int ok, uint32_t number, uint32_t limit,
                           const char *message) {
  if (!ok && !trusted01) {
    refuse_image(number < limit ? IMAGE_OLDER : IMAGE_UNCLEAR, "ZX01 %s at byte %zu",
                 message, in->at);
  }
}

/* All passes consume exactly the same bounded byte records. A declaration or
 * binding scan borrows the operand span and reads only the fields it needs. */
static inline void instruction01(Reader *in, Zx01Instruction *item) {
  size_t span = zx01_decode_instruction(in->data + in->at, in->length - in->at, item);
  if (!span) {
    refuse_image(IMAGE_UNCLEAR, "ZX01 invalid instruction encoding at byte %zu",
                 in->at);
  }
  in->at += span;
}

static Zx01Block block01(Reader *in) {
  Zx01Block block;
  size_t span = zx01_decode_block(in->data + in->at, in->length - in->at, &block);
  if (!span) {
    refuse_image(IMAGE_UNCLEAR, "ZX01 invalid block encoding at byte %zu", in->at);
  }
  in->at += span;
  return block;
}

static void pad01(Reader *in) {
  while (in->at & 3) {
    if (in->at >= in->length || in->data[in->at++] != 0) {
      refuse_image(IMAGE_UNCLEAR, "ZX01 invalid block padding at byte %zu", in->at);
    }
  }
}

/* The length excludes its own word. A function needs five header words,
 * two one-byte block counts and a two-byte terminator. */
static size_t function_limit01(Reader *in, size_t start, uint32_t length) {
  if (length < 24 || (length & 3) || start > in->length ||
      length > in->length - start) {
    refuse_image(IMAGE_UNCLEAR, "ZX01 invalid function length at byte %zu", start - 4);
  }
  return start + length;
}

static Reader resident_body01(const unsigned char *data, size_t size, size_t body) {
  /* The header pass already verified this offset inside the resident image. */
  Reader in = {data, size, body};
  in.length = function_limit01(&in, body - 16, zx_image_word(data + body - 20));
  return in;
}

/* While a function is decoded, CODE_LINES has the number of the wire instruction that
 * each step came from. Turns it into the line, with the list at AT in the image. */
static void lines01(Reader *in, ZxFunction *f, size_t at) {
  if (!at) {
    free(f->code_lines);
    f->code_lines = NULL;
    return;
  }
  /* Loading checked the size and turned the first line into SOURCE_LINE. */
  uint32_t size = 0, line = 0;
  at += zx01_read_u32(in->data + at, in->length - at, &size);
  Zx01Lines list = {.end = in->data + at + size, .line = f->source_line};
  list.at = in->data + at + zx01_read_u32(in->data + at, size, &size);
  int more = zx01_next_line(&list);
  require01(in, more <= 0 || list.instruction || !f->debug_info, "misplaced line");
  for (uint32_t i = 0; i < f->length; i++) {
    while (more > 0 && list.instruction < f->code_lines[i]) {
      line = list.line;
      more = zx01_next_line(&list);
    }
    f->code_lines[i] = line;
  }
  require01(in, !more, "invalid lines");
}

/* The table of lines, which is the last one. Undecoded bodies read theirs later. */
static void line_table01(Reader *in, ZxProgram *p) {
  uint32_t size = word(in), first = 0;
  require01(in, size > p->function_count && size <= in->length - in->at,
            "invalid table of lines");
  Reader table = {in->data, in->at + size, in->at};
  for (uint32_t i = 0; i < p->function_count; i++) {
    ZxFunction *f = &p->functions[i];
    Zx01Lines list;
    size_t span =
        zx01_open_lines(table.data + table.at, table.length - table.at, &first, &list);
    require01(in, span != 0, "invalid list of lines");
    size_t at = span > 1 ? table.at : 0;
    f->source_line = at ? first : 0;
    if (f->body) {
      f->lines = at;
    } else {
      lines01(&table, f, at);
    }
    table.at += span;
  }
  require01(in, table.at == table.length, "trailing lines");
  in->at = table.at;
  pad01(in);
}

static void function_end01(Reader *in) {
  if (in->at != in->length) {
    refuse_image(IMAGE_UNCLEAR, "ZX01 function length mismatch at byte %zu", in->at);
  }
}

static uint32_t index01(Reader *in, uint32_t limit) {
  uint32_t i = word(in);
  require01(in, i < limit, "invalid table index");
  return i;
}

static void *grow01(void *old, uint32_t *capacity, size_t width) {
  if (*capacity >= UINT32_MAX / 2 || *capacity > SIZE_MAX / width / 2) {
    zx_error("ZX01 graph limit exceeded");
  }
  *capacity = *capacity ? *capacity * 2 : 16;
  void *p = realloc(old, *capacity * width);
  if (!p) {
    zx_error("out of memory");
  }
  return p;
}

static uint32_t *emit01(Decode01 *d, uint32_t op, uint32_t n) {
  ZxFunction *f = d->fn;
  if (f->length == d->code_capacity) {
    f->code = grow01(f->code, &d->code_capacity, sizeof *f->code);
    if (d->lines) {
      uint32_t *lines =
          realloc(f->code_lines, d->code_capacity * sizeof *f->code_lines);
      if (!lines) {
        zx_error("out of memory");
      }
      f->code_lines = lines;
    }
    if (d->code_capacity > d->result_capacity) {
      unsigned char *types = realloc(d->result_types, d->code_capacity);
      if (!types) {
        zx_error("out of memory");
      }
      d->result_types = types;
      d->result_capacity = d->code_capacity;
    }
  }
  d->result_types[f->length] = 0;
  Words01 *pool = d->operands;
  size_t limit = SIZE_MAX / sizeof(uint32_t);
  require01(d->in, n <= limit - d->used, "operand limit");
  size_t end = d->used + n;
  if (end > pool->capacity) {
    size_t size = end <= limit / 2 ? end * 2 : end;
    uint32_t *words = realloc(pool->words, size * sizeof *words);
    if (!words) {
      zx_error("out of memory");
    }
    pool->capacity = size;
    pool->words = words;
  }
  if (f->code_lines) {
    f->code_lines[f->length] = d->position;
  }
  f->code[f->length++] = (ZxInstruction){op, n, NULL};
  d->used = end;
  /* The result is valid only until the next emit. */
  return pool->words + (end - n);
}

/* Only cross-block uses need a persistent dominator tree in production. */
static ZxSsaDominator *dominators01(Decode01 *d) {
  ZxSsaBlock *blocks = alloc(d->blocks, sizeof *blocks);
  for (uint32_t i = 0; i < d->blocks; i++) {
    blocks[i].count = d->cfg[i].count;
    memcpy(blocks[i].edges, d->cfg[i].edges, sizeof blocks[i].edges);
  }
  const char *error;
  ZxSsaDominator *dom = zx_ssa_dominators(blocks, d->blocks, &error);
  free(blocks);
  if (!dom) {
    refuse_image(IMAGE_UNCLEAR, "ZX01 %s at byte %zu", error, d->in->at);
  }
  return dom;
}

static void move01(Decode01 *d, uint32_t to, uint32_t from, uint32_t type);

/* Whether OP gives a value that the program holds anyway, or no memory. */
static int constant01(uint32_t op) {
  return op == ZX_OP_STRING || op == ZX_OP_NUMBER || op == ZX_OP_BOOLEAN ||
         op == ZX_OP_UNDEFINED || op == ZX_OP_NATIVE || op == ZX_OP_BUILTIN;
}

/* Each new scratch lifetime begins with a write. At scope exit only slots
   that may still hold heap references need to be cleared. */
static void reference01(Decode01 *d, uint32_t slot) {
  Block01 *block = &d->cfg[d->block];
  if (slot >= block->scratch && slot != UINT32_MAX) {
    block->scratch = slot + 1;
  }
}

static int scalar_slot01(const ZxProgram *p, uint32_t module, uint32_t slot) {
  const ZxModule *m = &p->modules[module];
  return m->types && zx01_scalar(m->types[slot]);
}

static void define01(Decode01 *d, const Result01 *v) {
  if (d->count == d->capacity) {
    d->values = grow01(d->values, &d->capacity, sizeof *d->values);
  }
  if (d->fn->length > d->op_start) {
    d->result_types[d->fn->length - 1] = (unsigned char)v->type;
  }
  Value01 *entry = &d->values[d->count];
  if (d->count >= d->declared) {
    entry->last = entry->shared.uses = 0;
  } else if (d->dom && entry->shared.saved) {
    uint32_t made = ZX_OP_MOVE;
    /* An emitted definition writes its result in operand zero of the last
       instruction. The home is disjoint from every input live here. Block
       parameters already arrive in their homes. Aliases may need a copy. */
    if (d->fn->length > d->op_start) {
      const ZxInstruction *last = &d->fn->code[d->fn->length - 1];
      made = last->op;
      d->operands->words[d->used - last->count] = entry->shared.saved - 1;
    } else {
      move01(d, entry->shared.saved - 1, v->slot, v->type);
    }
    if (!zx01_scalar(v->type) && !constant01(made)) {
      uint32_t home = entry->shared.saved - 1 - d->first_home;
      d->homes[home][2 * ((d->blocks + 31) / 32)] = 1;
    }
  }
  if (d->ends && v->type != ZX01_CELL && v->slot >= (d->block ? d->base : 0) &&
      v->slot < d->reg) {
    /* BOX and proven UNBOX can alias an existing slot. Extend its lifetime
       rather than replacing the lifetime of the original definition. */
    uint32_t end = entry->shared.saved ? d->position : entry->last;
    if (end > d->ends[v->slot]) {
      d->ends[v->slot] = end;
    }
  }
  entry->block = d->block;
  entry->result = *v;
  d->count++;
  /* An encoder's undefined constant is unused or only a void return. */
  if (!zx01_scalar(v->type) && !v->undefined) {
    d->nonscalar = 1;
    /* Cell indices name locals or captures, not scratch registers. */
    if (v->type != ZX01_CELL) {
      reference01(d, v->slot);
    }
  }
}

/* A dominating block may be serialized after its use. Index declarations
   lazily, leaving full instruction validation to the regular decoder. */
static void declarations01(Decode01 *d) {
  Reader in = *d->in;
  in.at = d->body_start;
  uint32_t id = 0;
  for (uint32_t b = 0; b < d->blocks; ++b) {
    Zx01Block block = block01(&in);
    uint32_t params = block.parameters;
    for (uint32_t i = 0; i < params; ++i, ++id) {
      uint32_t type = block.types[i];
      if (id < d->count) {
        continue;
      }
      if (id == d->capacity) {
        d->values = grow01(d->values, &d->capacity, sizeof *d->values);
      }
      d->values[id] = (Value01){.result.type = type, .block = b};
    }
    uint32_t ops = block.count;
    for (uint32_t i = 0; i < ops; ++i) {
      Zx01Instruction item;
      instruction01(&in, &item);
      uint32_t op = item.op, type = item.type, n = item.count;
      if (type && id++ >= d->count) {
        if (id - 1 == d->capacity) {
          d->values = grow01(d->values, &d->capacity, sizeof *d->values);
        }
        Value01 *v = d->values + id - 1;
        *v = (Value01){.result.type = type, .block = b};
        if (op == ZX01_BOX && n == 1) {
          v->result.known = UINT8_MAX;
          v->result.slot = zx01_operand(&item, 0, 0);
        } else if (op == ZX01_INTRINSIC && n) {
          uint32_t operation = zx01_operand(&item, 0, 0);
          uint32_t selector = n > 1 ? zx01_operand(&item, 1, 0) : 0;
          v->result.known = zx01_intrinsic_type(operation, selector);
        }
      }
    }
    pad01(&in);
  }
  for (uint32_t i = d->count; i < id; ++i) {
    Value01 *v = d->values + i;
    if (v->result.known == UINT8_MAX) {
      require01(d->in, v->result.slot < id, "undefined box input");
      v->result.known = d->values[v->result.slot].result.type;
      v->result.slot = 0;
    }
  }
  d->declared = id;
}

static uint32_t value_type01(Decode01 *d, uint32_t i, const char *message) {
  if (i >= d->count) {
    if (!d->declared) {
      declarations01(d);
    }
    require01(d->in, i < d->declared && d->values[i].block > d->block, message);
  }
  return d->values[i].result.type;
}

/* Most operands need only a register. Resolve forward references before
   taking the entry address because declaration indexing can grow values. */
static uint32_t input_slot01(Decode01 *d, uint32_t i, uint32_t type) {
  if (i >= d->count) {
    value_type01(d, i, "undefined SSA input");
  }
  Value01 *entry = &d->values[i];
  uint32_t slot = entry->result.slot;
  require01(d->in, slot != UINT32_MAX, "argument pack requires projection");
  if (d->dom) {
    /* The entry dominates every reachable block. value_type01 already
       checked that a same-block definition precedes this use. */
    if (entry->block && entry->block != d->block) {
      require01(d->in, zx_ssa_dominates(d->dom, d->blocks, entry->block, d->block),
                "non-dominating SSA input");
    }
    if (entry->shared.saved) {
      /* Even local uses read the stable home after the defining operation. */
      slot = entry->shared.saved - 1;
    }
  } else {
    entry->last = d->position;
    if (entry->block && entry->block != d->block) {
      d->shared = 1;
      /* The liveness walk needs one use per block. All uses from the
       * current block are contiguous in this value's reverse list. */
      if (entry->result.type != ZX01_CELL &&
          (!entry->shared.uses || d->uses[entry->shared.uses - 1].block != d->block)) {
        if (d->use_count == d->use_capacity) {
          d->uses = grow01(d->uses, &d->use_capacity, sizeof *d->uses);
        }
        d->uses[d->use_count++] = (Use01){d->block, entry->shared.uses};
        entry->shared.uses = d->use_count;
      }
    }
  }
  require01(d->in, entry->result.type == type, "wrong operand type");
  return slot;
}

static Result01 input01(Decode01 *d, uint32_t i, uint32_t type) {
  uint32_t slot = input_slot01(d, i, type);
  Result01 result = d->values[i].result;
  result.slot = slot;
  return result;
}

static uint32_t reg01(Decode01 *d) {
  /* Reuse only between wire operations: an emitted operation may read its
     inputs after writing its destination, or expand to several IR records. */
  if (d->ends) {
    for (uint32_t n = d->block ? d->base : 0; n < d->reg; n++) {
      if (d->ends[n] < d->position) {
        d->ends[n] = d->position;
        return n;
      }
    }
  }
  uint32_t n = d->reg++;
  if (d->ends) {
    d->ends[n] = d->position;
  }
  if (d->reg > d->fn->registers) {
    d->fn->registers = d->reg;
  }
  return n;
}

/* i64 and f32 values, conversions other than i32 and f64 Number forms, and
   bit casts use the typed register operations. i32 and f64 keep the forms
   shared with existing i32 and Number operations. */
static int typed01(Decode01 *d, uint32_t op, uint32_t type, const uint32_t *a,
                   uint32_t n, Result01 *v) {
  Reader *in = d->in;
  uint32_t *out;
  if (op == ZX01_COMPARE) {
    if (n != 3) {
      return 0;
    }
    uint32_t operand = value_type01(d, a[1], "undefined comparison input");
    if (operand != ZX01_I64 && operand != ZX01_F32) {
      return 0;
    }
    require01(
        in,
        type == ZX01_BOOL &&
            (operand == ZX01_I64 ? a[0] < 10 : a[0] < 2 || (a[0] >= 10 && a[0] <= 13)),
        "invalid comparison predicate");
    uint32_t x = input_slot01(d, a[1], operand), y = input_slot01(d, a[2], operand);
    out = emit01(d, ZX_OP_TYPED_COMPARE, 5);
    out[0] = v->slot = reg01(d);
    out[1] = operand;
    out[2] = a[0];
    out[3] = x;
    out[4] = y;
    return 1;
  }
  if (op == ZX01_CONVERT || op == ZX01_BITS) {
    if (n != (op == ZX01_BITS ? 1u : 2u)) {
      return 0;
    }
    uint32_t source = a[n - 1], mode = op == ZX01_BITS ? 9 : a[0];
    uint32_t from = value_type01(d, source, "undefined conversion input");
    int ok;
    switch (mode) {
    case 0:
      ok = from == ZX01_I64 && type == ZX01_I32;
      break;
    case 1:
    case 2:
      ok = from == ZX01_I32 && type == ZX01_I64;
      break;
    case 3:
    case 4:
      ok = (from == ZX01_I32 || from == ZX01_I64) &&
           (type == ZX01_F32 || type == ZX01_F64);
      break;
    case 5:
    case 6:
      ok = (from == ZX01_F32 || from == ZX01_F64) &&
           (type == ZX01_I32 || type == ZX01_I64);
      break;
    case 7:
      ok = from == ZX01_F32 && type == ZX01_F64;
      break;
    case 8:
      ok = from == ZX01_F64 && type == ZX01_F32;
      break;
    case 9:
      /* Selector 9 is internal to bits, never a wire convert mode. */
      ok = op == ZX01_BITS && ((from == ZX01_I32 && type == ZX01_F32) ||
                               (from == ZX01_F32 && type == ZX01_I32) ||
                               (from == ZX01_I64 && type == ZX01_F64) ||
                               (from == ZX01_F64 && type == ZX01_I64));
      break;
    case 10:
      ok = (from == ZX01_F32 || from == ZX01_F64) && type == ZX01_I32;
      break;
    default:
      ok = 0;
    }
    require01(in, ok, "invalid conversion");
    uint32_t x = input_slot01(d, source, from);
    out = emit01(d, ZX_OP_TYPED_CONVERT, 5);
    out[0] = v->slot = reg01(d);
    out[1] = mode;
    out[2] = from;
    out[3] = type;
    out[4] = x;
    return 1;
  }
  int root = ZX01_FLOAT_UNARY(op);
  if (type != ZX01_I64 && type != ZX01_F32 && !(root && type == ZX01_F64)) {
    return 0;
  }
  int unary = op == ZX01_NEG || root;
  int ok = type == ZX01_I64 ? op == ZX01_NEG || (op >= ZX01_ADD && op <= ZX01_ASHR &&
                                                 op != ZX01_DIV && op != ZX01_FREM)
                            : unary || op == ZX01_ADD || op == ZX01_SUB ||
                                  op == ZX01_MUL || op == ZX01_DIV || op == ZX01_FREM;
  require01(in, ok && n == (unary ? 1u : 2u), "invalid typed operation");
  uint32_t x = input_slot01(d, a[0], type);
  uint32_t y = unary ? x : input_slot01(d, a[1], type);
  out = emit01(d, ZX_OP_TYPED, 5);
  out[0] = v->slot = reg01(d);
  out[1] = type;
  out[2] = op;
  out[3] = x;
  out[4] = y;
  return 1;
}

static void primitive01(Decode01 *d, uint32_t *a, uint32_t n, Result01 *v) {
  Reader *in = d->in;
  require01(in, n > 0, "missing intrinsic");
  uint32_t op = a[0];
  const char *roles = zx01_roles(op);
  require01(in, roles != NULL, "unknown intrinsic");
  int setter = zx01_setter(op);
  uint32_t argc = n - setter;
  int arity = zx_operand_counts[op];
  require01(in,
            (arity > 0 ? argc == (uint32_t)arity : argc >= (uint32_t)-arity) &&
                v->type == (setter ? ZX01_VOID : ZX01_DYN),
            "intrinsic signature mismatch");
  v->known = zx01_intrinsic_type(op, n > 1 ? a[1] : 0);
  switch (op) {
  case ZX_OP_GUARDED: {
    require_kept01(in, a[1] == ZX_GUARD_ITER_VALUE, a[1], ZX_GUARD_RIGHT_SHIFT + 1,
                   "unknown or retired guard selector");
    require01(in, n == 4, "invalid guarded operation");
    break;
  }
  case ZX_OP_ARITH:
    require01(in, a[1] <= 17 && n <= ZX01_ARITH_WORDS, "invalid arithmetic selector");
    break;
  case ZX_OP_UNARY:
    require01(in, a[1] <= 3 && n < ZX01_ARITH_WORDS, "invalid unary selector");
    break;
  case ZX_OP_BUILTIN:
    require_kept01(in, zx_wire_builtin_valid(a[1]), a[1], ZX_BUILTIN_COUNT,
                   "invalid builtin");
    break;
  case ZX_OP_OBJECT:
  case ZX_OP_SPREAD_ARRAY:
    require01(in, (n - 1) % 2 == 0, "invalid pair list");
    break;
  case ZX_OP_SPREAD_OBJECT:
    require01(in, (n - 1) % 3 == 0, "invalid spread entries");
    break;
  case ZX_OP_CALL_SPREAD:
    require01(in, (n - 2) % 2 == 0, "invalid spread arguments");
    break;
  case ZX_OP_METHOD_SPREAD:
    require01(in, (n - 3) % 2 == 0, "invalid spread arguments");
    break;
  }
  uint32_t *args = emit01(d, op, argc);
  if (!setter) {
    args[0] = v->slot = reg01(d);
  }
  for (uint32_t k = 1; k < n; k++) {
    uint32_t x = a[k];
    char role = zx01_role(op, roles, k - 1);
    if (role == 'v') {
      x = input_slot01(d, x, ZX01_DYN);
    }
    if (role == 'f') {
      require01(in, x < d->program->function_count, "invalid function operand");
    }
    if (role == 's' || (role == 'n' && x != UINT32_MAX)) {
      require01(in, x < d->text, "invalid text operand");
    }
    args[k - setter] = x;
  }
}

/* The first incoming edge can precede the target declaration. Record its
   signature, then check every predecessor and the declaration against it. */
static void signature01(Decode01 *d, Block01 *block, uint32_t n) {
  if (block->signature) {
    require01(d->in, n == block->params, "block parameter mismatch");
  } else {
    block->signature = 1;
    block->params = n;
    if (n) {
      block->types = alloc(n, sizeof *block->types);
    }
  }
}

static void parameter_type01(Decode01 *d, Block01 *b, unsigned i, uint32_t type) {
  require01(d->in,
            zx01_scalar(type) || type == ZX01_DYN || type == ZX01_TEXT ||
                type == ZX01_BYTES || type == ZX01_FN || type == ZX01_ARRAY ||
                type == ZX01_OBJECT || type == ZX01_NULL_VALUE,
            "unsupported block parameter type");
  require01(d->in, !b->types[i] || b->types[i] == type, "edge argument type mismatch");
  b->types[i] = type;
}

/* Choose the scratch parameter order once, from the first forward edge.
   Preserve identities before matching duplicates to remaining free slots. */
static void layout01(Block01 *b, uint32_t base, const uint32_t *src) {
  uint32_t n = b->params, i = 0;
  while (i < n && (src[i] - base >= n || src[i] - base == i)) {
    i++;
  }
  if (i == n) {
    return;
  }
  uint32_t *slots = b->slots = alloc(n, 2 * sizeof *slots);
  /* Valid parameter types are nonzero and mark occupied slots. */
  uint32_t *types = slots + n;
  for (i = 0; i < n; i++) {
    slots[i] = UINT32_MAX;
    if (src[i] - base == i) {
      slots[i] = i;
      types[i] = b->types[i];
    }
  }
  for (i = 0; i < n; i++) {
    uint32_t k = src[i] - base;
    if (k < n && !types[k]) {
      slots[i] = k;
      types[k] = b->types[i];
    }
  }
  for (uint32_t k = 0, j = 0; j < n; j++) {
    if (slots[j] == UINT32_MAX) {
      while (types[k]) {
        k++;
      }
      slots[j] = k;
      types[k++] = b->types[j];
    }
  }
}

static void edge01(Decode01 *d, uint32_t *edge) {
  uint32_t target = edge[0];
  require01(d->in, target && target < d->blocks, "invalid branch target");
  Block01 *block = &d->cfg[d->block], *dest = &d->cfg[target];
  block->edges[block->count++] = target;
  int first = !dest->signature;
  signature01(d, dest, edge[1]);
  for (unsigned i = 0; i < edge[1]; i++) {
    uint32_t id = edge[2 + i];
    uint32_t type = value_type01(d, id, "undefined edge argument");
    uint32_t slot = input_slot01(d, id, type);
    parameter_type01(d, dest, i, type);
    edge[2 + i] = slot;
  }
  /* On replay, a local parameter can keep its incoming home when no
     shared value occupies it in the target. Fix the choice before emitting
     the first incoming transfer or decoding the target, whichever comes first. */
  if (d->ends && target > d->block && !dest->seen) {
    dest->seen = 1;
    uint32_t words = (d->blocks + 31) / 32, bit = 1u << (target % 32);
    for (uint32_t i = 0; i < edge[1]; i++) {
      Value01 *v = &d->values[dest->first + i];
      uint32_t home = edge[2 + i] - d->first_home;
      if (!v->shared.saved && home < d->home_count && zx01_scalar(v->result.type) &&
          !(d->homes[home][target / 32] & bit)) {
        v->shared.saved = edge[2 + i] + 1;
        d->homes[home][target / 32] |= bit;
        d->homes[home][words + target / 32] |= bit;
      }
    }
  }
  if (first && d->block && edge[1] > 1) {
    layout01(dest, d->base, edge + 2);
  }
}

static void move01(Decode01 *d, uint32_t to, uint32_t from, uint32_t type) {
  if (from != to) {
    /* A parallel-copy cycle can leave a reference above the parameters. */
    if (!zx01_scalar(type)) {
      reference01(d, to);
    }
    uint32_t *args = emit01(d, ZX_OP_MOVE, 2);
    args[0] = to;
    args[1] = from;
    d->result_types[d->fn->length - 1] = (unsigned char)type;
  }
}

/* The parameter destinations can include both temporary slots and shared
   homes. Index the destinations so a source can find its outstanding writer
   without scanning the whole edge. Stale indices fail the slot check. */
static uint32_t writer01(const uint32_t *index, const uint32_t *slots, uint32_t n,
                         uint32_t limit, uint32_t source) {
  if (source >= limit) {
    return n;
  }
  uint32_t i = index[source];
  return i < n && slots[i] == source ? i : n;
}

/* Write slots whose old value has no readers, following each newly freed
   source. Remaining cycles can all reuse a single scratch slot. */
static uint32_t schedule01(Decode01 *d, const Block01 *dest, uint32_t base, uint32_t n,
                           uint32_t *src, uint32_t temp) {
  Graph01 *graph = d->graph;
  uint32_t limit = base + n;
  if (graph->reader_capacity < limit) {
    uint32_t *readers = alloc(limit, 3 * sizeof *readers);
    free(graph->readers);
    graph->readers = readers;
    graph->reader_capacity = limit;
  } else {
    memset(graph->readers, 0, n * sizeof *graph->readers);
  }
  uint32_t *readers = graph->readers;
  uint32_t *slots = readers + graph->reader_capacity,
           *index = slots + graph->reader_capacity;
  const uint32_t *types = dest->types;
  for (uint32_t i = 0; i < n; i++) {
    uint32_t saved = d->ends ? d->values[dest->first + i].shared.saved : 0;
    slots[i] = saved ? saved - 1 : base + (dest->slots ? dest->slots[i] : i);
    index[slots[i]] = i;
  }
  for (uint32_t i = 0; i < n; i++) {
    uint32_t k = writer01(index, slots, n, limit, src[i]);
    if (k < n) {
      readers[k]++;
    }
  }
  for (uint32_t i = 0; i < n; i++) {
    uint32_t k = i;
    while (!readers[k] && src[k] != slots[k]) {
      uint32_t next = writer01(index, slots, n, limit, src[k]);
      move01(d, slots[k], src[k], types[k]);
      src[k] = slots[k];
      if (next >= n) {
        break;
      }
      readers[next]--;
      k = next;
    }
  }
  uint32_t end = temp;
  for (uint32_t i = 0; i < n; i++) {
    if (src[i] == slots[i]) {
      continue;
    }
    require01(d->in, temp < UINT32_MAX, "edge register limit");
    end = temp + 1;
    move01(d, temp, src[i], types[i]);
    for (uint32_t k = writer01(index, slots, n, limit, src[i]); k != i;) {
      uint32_t next = writer01(index, slots, n, limit, src[k]);
      move01(d, slots[k], src[k], types[k]);
      src[k] = slots[k];
      k = next;
    }
    move01(d, slots[i], temp, types[i]);
  }
  return end;
}

/* Deliver block arguments directly to their final slots. A shared parameter
   already in its home requires no copy on either side of the edge. */
static void transfer01(Decode01 *d, uint32_t *edge) {
  uint32_t n = edge[1];
  if (!n) {
    return;
  }
  uint32_t base = d->block || d->ends ? d->base : d->reg;
  require01(d->in, n <= UINT32_MAX - base, "edge register limit");
  uint32_t temp = d->reg > base + n ? d->reg : base + n;
  temp = schedule01(d, &d->cfg[edge[0]], base, n, edge + 2, temp);
  if (temp > d->fn->registers) {
    d->fn->registers = temp;
  }
}

/* A scope exit also ends the shared values that do not enter TARGET. In a loop the
 * next turn overwrites them. */
static void clear_homes01(Decode01 *d, uint32_t target) {
  if (d->cfg[d->block].looped) {
    return;
  }
  uint32_t first = d->first_home;
  uint32_t words = (d->blocks + 31) / 32, bit = 1u << (target % 32);
  for (uint32_t i = 0, dead = 0; i <= d->home_count; i++) {
    uint32_t *home = i < d->home_count ? d->homes[i] : NULL;
    uint32_t *held = home ? home + 2 * words : NULL;
    if (home && *held && !(home[words + target / 32] & bit) &&
        (*held == 1 || !zx_ssa_dominates(d->dom, d->blocks, *held - 2, d->block))) {
      *held = d->block + 2;
      dead++;
    } else if (dead) {
      uint32_t *range = emit01(d, ZX_OP_CLEAR, 2);
      range[0] = first + i - dead;
      range[1] = dead;
      dead = 0;
    }
  }
}

static void decode_op01(Decode01 *d, int last) {
  Reader *in = d->in;
  /* A one-byte operand width and an inline count fit in one checked word.
     Bytes beyond the instruction are never consumed. Extended counts and
     wider operands still require canonical encoding checks. */
  uint32_t small[8], *a = small, op, type, n;
  uint32_t word = in->length - in->at >= 4 ? zx_image_word(in->data + in->at) : 0xffff;
  if (!(word & 0x3000) && (word & 0xc000) != 0xc000) {
    op = word & 127;
    type = (word >> 7) & 31;
    n = (word >> 14) & 3;
    in->at += 2 + n;
    require01(in, (op >= ZX01_JUMP) == last, "misplaced terminator");
    uint32_t x = (word >> 16) & 255, y = word >> 24;
    if (zx01_uses_distances(op)) {
      x = zx01_distance(d->count, x);
      y = zx01_distance(d->count, y);
    }
    small[0] = x;
    small[1] = y;
  } else {
    Zx01Instruction item;
    instruction01(in, &item);
    op = item.op;
    type = item.type;
    n = item.count;
    require01(in, (op >= ZX01_JUMP) == last, "misplaced terminator");
    if (n > 8) {
      d->pending_operands = a = alloc(n, sizeof *a);
    }
    zx01_operands(&item, d->count, a);
  }
  d->op_start = d->fn->length;
  d->position++;
  if (last && !d->block && d->ends) {
    /* Only entry definitions used after entry need fixed slots. Other entry
       results die at its edge, whose copies may reuse their scratch slots. */
    d->base = d->home_count ? d->first_home + d->home_count : 0;
    for (uint32_t i = 0; i < d->count; i++) {
      Value01 *value = &d->values[i];
      if (value->result.type != ZX01_CELL && value->result.slot != UINT32_MAX &&
          value->last > d->position && value->result.slot >= d->base) {
        d->base = value->result.slot + 1;
      }
    }
  }
  Result01 v = {.type = type};
  uint32_t *out;
#define SHAPE(t, len)                                                                  \
  require01(in, type == ZX01_##t && n == (len), "instruction signature mismatch")
#define SLOT(i, t) input_slot01(d, a[i], ZX01_##t)
#define VALUE(i, t) input01(d, a[i], ZX01_##t)
  switch (op) {
  case ZX01_LINE:
    SHAPE(VOID, 1);
    emit01(d, ZX_OP_LINE, 1)[0] = a[0];
    break;
  case ZX01_DEBUG_INFO:
    require01(in,
              !type && !d->block && !d->fn->length && n >= 2 &&
                  ((d->signature.pack == 1 && n - 2 < d->fn->captures) ||
                   (!d->signature.result && !d->signature.arity && n == 2)),
              "invalid function debug metadata");
    for (uint32_t i = 2; i < n; i++) {
      require01(in, a[i] < d->text, "invalid capture debug name");
    }
    /* The second pass over a body with shared registers comes here again. */
    free(d->fn->debug_info);
    d->fn->debug_info = alloc(n, sizeof *a);
    memcpy(d->fn->debug_info, a, (size_t)n * sizeof *a);
    d->fn->debug_info_count = n;
    break;
  case ZX01_DEBUG_SCOPE: {
    require01(in, !type && n >= 2 && !(n & 1) && d->fn->length && d->fn->debug_info,
              "invalid debug scope");
    uint32_t *scope = alloc(n, sizeof *scope);
    memcpy(scope, a, (size_t)n * sizeof *a);
    for (uint32_t i = 2; i < n; i += 2) {
      Result01 cell = input01(d, a[i + 1], ZX01_CELL);
      require01(in, a[i] < d->text && !cell.capture && cell.slot <= UINT32_MAX / 2,
                "invalid debug local");
      scope[i + 1] = (cell.slot << 1) | 1;
    }
    if (!d->fn->debug_scope) {
      d->fn->debug_scope = scope;
      d->fn->debug_scope_len = n;
    } else {
      free(scope);
    }
    break;
  }
  case ZX01_ENV_CELL:
    SHAPE(CELL, 0);
    require01(in, d->initializer && !d->block && !d->environment,
              "invalid chunk environment cell");
    /* A chunk can change its own environment through module() or setfenv().
       The initializer closure and all its instructions share this one cell. */
    d->environment = 1;
    v.capture = 1;
    v.slot = 0;
    break;
  case ZX01_UNDEFINED:
  case ZX01_NULL:
    SHAPE(DYN, 0);
    v.undefined = op == ZX01_UNDEFINED;
    emit01(d, op == ZX01_NULL ? ZX_OP_NULL : ZX_OP_UNDEFINED, 1)[0] = v.slot = reg01(d);
    break;
  case ZX01_CONST:
    if (type == ZX01_I64 || type == ZX01_F32) {
      require01(in, n == (type == ZX01_I64 ? 2u : 1u),
                "instruction signature mismatch");
      out = emit01(d, ZX_OP_TYPED_CONST, 4);
      out[0] = v.slot = reg01(d);
      out[1] = type;
      out[2] = a[0];
      out[3] = type == ZX01_I64 ? a[1] : 0;
      break;
    }
    if (type == ZX01_I32) {
      SHAPE(I32, 1);
      double value = a[0];
      uint64_t bits;
      memcpy(&bits, &value, sizeof bits);
      out = emit01(d, ZX_OP_NUMBER, 3);
      out[0] = v.slot = reg01(d);
      out[1] = (uint32_t)bits;
      out[2] = (uint32_t)(bits >> 32);
      break;
    }
    if (type == ZX01_BOOL) {
      SHAPE(BOOL, 1);
      require01(in, a[0] < 2, "invalid Boolean");
    } else {
      SHAPE(F64, 2);
    }
    out = emit01(d, type == ZX01_BOOL ? ZX_OP_BOOLEAN : ZX_OP_NUMBER, n + 1);
    out[0] = v.slot = reg01(d);
    memcpy(out + 1, a, n * 4);
    break;
  case ZX01_STRING:
    require01(in, n == 1 && type == ZX01_TEXT, "invalid literal type");
    require01(in, a[0] < d->text, "invalid literal");
    out = emit01(d, ZX_OP_STRING, 2);
    out[0] = v.slot = reg01(d);
    out[1] = a[0];
    break;
  case ZX01_CALL: {
    d->references = 1;
    require01(in, n && n <= (UINT32_MAX - 1) / 2 && a[0] < d->program->function_count,
              "invalid direct call");
    /* Keep argument types after the execution operands until forward targets
       have been decoded. The runtime receives only registers and the ID. */
    out = emit01(d, ZX_OP_DIRECT, 2 * n + 1);
    out[0] = v.slot = reg01(d);
    out[1] = a[0];
    out[n + 1] = type;
    for (uint32_t i = 1; i < n; ++i) {
      uint32_t argument = value_type01(d, a[i], "undefined direct argument");
      out[i + 1] = input_slot01(d, a[i], argument);
      out[n + 1 + i] = argument;
    }
    break;
  }
  case ZX01_RESOURCE:
    d->references = 1;
    SHAPE(BYTES, 1);
    out = emit01(d, ZX_OP_RESOURCE, 2);
    out[0] = v.slot = reg01(d);
    out[1] = a[0];
    break;
  case ZX01_HOST_BIND:
    SHAPE(FN, 1);
    require01(in, zx_capability_reference(a[0], d->import_count, n, type),
              "invalid host binding");
    out = emit01(d, d->imports[a[0]].op, 2);
    out[0] = v.slot = reg01(d);
    out[1] = d->imports[a[0]].name;
    break;
  case ZX01_RENEW: {
    SHAPE(VOID, 2);
    Result01 cell = VALUE(0, CELL);
    require01(in, !cell.capture, "cannot renew a capture");
    out = emit01(d, ZX_OP_LOCAL_NEW, 2);
    out[0] = cell.slot;
    out[1] = SLOT(1, DYN);
    break;
  }
  case ZX01_BOX:
    SHAPE(DYN, 1);
    v.known = value_type01(d, a[0], "undefined box input");
    require01(in, v.known != ZX01_CELL && v.known != ZX01_DYN && v.known != ZX01_I64,
              "invalid box");
    v.slot = input_slot01(d, a[0], v.known);
    break;
  case ZX01_UNBOX: {
    require01(in, n == 1 && type, "invalid unbox");
    Result01 boxed = VALUE(0, DYN);
    if (boxed.known == type) {
      v.slot = boxed.slot;
      break;
    }
    /* An unproven input keeps the exact tag check at run time. */
    require01(in, type == ZX01_F64 || type == ZX01_BOOL, "unproven unbox");
    out = emit01(d, ZX_OP_TYPED_UNBOX, 3);
    out[0] = v.slot = reg01(d);
    out[1] = type;
    out[2] = boxed.slot;
    break;
  }
  case ZX01_BITS:
    require01(in, typed01(d, op, type, a, n, &v), "invalid bit cast");
    break;
  case ZX01_LOAD: {
    require01(in, n == 2 && a[0] < ZX_LOAD_KINDS && type == zx01_load_type(a[0]),
              "invalid load");
    uint32_t address = SLOT(1, I32);
    out = emit01(d, ZX_OP_TYPED_LOAD, 3);
    out[0] = v.slot = reg01(d);
    out[1] = a[0];
    out[2] = address;
    break;
  }
  case ZX01_STORE: {
    require01(in, n == 3 && !type && a[0] < ZX_STORE_KINDS, "invalid store");
    uint32_t address = SLOT(1, I32);
    uint32_t value = input_slot01(d, a[2], zx01_store_type(a[0]));
    out = emit01(d, ZX_OP_TYPED_STORE, 3);
    out[0] = a[0];
    out[1] = address;
    out[2] = value;
    break;
  }
  case ZX01_MEMORY: {
    uint32_t types[3], result, operands[3];
    uint32_t count = n ? zx01_memory_shape(a[0], types, &result) : 0;
    require01(in, count && n == count + 1 && type == result,
              "invalid memory operation");
    for (uint32_t k = 0; k < 3; k++) {
      operands[k] = k < count ? input_slot01(d, a[k + 1], types[k]) : operands[0];
    }
    out = emit01(d, ZX_OP_TYPED_MEMORY, 5);
    out[0] = v.slot = reg01(d);
    out[1] = a[0];
    memcpy(out + 2, operands, sizeof operands);
    break;
  }
  case ZX01_SELECT: {
    require01(in, n == 3 && type && type != ZX01_CELL, "invalid select");
    uint32_t c = SLOT(0, BOOL);
    uint32_t x = input_slot01(d, a[1], type), y = input_slot01(d, a[2], type);
    out = emit01(d, ZX_OP_TYPED_SELECT, 4);
    out[0] = v.slot = reg01(d);
    out[1] = c;
    out[2] = x;
    out[3] = y;
    break;
  }
  case ZX01_ADD:
  case ZX01_SUB:
  case ZX01_MUL:
  case ZX01_DIV:
  case ZX01_FREM:
    if (typed01(d, op, type, a, n, &v)) {
      break;
    }
    if (op == ZX01_DIV || op == ZX01_FREM || type == ZX01_F64) {
      SHAPE(F64, 2);
      out = emit01(d, ZX_OP_ARITH, 4);
      out[0] = v.slot = reg01(d);
      out[1] = op == ZX01_DIV ? 3 : op == ZX01_FREM ? 4 : op - ZX01_ADD;
      out[2] = SLOT(0, F64);
      out[3] = SLOT(1, F64);
      break;
    }
    /* fall through */
  case ZX01_SDIV:
  case ZX01_UDIV:
  case ZX01_SREM:
  case ZX01_UREM:
  case ZX01_BAND:
  case ZX01_BOR:
  case ZX01_XOR:
  case ZX01_SHL:
  case ZX01_LSHR:
  case ZX01_ASHR:
  case ZX01_NEG:
  case ZX01_FLOOR:
  case ZX01_CEIL:
  case ZX01_TRUNC:
  case ZX01_SQRT:
  case ZX01_NOT:
  case ZX01_COMPARE:
  case ZX01_CONVERT: {
    if (typed01(d, op, type, a, n, &v)) {
      break;
    }
    uint32_t x, y, mode = 0;
    if (op == ZX01_NOT || (op == ZX01_NEG && type == ZX01_F64)) {
      require01(in, n == 1 && type == (op == ZX01_NOT ? ZX01_BOOL : ZX01_F64),
                "invalid unary type");
      out = emit01(d, ZX_OP_UNARY, 3);
      out[0] = v.slot = reg01(d);
      out[1] = op == ZX01_NEG;
      out[2] = input_slot01(d, a[0], type);
      break;
    }
    if (op == ZX01_CONVERT) {
      require01(in,
                n == 2 && a[0] >= 3 && a[0] <= 6 &&
                    type == (a[0] <= 4 ? ZX01_F64 : ZX01_I32),
                "invalid i32 conversion");
      mode = a[0];
      x = y = input_slot01(d, a[1], mode <= 4 ? ZX01_I32 : ZX01_F64);
    } else if (op == ZX01_COMPARE) {
      SHAPE(BOOL, 3);
      uint32_t operand = value_type01(d, a[1], "undefined comparison input");
      if (operand == ZX01_BOOL) {
        require01(in, a[0] < 2, "invalid comparison predicate");
        uint32_t x = input_slot01(d, a[1], operand), y = input_slot01(d, a[2], operand);
        out = emit01(d, ZX_OP_TYPED_COMPARE, 5);
        out[0] = v.slot = reg01(d);
        out[1] = ZX01_BOOL;
        out[2] = a[0];
        out[3] = x;
        out[4] = y;
        break;
      }
      if (operand == ZX01_F64) {
        require01(in, a[0] < 2 || (operand == ZX01_F64 && a[0] >= 10 && a[0] <= 13),
                  "invalid comparison predicate");
        out = emit01(d, ZX_OP_ARITH, 4);
        out[0] = v.slot = reg01(d);
        out[1] = a[0] < 2 ? 6 + a[0] : a[0] - 2;
        out[2] = input_slot01(d, a[1], operand);
        out[3] = input_slot01(d, a[2], operand);
        break;
      }
      require01(in, a[0] < 10, "invalid i32 predicate");
      mode = a[0];
      x = SLOT(1, I32);
      y = SLOT(2, I32);
    } else {
      SHAPE(I32, op == ZX01_NEG ? 1u : 2u);
      x = SLOT(0, I32);
      y = op == ZX01_NEG ? x : SLOT(1, I32);
    }
    out = emit01(d, ZX_OP_I32, 5);
    out[0] = v.slot = reg01(d);
    out[1] = op;
    out[2] = mode;
    out[3] = x;
    out[4] = y;
    break;
  }
  case ZX01_GLOBAL_GET:
  case ZX01_GLOBAL_SET: {
    int set = op == ZX01_GLOBAL_SET;
    require01(in, n == (set ? 3 : 2) && a[0] < d->program->module_count,
              "invalid global");
    ZxModule *m = &d->program->modules[a[0]];
    require01(in, a[1] < m->slots, "invalid global slot");
    uint32_t slot_type = m->types ? m->types[a[1]] : ZX01_DYN;
    require01(in, type == (set ? ZX01_VOID : slot_type), "invalid global type");
    if (a[0] != d->fn->module) {
      uint32_t i = 0;
      while (i < m->export_count && m->exports[i].slot != a[1]) {
        i++;
      }
      if (set || i == m->export_count) {
        refuse_image(IMAGE_UNCLEAR,
                     "ZX01 private global %u.%u from module %u (write=%d)", a[0], a[1],
                     d->fn->module, set);
      }
    }
    out = emit01(d, set ? ZX_OP_GLOBAL_SET : ZX_OP_GLOBAL_GET, 3);
    if (!set) {
      *out++ = v.slot = reg01(d);
    }
    out[0] = a[0];
    out[1] = a[1];
    if (set) {
      out[2] = input_slot01(d, a[2], slot_type);
    }
    break;
  }
  case ZX01_NEW: {
    SHAPE(CELL, 1);
    v.slot = d->fn->locals++;
    Result01 initial = VALUE(0, DYN);
    /* Entry executes once. Frame allocation has already cleared all slots
     * above the positional parameters to the undefined value. */
    if (!d->block && initial.undefined) {
      break;
    }
    out = emit01(d, ZX_OP_LOCAL_NEW, 2);
    out[0] = v.slot;
    out[1] = initial.slot;
    break;
  }
  case ZX01_CAPTURE:
    SHAPE(CELL, 1);
    require01(in, a[0] < d->fn->captures, "invalid capture");
    v.slot = a[0];
    v.capture = 1;
    break;
  case ZX01_GET:
  case ZX01_SET: {
    int set = op == ZX01_SET;
    require01(in, n == (set ? 2 : 1) && type == (set ? ZX01_VOID : ZX01_DYN),
              "invalid cell operation");
    Result01 cell = VALUE(0, CELL);
    out = emit01(d,
                 cell.capture ? (set ? ZX_OP_CAPTURE_SET : ZX_OP_CAPTURE_GET)
                              : (set ? ZX_OP_LOCAL_SET : ZX_OP_LOCAL_GET),
                 2);
    if (set) {
      out[0] = cell.slot;
      out[1] = SLOT(1, DYN);
    } else {
      out[0] = v.slot = reg01(d);
      out[1] = cell.slot;
    }
    break;
  }
  case ZX01_CLOSURE: {
    d->references = 1;
    require01(in, n && type == ZX01_FN && a[0] < d->program->function_count,
              "invalid closure");
    for (uint32_t i = 1; i < n; i++) {
      Result01 cell = VALUE(i, CELL);
      out = emit01(d, cell.capture ? ZX_OP_CELL_CAPTURE : ZX_OP_CELL_LOCAL, 2);
      out[0] = a[i] = reg01(d);
      reference01(d, a[i]);
      out[1] = cell.slot;
    }
    out = emit01(d, ZX_OP_CLOSURE, n + 1);
    out[0] = v.slot = reg01(d);
    memcpy(out + 1, a, n * 4);
    break;
  }
  case ZX01_ARGUMENT:
  case ZX01_REST:
    SHAPE(DYN, 2);
    require01(in, d->signature.pack && a[0] == 0, "invalid argument pack");
    out = emit01(d, op == ZX01_ARGUMENT ? ZX_OP_ARGUMENT : ZX_OP_VARARGS, 2);
    out[0] = v.slot = reg01(d);
    out[1] = a[1];
    break;
  case ZX01_INTRINSIC:
    d->references = 1;
    primitive01(d, a, n, &v);
    break;
  case ZX01_BRANCH: {
    require01(in, !type && n >= 5 && a[2] <= n - 5 && a[4 + a[2]] == n - 5 - a[2],
              "invalid branch argument vectors");
    uint32_t condition = SLOT(0, BOOL), *yes = a + 1, *no = a + 3 + a[2];
    edge01(d, yes);
    edge01(d, no);
    if (d->fn->length > d->cfg[d->block].start && d->block && !yes[1] && !no[1]) {
      ZxInstruction *prev = &d->fn->code[d->fn->length - 1];
      uint32_t *args = d->operands->words + (d->used - prev->count);
      /* Swapping edges can remove a block-local NOT. A shared result lives
         below the scratch base and still needs its write for later blocks,
         even if the branch reads it through a BOX/UNBOX alias. */
      if (prev->op == ZX_OP_UNARY && !args[1] && args[0] == condition &&
          condition >= d->base) {
        condition = args[2];
        d->used -= prev->count;
        d->fn->length--;
        yes = a + 3;
        no = a + 1;
      }
    }
    out = emit01(d, ZX_OP_BRANCH, 2);
    out[0] = condition;
    out[1] = no[0];
    size_t destination = d->used - 1;
    transfer01(d, yes);
    if (no[1] || yes[0] != d->block + 1) {
      emit01(d, ZX_OP_JUMP, 1)[0] = yes[0];
    }
    if (no[1]) {
      /* An internal destination is an instruction offset above the range of
         block ids. Branch argument transfers run only on the chosen edge. */
      require01(in, d->fn->length <= UINT32_MAX - d->blocks, "edge offset limit");
      d->operands->words[destination] = d->blocks + d->fn->length;
      transfer01(d, no);
      if (no[0] != d->block + 1) {
        emit01(d, ZX_OP_JUMP, 1)[0] = no[0];
      }
    }
    break;
  }
  case ZX01_SCOPE_EXIT:
  case ZX01_JUMP:
    require01(in, !type && n >= 2 && a[1] == n - 2, "invalid jump arguments");
    edge01(d, a);
    transfer01(d, a);
    if (op == ZX01_SCOPE_EXIT) {
      require01(in, d->block != 0, "scope exit from entry");
      uint32_t *range = emit01(d, ZX_OP_CLEAR, 2);
      range[0] = a[1];
      range[1] = 0;
      d->cfg[d->block].clear = d->fn->length;
      clear_homes01(d, a[0]);
    }
    if (a[0] != d->block + 1) {
      emit01(d, ZX_OP_JUMP, 1)[0] = a[0];
    }
    break;
  case ZX01_RETURN:
    require01(in, !type && n == (d->signature.result ? 1u : 0u), "wrong return type");
    if (!n) {
      v.slot = reg01(d);
      emit01(d, ZX_OP_UNDEFINED, 1)[0] = v.slot;
    }
    emit01(d, ZX_OP_RETURN, 1)[0] =
        n ? input_slot01(d, a[0], d->signature.result) : v.slot;
    break;
  case ZX01_THROW:
    SHAPE(VOID, 1);
    emit01(d, ZX_OP_THROW, 1)[0] = SLOT(0, DYN);
    break;
  default:
    refuse_image(IMAGE_UNCLEAR, "ZX01 unsupported opcode %u at byte %zu", op, in->at);
  }
#undef SHAPE
#undef SLOT
#undef VALUE
  if (type) {
    define01(d, &v);
  } else if (op != ZX01_JUMP && op != ZX01_BRANCH && op != ZX01_RETURN &&
             op != ZX01_LINE && op != ZX01_SCOPE_EXIT && op != ZX01_CALL &&
             op != ZX01_STORE && op != ZX01_MEMORY &&
             (op != ZX01_GLOBAL_SET || !scalar_slot01(d->program, a[0], a[1]))) {
    d->nonscalar = 1;
  }
  if (a != small) {
    free(a);
    d->pending_operands = NULL;
  }
}

/* Only a closure can observe a cell's identity. A private cell can live in a
 * dedicated frame register across blocks. Keep captured locals and positional
 * arguments in the local array and preserve their aliasing and renewal. */
static void promote01(ZxFunction *fn) {
  if (fn->locals == fn->arity) {
    return;
  }
  uint32_t *slots = alloc(fn->locals, sizeof *slots);
  for (uint32_t i = 0; i < fn->length; i++) {
    const ZxInstruction *op = &fn->code[i];
    if (op->op == ZX_OP_CELL_LOCAL) {
      slots[op->args[1]] = 1;
    }
  }
  uint32_t locals = fn->arity;
  for (uint32_t i = fn->arity; i < fn->locals; i++) {
    slots[i] = slots[i] ? locals++ : UINT32_MAX;
  }
  uint32_t *regs = alloc(fn->locals, sizeof *regs);
  /* Rewrite the entry scope's pairs first, in declaration order, exactly as
     the function-start scope instruction used to resolve: a promoted local
     keeps its local encoding, a kept cell becomes a register reference. */
  if (fn->debug_scope) {
    for (uint32_t k = 2; k + 1 < fn->debug_scope_len; k += 2) {
      uint32_t id = fn->debug_scope[k + 1] >> 1;
      if (slots[id] == UINT32_MAX) {
        if (!regs[id]) {
          regs[id] = ++fn->registers;
        }
        fn->debug_scope[k + 1] = (regs[id] - 1) << 1;
      } else {
        fn->debug_scope[k + 1] = (slots[id] << 1) | 1;
      }
    }
  }
  for (uint32_t i = 0; i < fn->length; i++) {
    ZxInstruction *op = &fn->code[i];
    uint32_t *slot;
    if (op->op == ZX_OP_LOCAL_NEW || op->op == ZX_OP_LOCAL_SET) {
      slot = &op->args[0];
    } else if (op->op == ZX_OP_LOCAL_GET || op->op == ZX_OP_CELL_LOCAL) {
      slot = &op->args[1];
    } else {
      continue;
    }
    uint32_t id = *slot;
    if (slots[id] != UINT32_MAX) {
      *slot = slots[id];
    } else {
      if (!regs[id]) {
        regs[id] = ++fn->registers;
      }
      *slot = regs[id] - 1;
      op->op = ZX_OP_MOVE;
    }
  }
  fn->locals = locals;
  free(regs);
  free(slots);
}

static void blocks01(Decode01 *d) {
  Reader *in = d->in;
  ZxFunction *fn = d->fn;
  uint32_t base = 0;
  d->position = 0;
  for (d->block = 0; d->block < d->blocks; d->block++) {
    d->reg = base;
    /* Parameters and reg01 initialize each lifetime before the slot can
       be reused. No other entry in the scratch suffix is read. */
    d->cfg[d->block].first = d->count;
    d->cfg[d->block].start = fn->length;
    d->cfg[d->block].scratch = base;
    d->cfg[d->block].clear = 0;
    Zx01Block block = block01(in);
    uint32_t params = block.parameters;
    if (d->block) {
      signature01(d, &d->cfg[d->block], params);
      require01(in, params <= UINT32_MAX - base, "block register limit");
      d->reg = base + params;
      if (fn->registers < d->reg) {
        fn->registers = d->reg;
      }
    } else {
      require01(in, params == d->signature.arity, "block parameter mismatch");
    }
    for (uint32_t i = 0; i < params; i++) {
      uint32_t type = block.types[i];
      d->op_start = fn->length;
      if (d->block) {
        parameter_type01(d, &d->cfg[d->block], i, type);
        const uint32_t *slots = d->cfg[d->block].slots;
        uint32_t slot = base + (slots ? slots[i] : i);
        if (d->ends) {
          d->ends[slot] = d->position;
          if (d->values[d->count].shared.saved) {
            slot = d->values[d->count].shared.saved - 1;
          }
        }
        define01(d, &(Result01){.type = type, .slot = slot});
        continue;
      }
      require01(in, type == zx_image_word(d->signature.types + 4 * i),
                "incorrect argument type");
      /* Argument projections read the incoming vector directly. Creating a
       * second pack here allocates an unused array on each variadic call. */
      if (d->signature.pack) {
        define01(d, &(Result01){.type = ZX01_DYN, .slot = UINT32_MAX});
        continue;
      }
      if (type == ZX01_I64 || type == ZX01_F32) {
        uint32_t *arg = emit01(d, ZX_OP_TYPED_ARGUMENT, 3);
        arg[0] = reg01(d);
        arg[1] = i;
        arg[2] = type;
        define01(d, &(Result01){.type = type, .slot = arg[0]});
        continue;
      }
      uint32_t *arg =
          emit01(d, type == ZX01_I32 ? ZX_OP_I32_ARGUMENT : ZX_OP_ARGUMENT, 2);
      arg[0] = reg01(d);
      arg[1] = i;
      define01(d, &(Result01){.type = type, .slot = arg[0]});
    }
    if (!d->block && d->home_count) {
      /* Keep ordered argument registers first. The shared slots after them
         stay out of both entry allocation and later scratch ranges. */
      memset(d->ends + d->reg, 0xff, d->home_count * sizeof *d->ends);
      d->reg += d->home_count;
    }
    uint32_t ops = block.count;
    require01(in, ops > 0, "empty block");
    for (uint32_t i = 0; i < ops; i++) {
      decode_op01(d, i + 1 == ops);
    }
    pad01(in);
    if (!d->block) {
      d->base = base = d->ends ? d->base : d->reg;
    }
  }
}

/* A scratch slot can retain a value from an ordinary predecessor, including a
 * longer loop iteration. Propagate the greatest possible reference end across
 * the CFG. Scope exits kill the suffix after their transferred parameters;
 * parallel-copy snapshots are included in each block's scratch high-water.
 * Entry values, shared definitions and promoted cells are outside this range. */
static void clear_ranges01(Decode01 *d, uint32_t *work) {
  int any = 0;
  for (uint32_t i = 0; i < d->blocks; i++) {
    d->cfg[i].seen = 0;
    d->cfg[i].high = 0;
    any |= d->cfg[i].clear != 0;
  }
  if (!any) {
    return;
  }
  /* seen bit 0 means reached, bit 1 means queued. A block with an empty
   * incoming range still has to be visited to account for its own writes. */
  uint32_t head = 0, tail = d->blocks == 1 ? 0 : 1, count = 1;
  work[0] = 0;
  d->cfg[0].seen = 3;
  while (count) {
    Block01 *b = &d->cfg[work[head]];
    head = head + 1 == d->blocks ? 0 : head + 1;
    count--;
    b->seen &= ~2;
    uint32_t high = b->high > b->scratch ? b->high : b->scratch;
    if (b->clear) {
      uint32_t keep = d->fn->code[b->clear - 1].args[0];
      high = high < keep ? high : keep;
    }
    for (uint32_t k = 0; k < b->count; k++) {
      Block01 *next = &d->cfg[b->edges[k]];
      if (!(next->seen & 1) || high > next->high) {
        next->high = high;
        if (!(next->seen & 2)) {
          work[tail] = b->edges[k];
          tail = tail + 1 == d->blocks ? 0 : tail + 1;
          count++;
        }
        next->seen |= 3;
      }
    }
  }
  for (uint32_t i = 0; i < d->blocks; i++) {
    Block01 *b = &d->cfg[i];
    if (b->clear) {
      uint32_t *args = d->fn->code[b->clear - 1].args;
      uint32_t high = b->high > b->scratch ? b->high : b->scratch;
      args[1] = high > args[0] ? high - args[0] : 0;
    }
  }
}

/* A shared definition is live on predecessor paths from its uses back to its
   defining block. Whole-block overlap is conservative, including loops and
   blocks serialized before their dominators. Disjoint regions share a home. */
static void homes01(Decode01 *d, uint32_t *work) {
  uint32_t words = d->blocks / 32 + (d->blocks % 32 != 0);
  uint32_t *heads = alloc(d->blocks, sizeof *heads);
  d->first_home = d->fn->arity;
  Use01 *pred = alloc(d->blocks, 2 * sizeof *pred);
  /* In descending order, the lowest target seen covers this block iff
   * some edge from here or later reaches it or an earlier block. Mark the
   * union of backward spans once, even for deeply overlapping loops. */
  uint32_t edges = 0, lowest = d->blocks;
  for (uint32_t b = d->blocks; b-- > 0;) {
    for (uint32_t k = 0; k < d->cfg[b].count; k++) {
      uint32_t to = d->cfg[b].edges[k];
      pred[edges++] = (Use01){b, heads[to]};
      heads[to] = edges;
      if (to < lowest) {
        lowest = to;
      }
    }
    d->cfg[b].looped = lowest <= b;
  }
  /* Each home needs a distinct definition with at least one external use. */
  uint32_t limit = d->use_count < d->count ? d->use_count : d->count;
  uint32_t **homes = alloc(limit, sizeof *homes), count = 0;
  uint32_t *live = alloc(words, 2 * sizeof *live);
  uint32_t *active = live + words;
  for (uint32_t i = 0; i < d->count; i++) {
    Value01 *v = &d->values[i];
    if (!v->shared.uses) {
      continue;
    }
    /* Index each occupied word once, starting with the definition. Most
       conflicts are local even in functions with thousands of blocks. */
    uint32_t used = 1;
    active[0] = v->block / 32;
    uint32_t head = 0, tail = 0;
    live[v->block / 32] |= 1u << (v->block % 32);
    for (uint32_t use = v->shared.uses; use; use = d->uses[use - 1].next) {
      uint32_t b = d->uses[use - 1].block, bit = 1u << (b % 32);
      if (!(live[b / 32] & bit)) {
        if (!live[b / 32]) {
          active[used++] = b / 32;
        }
        live[b / 32] |= bit;
        work[tail++] = b;
      }
    }
    while (head < tail) {
      uint32_t b = work[head++];
      for (uint32_t e = heads[b]; e; e = pred[e - 1].next) {
        uint32_t from = pred[e - 1].block, bit = 1u << (from % 32);
        if (!(live[from / 32] & bit)) {
          if (!live[from / 32]) {
            active[used++] = from / 32;
          }
          live[from / 32] |= bit;
          work[tail++] = from;
        }
      }
    }
    uint32_t home = 0;
    for (; home < count; home++) {
      uint32_t j = 0;
      for (; j < used; j++) {
        uint32_t k = active[j];
        if (live[k] & homes[home][k]) {
          break;
        }
      }
      if (j == used) {
        break;
      }
    }
    if (home == count) {
      homes[count++] = alloc(2 * words + 1, sizeof **homes);
    }
    /* Only a parameter enters the defining block in its home. Clear the
       scratch bitmap as we merge both halves for the next definition. */
    Block01 *block = &d->cfg[v->block];
    uint32_t local = i - block->first >= block->params ? 1u << (v->block % 32) : 0;
    for (uint32_t j = 0; j < used; j++) {
      uint32_t k = active[j];
      homes[home][k] |= live[k];
      homes[home][words + k] |= j ? live[k] : live[k] & ~local;
      live[k] = 0;
    }
    require01(d->in, home < UINT32_MAX - d->fn->registers, "shared register limit");
    v->shared.saved = d->first_home + home + 1;
  }
  d->fn->registers += count;
  d->homes = homes;
  d->home_count = count;
  free(live);
  free(heads);
  free(pred);
  free(d->uses);
  d->uses = NULL;
}

static void body01(Decode01 *d) {
  Reader *in = d->in;
  ZxFunction *fn = d->fn;
  d->blocks = vector01(in, 4);
  require01(in, d->blocks > 0, "empty function");
  Graph01 *graph = d->graph;
  if (d->blocks > graph->capacity) {
    free(graph->blocks);
    free(graph->work);
    graph->blocks = NULL;
    graph->work = NULL;
    graph->blocks = alloc(d->blocks, sizeof *graph->blocks);
    graph->work = alloc(d->blocks, sizeof *graph->work);
    graph->capacity = d->blocks;
  } else {
    memset(graph->blocks, 0, d->blocks * sizeof *graph->blocks);
  }
  d->cfg = graph->blocks;
  d->body_start = in->at;
  blocks01(d);
  uint32_t *work = graph->work, end = 1;
  work[0] = 0;
  d->cfg[0].seen = 1;
  for (uint32_t i = 0; i < end; i++) {
    Block01 *b = &d->cfg[work[i]];
    for (uint32_t k = 0; k < b->count; k++) {
      uint32_t j = b->edges[k];
      if (!d->cfg[j].seen) {
        work[end++] = j;
        d->cfg[j].seen = 1;
      }
    }
  }
  require01(in, end == d->blocks, "unreachable block");
  if (d->shared) {
    /* Reserve shared registers between arguments and scratch. Their indices
       are then stable even if compaction changes the number of temporaries
       or creates a parallel-copy cycle. One replay suffices. */
    d->dom = dominators01(d);
    homes01(d, work);
    d->ends = alloc(fn->registers, sizeof *d->ends);
    d->used = 0;
    for (uint32_t i = 0; i < d->blocks; ++i) {
      d->cfg[i].count = 0;
      d->cfg[i].seen = 0;
    }
    fn->length = d->environment = 0;
    fn->locals = fn->arity;
    fn->registers = fn->arity + d->home_count;
    d->declared = d->count;
    d->count = 0;
    in->at = d->body_start;
    blocks01(d);
    free(d->dom);
    d->dom = NULL;
    for (uint32_t i = 0; i < d->home_count; i++) {
      free(d->homes[i]);
    }
    free(d->homes);
    d->homes = NULL;
    d->home_count = 0;
    free(d->ends);
    d->ends = NULL;
  }
  /* Keep the result types and then writable operands next to the final instructions.
     Resolve pointers only now, when neither the code nor the word buffer can move
     again. */
  size_t typed = ((size_t)fn->length + 3) & ~(size_t)3;
  size_t bytes = typed + d->used * sizeof(uint32_t);
  require01(in, fn->length <= (SIZE_MAX - bytes) / sizeof *fn->code, "code limit");
  ZxInstruction *code = realloc(fn->code, fn->length * sizeof *code + bytes);
  if (!code) {
    zx_error("out of memory");
  }
  fn->code = code;
  fn->packed_operands = 1;
  fn->decoded = 1;
  uint32_t *operands = (uint32_t *)(void *)((char *)(code + fn->length) + typed);
  memcpy(operands, d->operands->words, d->used * sizeof *operands);
  for (uint32_t i = 0; i < fn->length; i++) {
    ZxInstruction *op = &fn->code[i];
    op->args = operands;
    operands += op->count;
    /* Keep scope boundaries and instruction positions even when no slots
       retain references. clear_ranges01 fills in the nonempty lengths. */
    if (op->op == ZX_OP_CLEAR && !op->args[1]) {
      op->args[0] += d->base;
    }
    if (op->op == ZX_OP_JUMP || op->op == ZX_OP_BRANCH) {
      uint32_t *dest = &op->args[op->op == ZX_OP_BRANCH];
      *dest = *dest < d->blocks ? d->cfg[*dest].start : *dest - d->blocks;
    }
  }
  if (d->nonscalar) {
    clear_ranges01(d, work);
  }
  promote01(fn);
  for (uint32_t i = 1; i < d->blocks; i++) {
    free(d->cfg[i].slots);
    d->cfg[i].slots = NULL;
    free(d->cfg[i].types);
    d->cfg[i].types = NULL;
  }
}

/* Compare names by their code units even when two different string ids
 * designate the same name. Set capacity is twice the declaration count. */
static void name01(Reader *in, const ZxProgram *p, uint32_t id, uint32_t *set,
                   size_t count) {
  ZxHeap *key = p->strings[id].heap;
  require01(in, key->length != 0, "empty name");
  for (size_t i = 0; i < key->length; i++) {
    require01(in, key->text[i] != 0, "NUL in name");
  }
  size_t slot = zx_string_hash(key) % (count * 2);
  while (set[slot]) {
    ZxHeap *other = p->strings[set[slot] - 1].heap;
    require01(in,
              key->length != other->length ||
                  memcmp(key->text, other->text, key->length * sizeof *key->text),
              "duplicate name");
    slot = (slot + 1) % (count * 2);
  }
  set[slot] = id + 1;
}

static void resolve_call01(Reader *in, ZxProgram *p, ZxInstruction *op,
                           const Signature01 *s) {
  uint32_t *a = op->args, id = a[1], n = (op->count - 3) / 2;
  const ZxFunction *target = p->functions + id;
  require01(in,
            !target->captures && p->modules[target->module].init != id && !s->pack &&
                !s->async,
            "invalid direct call target");
  require01(in, s->arity == n && s->result == a[n + 2], "direct signature mismatch");
  for (uint32_t i = 0; i < n; ++i) {
    require01(in, zx_image_word(s->types + 4 * i) == a[n + 3 + i],
              "direct argument type mismatch");
  }
  op->count = n + 2;
  /* Keep the owner's trivial accessors as single register operations. A
     resident image may not have decoded the target yet; its body resolves
     without the inline, which the accessor shape preserves anyway. */
  const ZxInstruction *body =
      __atomic_load_n(&target->body, __ATOMIC_ACQUIRE) ? NULL : target->code;
  if (!n && body && s->result == ZX01_DYN && target->length == 2 &&
      body[0].op == ZX_OP_GLOBAL_GET && body[1].op == ZX_OP_RETURN &&
      body[0].args[0] == body[1].args[0]) {
    op->op = ZX_OP_GLOBAL_GET;
    op->count = 3;
    a[1] = body[0].args[1];
    a[2] = body[0].args[2];
  } else if (n == 1 && !s->result && target->parameters[0] == 255 &&
             target->length == 4 && body[0].op == ZX_OP_ARGUMENT &&
             body[1].op == ZX_OP_GLOBAL_SET && body[1].args[2] == body[0].args[0] &&
             body[2].op == ZX_OP_UNDEFINED && body[3].op == ZX_OP_RETURN &&
             body[2].args[0] == body[3].args[0]) {
    op->op = ZX_OP_GLOBAL_SET;
    a[0] = body[1].args[0];
    a[1] = body[1].args[1];
  }
}

/* Fills the room behind the instructions with the type of each result. The repeated
   form of a function needs them to hold its values without tags. */
static void keep_results01(const Decode01 *d) {
  ZxFunction *f = d->fn;
  if (d->environment || f->captures || d->signature.pack || d->signature.async ||
      !f->length) {
    return;
  }
  memcpy(f->code + f->length, d->result_types, f->length);
  f->decoded = ZX_DECODED_TYPES;
  Signature01 s = d->signature;
  if (!d->nonscalar && !d->initializer && (!s.result || zx01_scalar(s.result))) {
    f->types = alloc((size_t)f->arity + 1 + f->length, 1);
    for (uint32_t k = 0; k < f->arity; k++) {
      f->types[k] = (unsigned char)zx_image_word(s.types + 4 * k);
    }
    f->types[f->arity] = (unsigned char)s.result;
    memcpy(f->types + f->arity + 1, d->result_types, f->length);
  }
}

/* Decodes one resident-image function on its first call. The eager header
   pass already filled module, name, captures, arity, parameters, signature
   and result; only the body still reads the wire. Runs under the decode
   gate (see zx_lazy_function), never while guest code executes. */
static void decode_body01(void *state) {
  Decode01 *d = state;
  body01(d);
  function_end01(d->in);
  if (d->lines) {
    /* The lines come after the end of the function. */
    Reader image = {d->in->data, d->program->reader->size, d->in->at};
    lines01(&image, d->fn, d->fn->lines);
  }
  keep_results01(d);
}

/* The function an arithmetic operation names runs like a direct callee. */
static void check_operand01(Reader *in, const ZxProgram *p, const ZxInstruction *op) {
  const uint32_t *id = zx_function_operand(op->op, op->args, op->count);
  if (id) {
    const ZxFunction *target = &p->functions[*id];
    require01(in, p->modules[target->module].init != *id && !target->captures,
              "invalid function operand");
  }
}

static void decode_function01(ZxRuntime *r, uint32_t index) {
  ZxProgram *p = &r->program;
  ZxImageReader *reader = p->reader;
  ZxFunction *f = &p->functions[index];
  Reader in = resident_body01(reader->image, reader->size, f->body);
  /* First calls for different functions can run concurrently. Borrow the
     image's buffers without waiting, or decode with private storage. */
  Scratch01 local = {0};
  int borrowed = !__atomic_exchange_n(&reader->scratch_busy, 1, __ATOMIC_ACQUIRE);
  Scratch01 *scratch = borrowed ? &reader->scratch : &local;
  Signature01 s = reader->sig[f->wire_signature];
  Decode01 d = {.in = &in,
                .initializer = p->modules[f->module].init == index,
                .lines = f->lines != 0,
                .runtime = r,
                .imports = reader->imports,
                .import_count = reader->import_count,
                .blobs = reader->blobs,
                .program = p,
                .fn = f,
                .signature = s,
                .text = reader->text};
  borrow_scratch01(&d, scratch);
  int decoded = zx_protected_image_decode(r, decode_body01, &d);
  return_scratch01(scratch, &d);
  free(d.pending_operands);
  free(d.dom);
  free(d.ends);
  free(d.uses);
  if (!decoded) {
    for (uint32_t i = 1; d.cfg && i < d.blocks; i++) {
      free(d.cfg[i].slots);
      free(d.cfg[i].types);
    }
    for (uint32_t i = 0; i < d.home_count; i++) {
      free(d.homes[i]);
    }
    free(d.homes);
  }
  if (!borrowed || !decoded || !retain_scratch01(scratch)) {
    free_scratch01(scratch);
  }
  if (borrowed) {
    __atomic_store_n(&reader->scratch_busy, 0, __ATOMIC_RELEASE);
  }
  if (!decoded) {
    free(f->code);
    f->code = NULL;
    free(f->code_lines);
    f->code_lines = NULL;
    f->length = f->registers = f->decoded = f->packed_operands = 0;
    f->locals = f->arity;
    zx_reraise();
  }
  if (d.environment) {
    f->captures = 1;
    f->result = ZX_RESULT_PACK;
  }
  for (uint32_t j = 0; j < f->length; j++) {
    ZxInstruction *op = &f->code[j];
    if (op->op == ZX_OP_DIRECT) {
      /* Signature checks read the retained table; a target that has not
         decoded yet keeps the plain call and skips the accessor inline. */
      resolve_call01(&in, p, op,
                     &reader->sig[p->functions[op->args[1]].wire_signature]);
    } else if (op->op == ZX_OP_CLOSURE) {
      ZxFunction *target = &p->functions[op->args[1]];
      require01(&in, p->modules[target->module].init != op->args[1],
                "cannot capture a module initializer");
      require01(&in, target->captures == op->count - 2, "capture count mismatch");
    } else if (op->op == ZX_OP_ARITH || op->op == ZX_OP_UNARY) {
      check_operand01(&in, p, op);
    } else if (op->op == ZX_OP_RESOURCE) {
      require01(&in, op->args[1] < p->resource_count, "invalid resource index");
    }
  }
}

/* The functions that make the parents of whole kinds of values. */
static void parents01(Reader *in, ZxProgram *p, const Signature01 *sig, uint32_t text) {
  require01(in, !p->parents, "a second table of parents");
  uint32_t count = vector01(in, 16);
  require01(in, count, "no parents");
  p->parents = alloc(count, sizeof *p->parents);
  p->parent_count = count;
  for (uint32_t i = 0; i < count; i++) {
    ZxImageParent *parent = &p->parents[i];
    parent->kind = word(in);
    require01(in,
              zx_parent_kind_valid(parent->kind) &&
                  (!i || parent->kind > parent[-1].kind),
              "invalid kind of a parent");
    parent->initializer = index01(in, p->function_count);
    const ZxFunction *f = &p->functions[parent->initializer];
    const Signature01 *s = &sig[f->wire_signature];
    require01(in,
              !f->captures && s->arity == 1 && !s->pack && !s->async &&
                  s->result == ZX01_DYN && zx_image_word(s->types) == ZX01_DYN,
              "invalid initializer of a parent");
    parent->base = word(in);
    int found = !parent->base;
    for (uint32_t j = 0; j < i && !found; j++) {
      found = p->parents[j].kind == parent->base;
    }
    require01(in, found, "invalid base of a parent");
    parent->name_count = vector01(in, 4);
    parent->names = alloc(parent->name_count, sizeof *parent->names);
    for (uint32_t j = 0; j < parent->name_count; j++) {
      uint32_t name = parent->names[j] = index01(in, text);
      require01(in, !j || name > parent->names[j - 1], "invalid name of a parent");
      parent->filter |= (uint64_t)1 << (zx_string_hash(p->strings[name].heap) & 63);
    }
  }
  p->value_parents = p->parents[0].kind < 128;
  p->parent_limit = p->parents[count - 1].kind + 1;
  p->parent_index = alloc(p->parent_limit, sizeof *p->parent_index);
  for (uint32_t i = 0; i < count; i++) {
    p->parent_index[p->parents[i].kind] = (uint16_t)(i + 1);
  }
}

static void visit_builtin01(ZxRuntime *r, const ZxImageBindings *bindings,
                            Builtins01 *known, uint32_t id) {
  size_t word = id / 64, words = sizeof known->seen / sizeof *known->seen;
  uint64_t bit = UINT64_C(1) << (id % 64);
  if (word < words && (known->seen[word] & bit)) {
    return;
  }
  if (known->count == known->capacity) {
    known->ids = grow01(known->ids, &known->capacity, sizeof *known->ids);
  }
  if (word < words) {
    known->seen[word] |= bit;
  }
  known->ids[known->count++] = id;
  bindings->visit(bindings->host, r, ZX_OP_BUILTIN, id);
}

/* Visits the builtins of a body that is not decoded. Without BINDINGS it only says
 * whether the body refers to the host, so that discovery decodes it. */
static int scan_bindings01(Reader scan, ZxRuntime *r, const ZxImageBindings *bindings,
                           Builtins01 *known) {
  uint32_t blocks = vector01(&scan, 4);
  for (uint32_t b = 0; b < blocks; b++) {
    Zx01Block block = block01(&scan);
    for (uint32_t k = 0; k < block.count; k++) {
      Zx01Instruction item;
      instruction01(&scan, &item);
      if (!bindings && item.op == ZX01_HOST_BIND) {
        return 1;
      }
      if (item.op == ZX01_INTRINSIC && item.count >= 2 &&
          zx01_operand(&item, 0, 0) == ZX_OP_BUILTIN) {
        if (!bindings) {
          return 1;
        }
        visit_builtin01(r, bindings, known, zx01_operand(&item, 1, 0));
      }
    }
    pad01(&scan);
  }
  function_end01(&scan);
  return 0;
}

/* Visits each import and each builtin of the image once. IDS are the COUNT builtins
 * that an earlier launch of the same image found, or NULL. */
static void visit_bindings01(ZxRuntime *r, const ZxImageBindings *bindings,
                             const Binding01 *imports, uint32_t import_count,
                             const uint32_t *ids, size_t count) {
  ZxProgram *p = &r->program;
  /* Bind declarations once, including imports that occur only on cold paths. */
  for (uint32_t i = 0; i < import_count; i++) {
#ifndef __ANDROID__
    if (imports[i].android) {
      continue;
    }
#endif
    bindings->visit(bindings->host, r, imports[i].op, imports[i].name);
  }
  for (size_t i = 0; ids && i < count; i++) {
    bindings->visit(bindings->host, r, ZX_OP_BUILTIN, ids[i]);
  }
  Builtins01 own = {0}, *known = p->reader ? &p->reader->builtins : &own;
  for (uint32_t i = 0; !ids && i < p->function_count; i++) {
    ZxFunction *f = &p->functions[i];
    if (f->body) {
      Reader scan = resident_body01(p->reader->image, p->reader->size, f->body);
      scan_bindings01(scan, r, bindings, known);
      continue;
    }
    for (uint32_t j = 0; j < f->length; j++) {
      if (f->code[j].op == ZX_OP_BUILTIN) {
        visit_builtin01(r, bindings, known, f->code[j].args[1]);
      }
    }
  }
  free(own.ids);
}

enum { DECODE_ALL01, DECODE_INITIALIZERS01, DECODE_PROVIDERS01, DECODE_INDEXED01 };

static void load01(ZxRuntime *r, Reader *in, ZxImageLayout *layout,
                   const ZxImageBindings *bindings, int lazy) {
  in->at = 4;
  uint32_t rev = word(in);
  if (rev != ZX_IMAGE_VERSION && rev != ZX_IMAGE_REV_TYPES && !trusted01) {
    refuse_image(
        IMAGE_NEWER,
        "ZX01 made by a newer version, or damaged (image revision %u) at byte %zu",
        (unsigned)rev, in->at);
  }
  if (layout) {
    layout->version = rev;
  }
  require01(in, word(in) == in->length, "size mismatch");
  uint32_t features = word(in);
  const uint32_t optional = ZX01_FEATURE_PARENTS | ZX01_FEATURE_LINES;
  if ((features & ~optional) != ZX01_FEATURES) {
    /* Every feature so far was added to those before it. */
    refuse_image(features & ~(ZX01_FEATURES | optional) ? IMAGE_NEWER : IMAGE_OLDER,
                 "ZX01 unsupported features at byte 12");
  }
  ZxProgram *p = &r->program;
  uint32_t text = vector01(in, 4);
  ZxWireText *wire_texts = alloc(text, sizeof *wire_texts);
  Blob01 *blobs = NULL;
  uint32_t blob_count = 0;
  for (int pool = 0; pool < 2; pool++) {
    uint32_t n = pool ? vector01(in, 4) : text;
    require01(in, n <= SIZE_MAX / sizeof(ZxValue) - p->string_count, "literal limit");
    if (pool) {
      if (!n) {
        continue;
      }
      blob_count = n;
      blobs = alloc(n, sizeof *blobs);
    }
    ZxValue *items = alloc(p->string_count + n, sizeof *items);
    if (p->string_count) {
      memcpy(items, p->strings, p->string_count * sizeof *items);
    }
    free(p->strings);
    p->strings = items;
    for (uint32_t i = 0; i < n; i++) {
      ZxValue v = {0};
      if (pool) {
        uint32_t len = vector01(in, 1);
        blobs[i] = (Blob01){len, in->at};
        in->at += len;
      } else {
        Zx01Text wire;
        size_t span = zx01_decode_text(in->data + in->at, in->length - in->at, &wire);
        if (!span) {
          refuse_image(IMAGE_UNCLEAR, "ZX01 invalid text encoding at byte %zu", in->at);
        }
        wire_texts[i] = wire;
        in->at += span;
        v = zx_heap_value(r, ZX_STRING, wire.length);
        const uint16_t one = 1;
        if (wire.width == 1) {
          zx_copy_ascii((const char *)wire.data, wire.length, v.heap->text);
        } else if (*(const unsigned char *)&one) {
          memcpy(v.heap->text, wire.data, (size_t)wire.length * sizeof(uint16_t));
        } else {
          for (uint32_t j = 0; j < wire.length; j++) {
            v.heap->text[j] = zx01_text_unit(wire, j);
          }
        }
      }
      while (in->at % 4) {
        require01(in, in->at < in->length && !in->data[in->at++], "invalid padding");
      }
      p->strings[p->string_count++] = v;
    }
  }
  uint32_t ns = vector01(in, 12);
  Signature01 *sig = alloc(ns, sizeof *sig);
  size_t *wire_signatures = alloc(ns, sizeof *wire_signatures);
  for (uint32_t i = 0; i < ns; i++) {
    Signature01 *s = &sig[i];
    wire_signatures[i] = in->at;
    ZxWireSignature wire;
    const char *error;
    int ok = zx_signature_read(&wire, in->data, in->length, &in->at, &error);
    require01(in, ok, error);
    *s = (Signature01){.arity = wire.arity,
                       .result = wire.result,
                       .pack = wire.convention == 3 ? 0 : wire.convention,
                       .async = wire.convention == 3,
                       .types = wire.types};
  }
  ZxDescriptors descriptors;
  int descriptors_ok =
      zx_descriptors_read(&descriptors, in->data, in->length, in->at, rev, text);
  in->at = descriptors.at;
  if (!descriptors_ok) {
    const char *error = descriptors.error;
    zx_descriptors_dispose(&descriptors);
    refuse_image(IMAGE_UNCLEAR, "ZX01 %s at byte %zu", error, in->at);
  }
  p->descriptor_count = descriptors.count;
  p->descriptor_words = descriptors.words;
  p->descriptors =
      descriptors.words ? alloc(descriptors.words, sizeof *p->descriptors) : NULL;
  for (uint32_t i = 0; i < descriptors.words; i++) {
    p->descriptors[i] = zx_image_word(in->data + descriptors.begin + (size_t)i * 4);
  }
  ZxCapabilities capabilities;
  int capabilities_ok =
      zx_capabilities_read(&capabilities, in->data, in->length, in->at, wire_texts,
                           text, wire_signatures, ns);
  in->at = capabilities.at;
  free(wire_texts);
  free(wire_signatures);
  if (!capabilities_ok) {
    const char *error = capabilities.error;
    zx_capabilities_dispose(&capabilities);
    refuse_image(IMAGE_UNCLEAR, "ZX01 %s at byte %zu", error, in->at);
  }
  uint32_t import_count = capabilities.count;
  Binding01 *imports = alloc(import_count, sizeof *imports);
  for (uint32_t i = 0; i < import_count; i++) {
    ZxCapability c = capabilities.imports[i];
    imports[i] = (Binding01){zx01_bindings[c.provider], c.name, c.android};
  }
  zx_capabilities_dispose(&capabilities);
  if (layout) {
    layout->modules = in->at;
    zx_sha256_hex((const char *)in->data, in->length, layout->digest);
  }
  p->module_count = vector01(in, 20);
  p->modules = alloc(p->module_count, sizeof *p->modules);
  uint32_t *identities = alloc(p->module_count, 2 * sizeof(uint32_t));
  if (layout) {
    layout->module_offsets = alloc(p->module_count, sizeof(size_t));
  }
  for (uint32_t i = 0; i < p->module_count; i++) {
    if (layout) {
      layout->module_offsets[i] = in->at;
    }
    ZxModule *m = &p->modules[i];
    m->source = m->id = index01(in, text);
    name01(in, p, m->id, identities, p->module_count);
    m->init = word(in);
    uint32_t deps = vector01(in, 4);
    for (uint32_t k = 0; k < deps; k++) {
      index01(in, p->module_count);
    }
    m->slots = vector01(in, 4);
    m->globals = alloc(m->slots, sizeof *m->globals);
    for (uint32_t k = 0; k < m->slots; k++) {
      uint32_t type = word(in);
      require01(in,
                type == ZX01_DYN || type == ZX01_I32 || type == ZX01_I64 ||
                    type == ZX01_F32 || type == ZX01_F64,
                "unsupported global type");
      if (type != ZX01_DYN) {
        if (!m->types) {
          m->types = alloc(m->slots, 1);
          memset(m->types, ZX01_DYN, m->slots);
        }
        m->types[k] = (unsigned char)type;
        /* A typed slot starts at zero of its type; a dyn slot at undefined. */
        m->globals[k].type = type == ZX01_I64 ? ZX_WORD : ZX_NUMBER;
      }
    }
    m->export_count = vector01(in, 12);
    m->exports = alloc(m->export_count, sizeof *m->exports);
    uint32_t *names = alloc(m->export_count, 2 * sizeof(uint32_t));
    for (uint32_t j = 0; j < m->export_count; j++) {
      ZxExport *e = &m->exports[j];
      e->name = index01(in, text);
      name01(in, p, e->name, names, m->export_count);
      e->slot = index01(in, m->slots);
      e->type = 255;
      uint32_t w = word(in);
      require01(in, zx_descriptors_export(&descriptors, rev, w),
                rev == ZX_IMAGE_VERSION ? "unsupported typed export"
                                        : "invalid export descriptor");
      e->descriptor = w;
    }
    free(names);
  }
  zx_descriptors_dispose(&descriptors);
  free(identities);
  if (layout) {
    layout->functions = in->at;
  }
  p->function_count = vector01(in, 28);
  p->functions = alloc(p->function_count, sizeof *p->functions);
  Scratch01 scratch = {0};
  /* Resolve forward references in function order after reading all headers.
     Leaf bodies need no second instruction walk. Intrinsics can carry an
     arithmetic callee, so keep those bodies in the work list as well. */
  uint32_t *pending = NULL, pending_count = 0, pending_capacity = 0;
  if (layout) {
    layout->function_offsets = alloc(p->function_count, sizeof(size_t));
  }
  for (uint32_t i = 0; i < p->function_count; i++) {
    if (layout) {
      layout->function_offsets[i] = in->at;
    }
    size_t image_length = in->length;
    uint32_t length = word(in);
    in->length = function_limit01(in, in->at, length);
    ZxFunction *f = &p->functions[i];
    f->module = index01(in, p->module_count);
    f->name = index01(in, text);
    uint32_t signature_index = index01(in, ns);
    Signature01 s = sig[signature_index];
    f->wire_signature = signature_index;
    f->captures = word(in);
    f->arity = s.pack ? 0 : s.arity;
    f->locals = f->arity;
    /* Repeated signatures are common even among functions never called. Only
       resident images retain the signature table for the entire program. */
    f->shared_signature = lazy != 0;
    if (lazy && s.parameters) {
      f->parameters = s.parameters;
      f->signature = s.signature;
    } else {
      f->parameters = alloc(f->arity, 1);
      int lossy = !s.pack && (s.result == ZX01_I32 || s.result == ZX01_I64 ||
                              s.result == ZX01_F32);
      for (uint32_t k = 0; k < f->arity; k++) {
        uint32_t type = zx_image_word(s.types + 4 * k);
        f->parameters[k] = parameter01(type);
        lossy |= type == ZX01_I32 || type == ZX01_I64 || type == ZX01_F32;
      }
      if (lossy) {
        f->signature = alloc(f->arity + 1, 1);
        for (uint32_t k = 0; k < f->arity; k++) {
          f->signature[k] = (unsigned char)zx_image_word(s.types + 4 * k);
        }
        f->signature[f->arity] = (unsigned char)s.result;
      }
      if (lazy) {
        sig[signature_index].parameters = f->parameters;
        sig[signature_index].signature = f->signature;
      }
    }
    f->result = s.async       ? ZX_RESULT_ASYNC
                : s.pack == 1 ? ZX_RESULT_PACK
                : s.result    ? parameter01(s.result)
                              : ZX_VOID;
    int initializer = p->modules[f->module].init == i;
    if (initializer) {
      require01(in, !f->captures && !s.arity && !s.result && !s.pack && !s.async,
                "initializer must be () -> void");
    }
    if (lazy == DECODE_INDEXED01 ||
        (lazy && !initializer &&
         (lazy != DECODE_PROVIDERS01 || !scan_bindings01(*in, r, NULL, NULL)))) {
      /* Decode on first call: jump straight to the next length-prefixed record.
         Only indexed discovery can defer initializers. Library probes read
         their code directly during an ordinary resident launch. */
      f->body = in->at;
      in->at = in->length;
      in->length = image_length;
      continue;
    }
    Decode01 d = {.in = in,
                  .initializer = initializer,
                  .lines = (features & ZX01_FEATURE_LINES) != 0,
                  .runtime = r,
                  .imports = imports,
                  .import_count = import_count,
                  .blobs = blobs,
                  .program = p,
                  .fn = f,
                  .signature = s,
                  .text = text};
    borrow_scratch01(&d, &scratch);
    body01(&d);
    function_end01(in);
    if (d.references) {
      if (pending_count == pending_capacity) {
        pending = grow01(pending, &pending_capacity, sizeof *pending);
      }
      pending[pending_count++] = i;
    }
    in->length = image_length;
    keep_results01(&d);
    return_scratch01(&scratch, &d);
    if (d.environment) {
      f->captures = 1;
      f->result = ZX_RESULT_PACK;
    }
    if (layout) {
      layout->blocks += d.blocks;
      layout->values += d.count;
    }
  }
  free_scratch01(&scratch);
  for (uint32_t i = 0; i < p->module_count; i++) {
    uint32_t id = p->modules[i].init;
    require01(in, id < p->function_count, "invalid initializer");
    ZxFunction *f = &p->functions[id];
    require01(in, f->module == i, "initializer belongs to another module");
  }
  /* Find the largest resource reference while resolving operands. Resource
     records follow the function table. */
  int uses_resources = 0;
  uint32_t max_resource = 0;
  for (uint32_t i = 0; i < pending_count; i++) {
    ZxFunction *f = &p->functions[pending[i]];
    for (uint32_t j = 0; j < f->length; j++) {
      ZxInstruction *op = &f->code[j];
      if (op->op == ZX_OP_DIRECT) {
        resolve_call01(in, p, op, &sig[p->functions[op->args[1]].wire_signature]);
      } else if (op->op == ZX_OP_CLOSURE) {
        ZxFunction *target = &p->functions[op->args[1]];
        require01(in, p->modules[target->module].init != op->args[1],
                  "cannot capture a module initializer");
        require01(in, target->captures == op->count - 2, "capture count mismatch");
      } else if (op->op == ZX_OP_ARITH || op->op == ZX_OP_UNARY) {
        check_operand01(in, p, op);
      } else if (op->op == ZX_OP_RESOURCE) {
        uses_resources = 1;
        if (op->args[1] > max_resource) {
          max_resource = op->args[1];
        }
      }
    }
  }
  free(pending);
  if (lazy) {
    /* Keep the decode tables for first-call decoding. */
    ZxImageReader *reader = alloc(1, sizeof *reader);
    *reader = (ZxImageReader){.image = in->data,
                              .size = in->length,
                              .sig = sig,
                              .imports = imports,
                              .blobs = blobs,
                              .sig_count = ns,
                              .import_count = import_count,
                              .blob_count = blob_count,
                              .text = text};
    p->reader = reader;
  }
  if (layout) {
    layout->resources = in->at;
  }
  p->resource_count = vector01(in, 8);
  p->borrowed_resources = p->mapped ? p->resource_count : 0;
  p->resources = alloc(p->resource_count, sizeof *p->resources);
  if (layout) {
    layout->resource_payloads = alloc(p->resource_count, sizeof(size_t));
  }
  for (uint32_t i = 0; i < p->resource_count; i++) {
    ZxResource *resource = &p->resources[i];
    ZxHeap *mime = p->strings[index01(in, text)].heap;
    Blob01 b = blobs[index01(in, blob_count)];
    resource->mime = alloc(mime->length + 1, 1);
    int slash = 0;
    for (size_t j = 0; j < mime->length; j++) {
      uint16_t c = mime->text[j];
      if (c == '/' && j && j + 1 < mime->length && !slash) {
        slash = 1;
      } else {
        require01(in,
                  (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
                      c == '+' || c == '-',
                  "invalid MIME");
      }
      resource->mime[j] = (char)c;
    }
    require01(in, slash, "invalid MIME");
    resource->length = b.len;
    if (p->mapped) {
      /* The image stays resident: read the payload in place. */
      resource->bytes = (unsigned char *)(in->data + b.offset);
    } else {
      resource->bytes = alloc(b.len, 1);
      memcpy(resource->bytes, in->data + b.offset, b.len);
    }
    if (layout) {
      layout->resource_payloads[i] = b.offset;
    }
  }
  if (!lazy) {
    free(blobs);
  }
  for (uint32_t i = text; i < p->string_count; i++) {
    if (!p->strings[i].heap) {
      p->strings[i] = zx_heap_value(r, ZX_STRING, 0);
    }
  }
  /* Undecoded functions check their resource indices when they decode. */
  require01(in, !uses_resources || max_resource < p->resource_count,
            "invalid resource index");
  if (layout) {
    layout->entries = in->at;
  }
  p->root = index01(in, p->module_count);
  p->entry = word(in);
  p->view = word(in);
  uint32_t slots = p->modules[p->root].slots;
  require01(in,
            (p->entry == -1 || (uint32_t)p->entry < slots) &&
                (p->view == -1 || (uint32_t)p->view < slots),
            "invalid entry");
  uint32_t locations = vector01(in, 28), previous = 0;
  for (uint32_t i = 0; i < locations; i++) {
    uint32_t fn = index01(in, p->function_count);
    ZxModule *owner = &p->modules[p->functions[fn].module];
    require01(in, (!i || previous < fn) && owner->init == fn && !word(in) && !word(in),
              "invalid module source anchor");
    owner->source = index01(in, text);
    require01(in, word(in) == 1 && word(in) == 1 && !word(in),
              "invalid module source position");
    previous = fn;
  }
  if (features & ZX01_FEATURE_PARENTS) {
    parents01(in, p, sig, text);
  }
  if (features & ZX01_FEATURE_LINES) {
    line_table01(in, p);
  }
  require01(in, in->at == in->length, "trailing bytes");
  if (layout) {
    layout->end = in->at;
  }
  r->literals.count = text;
  if (bindings) {
    visit_bindings01(r, bindings, imports, import_count, NULL, 0);
  }
  if (!lazy) {
    free(imports);
    free(sig);
  }
}

#undef require01
