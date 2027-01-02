/* Writes the steps of word_plan.h as x86-64 machine code, one short piece for each.
 *
 * A step then costs neither its fetch nor an indirect jump. Every value still goes to
 * its place in the frame at once, so the collector, traces and errors see the same
 * frames as with the loop in words.h, and both share the functions behind the rare
 * paths. Between two labels the caller-saved host registers remember which values
 * they hold. In a short loop that calls nothing, the values it uses most have a host
 * register for the whole loop.
 *
 * Fixed host registers: rbx the frame's registers, r15 the runtime, r12 the table of
 * functions, r13 and rbp the start and size of linear memory, r14 the end of the
 * value stack. r10 and r11 are free within a step. */

#include <sys/mman.h>
#include <unistd.h>

enum {
  RAX,
  RCX,
  RDX,
  RBX,
  RSP,
  RBP,
  RSI,
  RDI,
  R8,
  R9,
  R10,
  R11,
  R12,
  R13,
  R14,
  R15,
  X86_NONE = -1,
  /* Room for the code of one runtime. Only pages that hold code use memory. */
  X86_ROOM = 1 << 26,
  X86_PAGE = 4096
};

enum {
  CC_B = 2,
  CC_AE,
  CC_E,
  CC_NE,
  CC_BE,
  CC_A,
  CC_P = 10,
  CC_NP,
  CC_L,
  CC_GE,
  CC_LE,
  CC_G
};

static const uint8_t x86_condition[] = {CC_E,  CC_NE, CC_L,  CC_LE, CC_G,
                                        CC_GE, CC_B,  CC_BE, CC_A,  CC_AE};
static const uint8_t x86_hosts[] = {RAX, RCX, RDX, RSI, RDI, R8, R9};

/* A loop can keep values in the last four of them and in xmm2 and up. */
enum { X86_HOSTS = sizeof x86_hosts, X86_PINS = 4, X86_FLOATS = 10 };

typedef struct {
  uint32_t at, step;
} X86Jump;

typedef struct {
  const ZxProgram *p;
  ZxWords *plan;
  uint8_t *bytes;
  size_t count, capacity;
  uint32_t *place; /* The offset of each step's code. */
  uint8_t *label;  /* Whether something jumps to the step. */
  X86Jump *jumps;
  uint32_t jump_count, jump_capacity;
  uint32_t holds[X86_HOSTS][2], used[X86_HOSTS], clock;
  uint8_t locked[X86_HOSTS];
  /* The loop being written, from its first step to the jump back, and what it pins. */
  uint32_t loop, loop_end, pins[X86_HOSTS], floats[X86_FLOATS];
  size_t loop_code;
  /* Where the code has addresses. The low bit tells a step from a function. */
  uint32_t *fixes, fix_count, fix_capacity;
} X86;

static void x86_byte(X86 *x, unsigned byte) {
  if (x->count == x->capacity) {
    x->capacity *= 2;
    x->bytes = realloc(x->bytes, x->capacity);
    if (!x->bytes) {
      zx_error("out of memory");
    }
  }
  x->bytes[x->count++] = (uint8_t)byte;
}

static void x86_word(X86 *x, uint32_t word) {
  for (int i = 0; i < 4; i++) {
    x86_byte(x, word >> 8 * i & 255);
  }
}

static void x86_wide(X86 *x, uint64_t word) {
  x86_word(x, (uint32_t)word);
  x86_word(x, (uint32_t)(word >> 32));
}

/* The mandatory prefix, the REX byte and the opcode. An opcode above 255 is one of
   the second table. WIDE: 1 for 64 bits, 2 to name the low byte of any register. */
static void x86_opcode(X86 *x, unsigned prefix, int wide, unsigned op, int reg,
                       int index, int base) {
  if (prefix) {
    x86_byte(x, prefix);
  }
  unsigned rex = (wide & 1 ? 8u : 0) | (reg > 7 ? 4u : 0) | (index > 7 ? 2u : 0) |
                 (base > 7 ? 1u : 0);
  if (rex || wide & 2) {
    x86_byte(x, 0x40 | rex);
  }
  if (op > 255) {
    x86_byte(x, 0x0f);
  }
  x86_byte(x, op & 255);
}

static void x86_rr(X86 *x, unsigned prefix, int wide, unsigned op, int reg, int other) {
  x86_opcode(x, prefix, wide, op, reg, 0, other);
  x86_byte(x, 0xc0u | (unsigned)(reg & 7) << 3 | (unsigned)(other & 7));
}

/* An operand in memory: BASE + INDEX * SCALE + OFFSET, each part optional. */
static void x86_rm(X86 *x, unsigned prefix, int wide, unsigned op, int reg, int base,
                   int index, unsigned scale, int32_t offset) {
  x86_opcode(x, prefix, wide, op, reg, index < 0 ? 0 : index, base < 0 ? 0 : base);
  unsigned field = (unsigned)(reg & 7) << 3;
  int small = offset >= -128 && offset < 128;
  unsigned mode = base < 0 ? 0 : !offset && (base & 7) != RBP ? 0 : small ? 0x40 : 0x80;
  if (index >= 0 || base < 0 || (base & 7) == RSP) {
    unsigned shift = scale == 8 ? 3 : scale == 4 ? 2 : scale == 2 ? 1 : 0;
    x86_byte(x, mode | field | 4);
    x86_byte(x, shift << 6 | (unsigned)((index < 0 ? RSP : index) & 7) << 3 |
                    (unsigned)(base < 0 ? RBP : base & 7));
  } else {
    x86_byte(x, mode | field | (unsigned)(base & 7));
  }
  if (base < 0 || mode == 0x80) {
    x86_word(x, (uint32_t)offset);
  } else if (mode == 0x40) {
    x86_byte(x, (uint32_t)offset & 255);
  }
}

static void x86_load(X86 *x, int wide, int reg, int base, int32_t offset) {
  x86_rm(x, 0, wide, 0x8b, reg, base, X86_NONE, 1, offset);
}

static void x86_store(X86 *x, int wide, int reg, int base, int32_t offset) {
  x86_rm(x, 0, wide, 0x89, reg, base, X86_NONE, 1, offset);
}

static void x86_copy(X86 *x, int wide, int to, int from) {
  if (to != from || !wide) {
    x86_rr(x, 0, wide, 0x8b, to, from);
  }
}

static void x86_number(X86 *x, int reg, uint64_t value) {
  if (!value) {
    x86_rr(x, 0, 0, 0x33, reg, reg);
  } else {
    x86_opcode(x, 0, value > UINT32_MAX, 0xb8u | (unsigned)(reg & 7), 0, 0, reg);
    if (value > UINT32_MAX) {
      x86_wide(x, value);
    } else {
      x86_word(x, (uint32_t)value);
    }
  }
}

/* An address, always with all its bytes, so that kept code can get another one. */
static void x86_address_of(X86 *x, int reg, const void *address, unsigned step) {
  if (x->fix_count == x->fix_capacity) {
    x->fix_capacity = x->fix_capacity ? 2 * x->fix_capacity : 32;
    x->fixes = realloc(x->fixes, x->fix_capacity * sizeof *x->fixes);
    if (!x->fixes) {
      zx_error("out of memory");
    }
  }
  x86_opcode(x, 0, 1, 0xb8u | (unsigned)(reg & 7), 0, 0, reg);
  x->fixes[x->fix_count++] = (uint32_t)x->count << 1 | step;
  x86_wide(x, (uintptr_t)address);
}

/* Moves the addresses in CODE. */
static void x86_fix(uint8_t *code, const uint32_t *fixes, uint32_t count,
                    uintptr_t functions, uintptr_t steps) {
  for (uint32_t i = 0; i < count; i++) {
    uint8_t *at = code + (fixes[i] >> 1);
    uint64_t address;
    memcpy(&address, at, sizeof address);
    address += fixes[i] & 1 ? steps : functions;
    memcpy(at, &address, sizeof address);
  }
}

/* One of add 0, or 1, and 4, sub 5, xor 6 and cmp 7 with a constant. */
static void x86_with(X86 *x, int wide, unsigned op, int reg, int32_t value) {
  int small = value >= -128 && value < 128;
  x86_rr(x, 0, wide, small ? 0x83 : 0x81, (int)op, reg);
  if (small) {
    x86_byte(x, (uint32_t)value & 255);
  } else {
    x86_word(x, (uint32_t)value);
  }
}

static int32_t x86_slot(uint32_t reg) {
  return (int32_t)(reg * 8);
}

/* The place of a tagged register. */
static int32_t x86_tagged(const X86 *x, uint32_t reg) {
  return (int32_t)(x->plan->registers * 8 + reg * sizeof(ZxValue));
}

static void x86_unlock(X86 *x) {
  memset(x->locked, 0, sizeof x->locked);
}

static void x86_forget_all(X86 *x) {
  memset(x->holds, 0xff, sizeof x->holds);
  for (int i = 0; i < X86_HOSTS; i++) {
    x->holds[i][0] = x->pins[i];
  }
}

/* The xmm register that keeps REG in this loop, or X86_NONE. */
static int x86_pinned_float(const X86 *x, uint32_t reg) {
  for (int i = 0; i < X86_FLOATS; i++) {
    if (x->floats[i] == reg) {
      return i + 2;
    }
  }
  return X86_NONE;
}

static void x86_forget(X86 *x, uint32_t reg) {
  for (int i = 0; i < X86_HOSTS; i++) {
    for (int j = 0; j < 2; j++) {
      if (x->holds[i][j] == reg && (j || x->pins[i] != reg)) {
        x->holds[i][j] = WORD_NONE;
      }
    }
  }
}

static int x86_pinned(const X86 *x, uint32_t reg) {
  for (int i = X86_HOSTS - X86_PINS; i < X86_HOSTS; i++) {
    if (x->pins[i] == reg) {
      return i;
    }
  }
  return X86_NONE;
}

/* A step has written REG in memory from xmm register FROM. */
static void x86_float_stored(X86 *x, uint32_t reg, int from) {
  int pin = x86_pinned(x, reg), kept = x86_pinned_float(x, reg);
  x86_forget(x, reg);
  if (pin >= 0) {
    x->holds[pin][1] = WORD_NONE;
    x86_load(x, 1, x86_hosts[pin], RBX, x86_slot(reg));
  }
  if (kept >= 0 && kept != from) {
    x86_rr(x, 0x66, 0, 0x128, kept, from);
  }
}

static int x86_host_index(int host) {
  int i = 0;
  while (x86_hosts[i] != host) {
    i++;
  }
  return i;
}

/* Empties one host register, for an instruction that needs just that one. */
static void x86_empty(X86 *x, int host) {
  int i = x86_host_index(host);
  x->holds[i][0] = x->holds[i][1] = WORD_NONE;
}

/* A host register for a new value. */
static int x86_new(X86 *x) {
  int best = X86_NONE;
  for (int i = 0; i < X86_HOSTS; i++) {
    if (x->locked[i] || x->pins[i] != WORD_NONE) {
      continue;
    }
    if (x->holds[i][0] == WORD_NONE && x->holds[i][1] == WORD_NONE) {
      best = i;
      break;
    }
    if (best < 0 || x->used[i] < x->used[best]) {
      best = i;
    }
  }
  x->holds[best][0] = x->holds[best][1] = WORD_NONE;
  x->locked[best] = 1;
  x->used[best] = ++x->clock;
  return x86_hosts[best];
}

/* The host register that has the value of REG. */
static int x86_use(X86 *x, uint32_t reg) {
  for (int i = 0; i < X86_HOSTS; i++) {
    if (x->holds[i][0] == reg || x->holds[i][1] == reg) {
      x->locked[i] = 1;
      x->used[i] = ++x->clock;
      return x86_hosts[i];
    }
  }
  int host = x86_new(x);
  x86_load(x, 1, host, RBX, x86_slot(reg));
  x->holds[x86_host_index(host)][0] = reg;
  return host;
}

/* HOST, which X86_NEW or X86_USE gave, now also has the value of REG. */
static void x86_set(X86 *x, uint32_t reg, int host) {
  int pin = x86_pinned(x, reg), kept = x86_pinned_float(x, reg);
  x86_forget(x, reg);
  x86_store(x, 1, host, RBX, x86_slot(reg));
  if (kept >= 0) {
    x86_rr(x, 0x66, 1, 0x16e, kept, host);
  }
  if (pin >= 0) {
    if (x86_hosts[pin] != host) {
      x->holds[pin][1] = WORD_NONE;
      x86_copy(x, 1, x86_hosts[pin], host);
    }
    return;
  }
  uint32_t *holds = x->holds[x86_host_index(host)];
  holds[holds[0] == WORD_NONE ? 0 : 1] = reg;
}

static void x86_jump_to(X86 *x, uint32_t step) {
  if (x->jump_count == x->jump_capacity) {
    x->jump_capacity *= 2;
    x->jumps = realloc(x->jumps, x->jump_capacity * sizeof *x->jumps);
    if (!x->jumps) {
      zx_error("out of memory");
    }
  }
  x->jumps[x->jump_count++] = (X86Jump){(uint32_t)x->count, step};
  x86_word(x, 0);
}

/* Jumps to the start of the loop from inside it find its values in place. */
static int x86_jump_back(X86 *x, uint32_t step) {
  if (step != x->loop) {
    return 0;
  }
  x86_word(x, (uint32_t)(x->loop_code - (x->count + 4)));
  return 1;
}

static void x86_jump(X86 *x, uint32_t step) {
  x86_byte(x, 0xe9);
  if (x86_jump_back(x, step)) {
    return;
  }
  x86_jump_to(x, step);
}

static void x86_branch(X86 *x, unsigned condition, uint32_t step) {
  x86_byte(x, 0x0f);
  x86_byte(x, 0x80 | condition);
  if (x86_jump_back(x, step)) {
    return;
  }
  x86_jump_to(x, step);
}

/* The rare way out of step I. Its number stands for code after the last step. */
static void x86_rare(X86 *x, unsigned condition, uint32_t i) {
  x86_branch(x, condition, x->plan->count + i);
}

static void x86_call(X86 *x, uintptr_t function) {
  x86_address_of(x, RAX, (const void *)function, 0);
  x86_rr(x, 0, 0, 0xff, 2, RAX);
}

/* Calls one of the functions of words.h that take the runtime, the registers and
   the step. */
static void x86_help(X86 *x, uintptr_t function, uint32_t i) {
  x86_copy(x, 1, RDI, R15);
  x86_copy(x, 1, RSI, RBX);
  x86_address_of(x, RDX, &x->plan->steps[i], 1);
  x86_call(x, function);
}

/* Linear memory may have grown, or have come to be. */
static void x86_memory_again(X86 *x) {
  x86_load(x, 1, R13, R15, offsetof(ZxRuntime, memory) + offsetof(ZxMemory, base));
  x86_load(x, 0, RBP, R15, offsetof(ZxRuntime, memory) + offsetof(ZxMemory, size));
}

/* BASE + INDEX * SCALE + OFFSET as a word in TO. */
static void x86_sum(X86 *x, int to, uint32_t base, uint32_t index, uint32_t scale,
                    uint32_t offset) {
  int b = base == WORD_NONE ? X86_NONE : x86_use(x, base), i = x86_use(x, index);
  if (scale != 1 && scale != 2 && scale != 4 && scale != 8) {
    x86_rr(x, 0, 0, 0x69, R10, i);
    x86_word(x, scale);
    i = R10;
    scale = 1;
  }
  x86_rm(x, 0, 0, 0x8d, to, b, i, scale, (int32_t)offset);
}

/* The host register with the address of an access of BYTES, checked. */
static int x86_address(X86 *x, uint32_t base, uint32_t offset, uint32_t bytes,
                       uint32_t i) {
  int at = x86_use(x, base);
  if (offset) {
    x86_rm(x, 0, 0, 0x8d, R10, at, X86_NONE, 1, (int32_t)offset);
    at = R10;
  }
  x86_rm(x, 0, 1, 0x8d, R11, at, X86_NONE, 1, (int32_t)bytes);
  x86_rr(x, 0, 1, 0x3b, R11, RBP);
  x86_rare(x, CC_A, i);
  return at;
}

static int x86_indexed(X86 *x, uint32_t base, uint32_t index, uint32_t scale,
                       uint32_t offset, uint32_t bytes, uint32_t i) {
  x86_sum(x, R10, base, index, scale, offset);
  x86_rm(x, 0, 1, 0x8d, R11, R10, X86_NONE, 1, (int32_t)bytes);
  x86_rr(x, 0, 1, 0x3b, R11, RBP);
  x86_rare(x, CC_A, i);
  return R10;
}

/* PREFIX and OP on xmm register TO and the number in register REG. */
static void x86_float_with(X86 *x, unsigned prefix, unsigned op, int to, uint32_t reg) {
  int kept = x86_pinned_float(x, reg);
  if (kept >= 0) {
    x86_rr(x, prefix, 0, op, to, kept);
  } else {
    x86_rm(x, prefix, 0, op, to, RBX, X86_NONE, 1, x86_slot(reg));
  }
}

static void x86_float_get(X86 *x, int to, uint32_t reg) {
  int kept = x86_pinned_float(x, reg);
  if (kept >= 0) {
    x86_rr(x, 0x66, 0, 0x128, to, kept);
  } else {
    x86_rm(x, 0xf2, 0, 0x110, to, RBX, X86_NONE, 1, x86_slot(reg));
  }
}

static void x86_float_set(X86 *x, uint32_t reg, int from) {
  x86_rm(x, 0xf2, 0, 0x111, from, RBX, X86_NONE, 1, x86_slot(reg));
  x86_float_stored(x, reg, from);
}

static void x86_read(X86 *x, uint32_t kind, uint32_t to, int at) {
  static const struct {
    uint16_t op;
    uint8_t wide;
  } forms[] = {{0x1b6, 0}, {0x1be, 0}, {0x1b7, 0}, {0x1bf, 0},
               {0x8b, 0},  {0x8b, 1},  {0, 0},     {0x8b, 1}};

  if (kind == ZX_LOAD_F32) {
    x86_rm(x, 0xf3, 0, 0x15a, 0, R13, at, 1, 0);
    x86_float_set(x, to, 0);
    return;
  }
  if (kind == ZX_LOAD_F64 && x86_pinned_float(x, to) >= 0) {
    x86_rm(x, 0xf2, 0, 0x110, 0, R13, at, 1, 0);
    x86_float_set(x, to, 0);
    return;
  }
  int host = x86_new(x);
  x86_rm(x, 0, forms[kind].wide, forms[kind].op, host, R13, at, 1, 0);
  x86_set(x, to, host);
}

static void x86_write(X86 *x, uint32_t kind, uint32_t from, int at) {
  if (kind == ZX_STORE_F32) {
    x86_float_with(x, 0xf2, 0x15a, 0, from);
    x86_rm(x, 0xf3, 0, 0x111, 0, R13, at, 1, 0);
    return;
  }
  int host = x86_use(x, from);
  if (kind == ZX_STORE_I8) {
    x86_rm(x, 0, 2, 0x88, host, R13, at, 1, 0);
  } else {
    x86_rm(x, kind == ZX_STORE_I16 ? 0x66 : 0, kind > ZX_STORE_I32, 0x89, host, R13, at,
           1, 0);
  }
}

static void x86_write_constant(X86 *x, uint32_t kind, uint32_t value, int at) {
  if (kind == ZX_STORE_F32) {
    float number = (float)word_double(value);
    memcpy(&value, &number, sizeof value);
    kind = ZX_STORE_I32;
  }
  if (kind > ZX_STORE_I32 && value > INT32_MAX) {
    x86_number(x, R11, value);
    x86_rm(x, 0, 1, 0x89, R11, R13, at, 1, 0);
    return;
  }
  x86_rm(x, kind == ZX_STORE_I16 ? 0x66 : 0, kind > ZX_STORE_I32,
         kind == ZX_STORE_I8 ? 0xc6 : 0xc7, 0, R13, at, 1, 0);
  x86_byte(x, value & 255);
  if (kind > ZX_STORE_I8) {
    x86_byte(x, value >> 8 & 255);
  }
  if (kind > ZX_STORE_I16) {
    x86_byte(x, value >> 16 & 255);
    x86_byte(x, value >> 24);
  }
}

static void x86_move(X86 *x, uint32_t to, uint32_t from) {
  int kept = x86_pinned_float(x, from);
  if (kept >= 0) {
    x86_float_set(x, to, kept);
    return;
  }
  x86_set(x, to, x86_use(x, from));
  x86_unlock(x);
}

/* Integer steps in the order of ZX_WORD_BINARY. Y is a register or the constant K. */
static void x86_binary(X86 *x, unsigned op, int wide, const ZxWordStep *s,
                       int constant) {
  enum { ADD, SUB, MUL, BAND, BOR, XOR, SHL, LSHR, ASHR };

  static const uint8_t forms[] = {0x03, 0x2b, 0, 0x23, 0x0b, 0x33},
                       numbers[] = {0, 5, 0, 4, 1, 6}, shifts[] = {4, 5, 7};
  int32_t k = (int32_t)s->k;
  int b = x86_use(x, s->b);
  if (op >= SHL && !constant) {
    int c = x86_use(x, s->c);
    x86_copy(x, 1, R11, b);
    if (c != RCX) {
      x86_empty(x, RCX);
      x86_copy(x, 1, RCX, c);
    }
    x86_rr(x, 0, wide, 0xd3, shifts[op - SHL], R11);
    int to = x86_new(x);
    x86_copy(x, 1, to, R11);
    x86_set(x, s->a, to);
    return;
  }
  int c = constant ? X86_NONE : x86_use(x, s->c), to = x86_new(x);
  if (op == MUL && constant) {
    x86_rr(x, 0, wide, 0x69, to, b);
    x86_word(x, s->k);
  } else {
    x86_copy(x, 1, to, b);
    if (op >= SHL) {
      x86_rr(x, 0, wide, 0xc1, shifts[op - SHL], to);
      x86_byte(x, s->k & (wide ? 63 : 31));
    } else if (constant) {
      x86_with(x, wide, numbers[op], to, k);
    } else {
      x86_rr(x, 0, wide, op == MUL ? 0x1af : forms[op], to, c);
    }
  }
  x86_set(x, s->a, to);
}

static void x86_compare(X86 *x, int wide, uint32_t left, uint32_t right, int constant,
                        uint32_t k) {
  int a = x86_use(x, left);
  if (!constant) {
    x86_rr(x, 0, wide, 0x3b, a, x86_use(x, right));
  } else if (k) {
    x86_with(x, wide, 7, a, (int32_t)k);
  } else {
    x86_rr(x, 0, wide, 0x85, a, a);
  }
}

/* The flag CONDITION as a word in register A. */
static void x86_flag(X86 *x, uint32_t a, unsigned condition) {
  x86_rr(x, 0, 2, 0x190 | condition, 0, R11);
  int to = x86_new(x);
  x86_rr(x, 0, 2, 0x1b6, to, R11);
  x86_set(x, a, to);
}

static void x86_divide(X86 *x, const ZxWordStep *s, uint32_t i, int is_signed,
                       int rest) {
  int b = x86_use(x, s->b), c = x86_use(x, s->c);
  x86_rr(x, 0, 0, 0x85, c, c);
  x86_rare(x, CC_E, i);
  if (is_signed) {
    /* As 64 bits the smallest word divided by minus one has a result. */
    x86_rr(x, 0, 1, 0x63, R10, b);
    x86_rr(x, 0, 1, 0x63, R11, c);
  } else {
    x86_copy(x, 1, R10, b);
    x86_copy(x, 1, R11, c);
  }
  x86_empty(x, RAX);
  x86_empty(x, RDX);
  x86_copy(x, 1, RAX, R10);
  if (is_signed) {
    x86_byte(x, 0x48);
    x86_byte(x, 0x99);
    x86_rr(x, 0, 1, 0xf7, 7, R11);
  } else {
    x86_number(x, RDX, 0);
    x86_rr(x, 0, 0, 0xf7, 6, R11);
  }
  int from = rest ? RDX : RAX;
  x86_copy(x, 0, from, from);
  x86_set(x, s->a, from);
}

static void x86_float(X86 *x, const ZxWordStep *s, unsigned op, int narrow) {
  unsigned prefix = narrow ? 0xf3 : 0xf2;
  if (narrow) {
    x86_float_with(x, 0xf2, 0x15a, 0, s->b);
    x86_float_with(x, 0xf2, 0x15a, 1, s->c);
    x86_rr(x, prefix, 0, op, 0, 1);
    x86_rr(x, 0xf3, 0, 0x15a, 0, 0);
  } else {
    x86_float_get(x, 0, s->b);
    x86_float_with(x, prefix, op, 0, s->c);
  }
  x86_float_set(x, s->a, 0);
}

/* Whether X86_CONVERT writes the conversion K of a step. */
static int x86_converts(uint32_t k) {
  uint32_t from = k >> 8 & 255, to = k >> 16;
  switch (k & 255) {
  case 3:
    return from == ZX01_I32 || from == ZX01_I64;
  case 4:
    return from == ZX01_I32;
  case 5:
  case 6:
    return to == ZX01_I32;
  case 8:
  case 10:
    return 1;
  case 9:
    return from == ZX01_F32 || to == ZX01_F32;
  default:
    return 0;
  }
}

static void x86_convert(X86 *x, const ZxWordStep *s, uint32_t i) {
  enum { TO_INTEGER = 0x12c, FROM_INTEGER = 0x12a, TO_XMM = 0x16e, SPARE = 12 };

  uint32_t mode = s->k & 255, from = s->k >> 8 & 255, to = s->k >> 16;
  if (mode == 3 || mode == 4) {
    /* A zero-extended word is the same number as 64 signed bits. */
    int narrow = to == ZX01_F32;
    x86_rr(x, 0, 0, 0x157, 0, 0);
    x86_rr(x, narrow ? 0xf3 : 0xf2, mode == 4 || from == ZX01_I64, FROM_INTEGER, 0,
           x86_use(x, s->b));
    if (narrow) {
      x86_rr(x, 0xf3, 0, 0x15a, 0, 0);
    }
    x86_float_set(x, s->a, 0);
    return;
  }
  if (mode == 8 || mode == 9) {
    /* The bits are those of a binary32 value. */
    if (from == ZX01_I32) {
      x86_rr(x, 0x66, 0, TO_XMM, 0, x86_use(x, s->b));
    } else {
      x86_float_with(x, 0xf2, 0x15a, 0, s->b);
    }
    if (to == ZX01_I32) {
      int bits = x86_new(x);
      x86_rr(x, 0x66, 0, 0x17e, 0, bits);
      x86_set(x, s->a, bits);
    } else {
      x86_rr(x, 0xf3, 0, 0x15a, 0, 0);
      x86_float_set(x, s->a, 0);
    }
    return;
  }
  x86_float_get(x, 0, s->b);
  x86_rr(x, 0xf2, 1, TO_INTEGER, R10, 0);
  if (mode == 10) {
    /* A number outside 64 bits gives the smallest one, the only word from which one
       cannot subtract 1. It then loses its multiple of 2^32, exactly. That is the
       number itself from 2^84 up, and what has no integer gives the smallest again. */
    x86_with(x, 1, 7, R10, 1);
    x86_byte(x, 0x71);
    size_t skip = x->count;
    x86_byte(x, 0);
    x86_number(x, R11, UINT64_C(0x3df0000000000000)); /* 2^-32 */
    x86_rr(x, 0x66, 1, TO_XMM, 1, R11);
    x86_rr(x, 0xf2, 0, 0x159, 1, 0);
    x86_rr(x, 0xf2, 1, TO_INTEGER, R10, 1);
    x86_rr(x, 0xf2, 1, FROM_INTEGER, 1, R10);
    x86_number(x, R11, UINT64_C(0xc1f0000000000000)); /* -2^32 */
    x86_rr(x, 0x66, 1, TO_XMM, SPARE, R11);
    x86_rr(x, 0xf2, 0, 0x159, 1, SPARE);
    x86_rr(x, 0xf2, 0, 0x158, 0, 1);
    x86_rr(x, 0xf2, 1, TO_INTEGER, R10, 0);
    x->bytes[skip] = (uint8_t)(x->count - skip - 1);
  } else {
    x86_rr(x, 0, mode == 5, mode == 5 ? 0x63 : 0x8b, R11, R10);
    x86_rr(x, 0, 1, 0x3b, R11, R10);
    x86_rare(x, CC_NE, i);
  }
  int word = x86_new(x);
  x86_copy(x, 0, word, R10);
  x86_set(x, s->a, word);
}

/* Writes the test and, when the next step only branches on it, that branch too.
   Returns whether it did. */
static int x86_float_test(X86 *x, const ZxWordStep *s, uint32_t op, uint32_t i) {
  /* Less than is greater than with the sides exchanged, so no test holds for NaN. */
  int swap = op == WORD_F64_LT || op == WORD_F64_LE;
  x86_float_get(x, 0, swap ? s->c : s->b);
  x86_float_with(x, 0x66, 0x12e, 0, swap ? s->b : s->c);
  if (op == WORD_F64_EQ || op == WORD_F64_NE) {
    int equal = op == WORD_F64_EQ;
    x86_rr(x, 0, 2, 0x190 | (equal ? CC_NP : CC_P), 0, R10);
    x86_rr(x, 0, 2, 0x190 | (equal ? CC_E : CC_NE), 0, R11);
    x86_rr(x, 0, 2, equal ? 0x22 : 0x0a, R11, R10);
    int to = x86_new(x);
    x86_rr(x, 0, 2, 0x1b6, to, R11);
    x86_set(x, s->a, to);
    return 0;
  }
  unsigned holds = op == WORD_F64_LT || op == WORD_F64_GT ? CC_A : CC_AE;
  x86_flag(x, s->a, holds); /* Keeps the flags. */
  if (i + 1 < x->plan->count && !x->label[i + 1] && s[1].a == s->a &&
      (s[1].go == WORD_IF_FALSE || s[1].go == WORD_IF_TRUE)) {
    x86_branch(x, s[1].go == WORD_IF_TRUE ? holds : holds ^ 1,
               i + 1 + (uint32_t)s[1].t);
    return 1;
  }
  return 0;
}

/* Leaves the address of the slots of module M in r10. */
static void x86_globals(X86 *x, uint32_t m) {
  x86_load(x, 1, R10, R15, offsetof(ZxRuntime, program) + offsetof(ZxProgram, modules));
  x86_load(x, 1, R10, R10,
           (int32_t)(m * sizeof(ZxModule) + offsetof(ZxModule, globals)));
}

static void x86_copy_value(X86 *x, int to, int32_t to_offset, int from,
                           int32_t from_offset) {
  x86_rm(x, 0, 0, 0x110, 0, from, X86_NONE, 1, from_offset);
  x86_rm(x, 0, 0, 0x111, 0, to, X86_NONE, 1, to_offset);
}

static void x86_clear_values(X86 *x, int base, int32_t offset, uint32_t count) {
  x86_rr(x, 0, 0, 0x157, 0, 0);
  if (count <= 24) {
    for (uint32_t i = 0; i < count; i++) {
      x86_rm(x, 0, 0, 0x111, 0, base, X86_NONE, 1, offset + (int32_t)(i * 16));
    }
    return;
  }
  x86_rm(x, 0, 1, 0x8d, R10, base, X86_NONE, 1, offset);
  x86_number(x, R11, count);
  size_t top = x->count;
  x86_rm(x, 0, 0, 0x111, 0, R10, X86_NONE, 1, 0);
  x86_with(x, 1, 0, R10, 16);
  x86_with(x, 0, 5, R11, 1);
  x86_byte(x, 0x75);
  x86_byte(x, (unsigned)(top - (x->count + 1)) & 255);
}

static __attribute__((noinline)) void word_turn(ZxRuntime *r, uint64_t *regs,
                                                const ZxWordStep *s) {
  ZxWords *plan = (ZxWords *)(uintptr_t)word_frame(regs)->plan;
  if (!(++plan->turns % ZX_STEP_LOOK)) {
    word_look(r, regs, s);
  }
}

static int word_true(const ZxValue *value) {
  return zx_step_condition(value);
}

/* Goes to STEP when the tagged value at BASE + OFFSET is true, or when it is not. */
static void x86_truth(X86 *x, int base, int32_t offset, int when, uint32_t step) {
  x86_forget_all(x);
  x86_rm(x, 0, 0, 0x83, 7, base, X86_NONE, 1,
         offset + (int32_t)offsetof(ZxValue, type));
  x86_byte(x, ZX_VOID & 255);
  x86_byte(x, 0x74);
  size_t skip = x->count;
  x86_byte(x, 0);
  x86_rm(x, 0, 1, 0x8d, RDI, base, X86_NONE, 1, offset);
  x86_call(x, (uintptr_t)word_true);
  x86_rr(x, 0, 0, 0x85, RAX, RAX);
  if (when) {
    x86_branch(x, CC_NE, step);
    x->bytes[skip] = (uint8_t)(x->count - skip - 1);
  } else {
    x86_byte(x, 0x75);
    size_t on = x->count;
    x86_byte(x, 0);
    x->bytes[skip] = (uint8_t)(x->count - skip - 1);
    x86_jump(x, step);
    x->bytes[on] = (uint8_t)(x->count - on - 1);
  }
}

static uint32_t x86_callee(const ZxWordStep *s) {
  return (uint32_t)(((size_t)s->t - sizeof(struct ZxStepTable)) / sizeof(ZxStepSite));
}

static void x86_enter_call(X86 *x, uint32_t i) {
  const ZxWordStep *s = &x->plan->steps[i];
  const ZxFunction *f = &x->p->functions[x86_callee(s)];
  const uint16_t *from = ((const ZxWordMore *)(const void *)(s + 1))->registers;
  const int32_t next = (int32_t)s->k, frame = next - WORD_HEAD;
  x86_load(x, 1, R10, R12, s->t);
  x86_rr(x, 0, 1, 0x85, R10, R10);
  x86_rare(x, CC_E, i);
  x86_rm(x, 0, 0, 0x81, 7, R15, X86_NONE, 1, offsetof(ZxRuntime, depth));
  x86_word(x, ZX_CALL_DEPTH);
  x86_rare(x, CC_AE, i);
  x86_load(x, 0, R11, R10, offsetof(ZxWords, bytes));
  x86_rm(x, 0, 1, 0x8d, R11, RBX, R11, 1, next + (int32_t)WORD_SLACK);
  x86_rr(x, 0, 1, 0x3b, R11, R14);
  x86_rare(x, CC_A, i);
  for (uint32_t j = 0; j < f->arity; j++) {
    if (word_type_of_parameter(f, j) >= WORD_DYNAMIC) {
      /* The callee copies it from there, once its own values are clear. */
      x86_rm(x, 0, 1, 0x8d, R11, RBX, X86_NONE, 1, x86_tagged(x, from[j]));
      x86_store(x, 1, R11, RBX, next + x86_slot(j));
    } else if (x86_slot(from[j]) != next + x86_slot(j)) {
      x86_store(x, 1, x86_use(x, from[j]), RBX, next + x86_slot(j));
      x86_unlock(x);
    }
  }
  x86_address_of(x, R11, s, 1);
  x86_store(x, 1, R11, RBX, (int32_t)offsetof(ZxWordFrame, at) - WORD_HEAD);
  x86_store(x, 1, RBX, RBX, frame + (int32_t)offsetof(ZxWordFrame, caller));
  x86_store(x, 1, R10, RBX, frame + (int32_t)offsetof(ZxWordFrame, plan));
  x86_rm(x, 0, 1, 0xc7, 0, RBX, X86_NONE, 1,
         frame + (int32_t)offsetof(ZxWordFrame, linked));
  x86_word(x, 0);
  x86_rm(x, 0, 0, 0x83, 0, R15, X86_NONE, 1, offsetof(ZxRuntime, depth));
  x86_byte(x, 1);
  x86_with(x, 1, 0, RBX, next);
  x86_rm(x, 0, 0, 0xff, 2, R10, X86_NONE, 1, offsetof(ZxWords, entry));
  x86_with(x, 1, 5, RBX, next);
  x86_forget_all(x);
  if (word_type_of_result(f) >= WORD_DYNAMIC) {
    x86_copy_value(x, RBX, x86_tagged(x, s->a), RAX, 0);
  } else {
    x->locked[x86_host_index(RAX)] = 1;
    x86_set(x, s->a, RAX);
  }
}

static void x86_leave(X86 *x) {
  x86_rm(x, 0, 0, 0x83, 5, R15, X86_NONE, 1, offsetof(ZxRuntime, depth));
  x86_byte(x, 1);
  x86_with(x, 1, 0, RSP, 8);
  x86_byte(x, 0xc3);
}

static void x86_enter_memory(X86 *x, const ZxWordStep *s, uint32_t i) {
  const int32_t stack = offsetof(ZxRuntime, memory) + offsetof(ZxMemory, stack);
  uint32_t room = (s->k + 15) & ~UINT32_C(15);
  x86_forget_all(x);
  if (!room || room > 256 || s->k > 256) {
    x86_number(x, RCX, s->k);
    x86_help(x, (uintptr_t)word_enter, i);
    x86_memory_again(x);
  } else {
    x86_load(x, 0, RAX, R15, stack);
    x86_with(x, 0, 5, RAX, (int32_t)room);
    x86_rare(x, CC_B, i);
    x86_rm(x, 0, 0, 0x3b, RAX, R15, X86_NONE, 1,
           offsetof(ZxRuntime, memory) + offsetof(ZxMemory, stack_limit));
    x86_rare(x, CC_B, i);
    x86_store(x, 0, RAX, R15, stack);
    x86_rr(x, 0, 0, 0x157, 0, 0);
    for (uint32_t j = 0; j < room; j += 16) {
      x86_rm(x, 0, 0, 0x111, 0, R13, RAX, 1, (int32_t)j);
    }
  }
  /* A helper returns 32 bits. */
  x86_copy(x, 0, RAX, RAX);
}

/* Code that follows the last step: what step I does when its usual way ends. Where it
   goes on, only the result of the step is in a host register, as on the usual way. */
static void x86_rare_code(X86 *x, uint32_t i) {
  const ZxWordStep *s = &x->plan->steps[i];
  if (s->go >= WORD_CALL0 || s->go == WORD_CALLN) {
    x86_help(x, (uintptr_t)word_call_out, i);
    x86_memory_again(x);
    x86_load(x, 1, RAX, RBX, x86_slot(s->a));
    x86_jump(x, i + s->b);
  } else if (s->go == WORD_ENTERK) {
    x86_number(x, RCX, s->k);
    x86_help(x, (uintptr_t)word_enter, i);
    x86_memory_again(x);
    x86_copy(x, 0, RAX, RAX);
    x86_store(x, 1, RAX, RBX, x86_slot(s->a));
    x86_jump(x, i + 1);
  } else if (s->go >= WORD_SDIV && s->go <= WORD_UREM) {
    x86_help(x, (uintptr_t)word_by_zero, i);
  } else if (s->go == WORD_CONVERT) {
    x86_help(x, (uintptr_t)word_convert, i); /* Reports the number. */
  } else {
    x86_help(x, (uintptr_t)word_outside, i);
  }
}

/* Whether step S stays in its own code, so that every register keeps its value. */
static int x86_alone(const ZxWordStep *s) {
  switch (s->go) {
  case WORD_CALLN:
  case WORD_TURN:
  case WORD_ENTER:
  case WORD_ENTERK:
  case WORD_MEMORY:
  case WORD_MEMORY_VOID:
  case WORD_ANY:
  case WORD_WIDE:
  case WORD_UNLESS_DYN:
  case WORD_IF_DYN:
  case WORD_UNLESS_GLOBAL:
  case WORD_IF_GLOBAL:
    return 0;
  case WORD_CONVERT:
    return x86_converts(s->k);
  default:
    return s->go < WORD_CALL0;
  }
}

/* Counts what a step does with its registers: numbers in FLOATS, others in WORDS. */
static void x86_uses(const ZxWordStep *s, uint32_t *words, uint32_t *floats) {
  uint32_t op = (uint32_t)s->go;
  if (op >= WORD_F64_ADD && op <= WORD_F64_GE) {
    if (op >= WORD_F64_EQ) {
      words[s->a]++;
    } else {
      floats[s->a]++;
    }
    floats[s->b]++;
    floats[s->c] += op != WORD_F64_NEG;
  } else if (op == WORD_SIGNED_F64 || op == WORD_WORD_F64) {
    floats[s->a]++;
    words[s->b]++;
  } else if (op == WORD_CONVERT) {
    uint32_t from = s->k >> 8 & 255, to = s->k >> 16;
    *(to == ZX01_F32 || to == ZX01_F64 ? &floats[s->a] : &words[s->a]) += 1;
    *(from == ZX01_F32 || from == ZX01_F64 ? &floats[s->b] : &words[s->b]) += 1;
  } else if (op == WORD_LOAD_F64 || op == WORD_LOAD_F32 || op == WORD_LOADX_F64 ||
             op == WORD_LOADX_F32) {
    floats[s->a]++;
    words[s->b]++;
    words[s->c] += op == WORD_LOADX_F64 || op == WORD_LOADX_F32;
  } else if (op == WORD_ADDK || op == WORD_ADDK_JUMP ||
             (op >= WORD_I32_ADD && op <= WORD_I64_LSHR_K)) {
    /* A constant leaves C unused, and zero. */
    words[s->a]++;
    words[s->b]++;
    if (op >= WORD_I32_ADD && !((op - WORD_I32_ADD) & 1)) {
      words[s->c]++;
    }
  } else if (op >= WORD_LOAD_U8 && op <= WORD_LOADX_F64) {
    words[s->a]++;
    words[s->b]++;
    words[s->c] += (op - WORD_LOAD_U8) & 1;
  } else if (op >= WORD_STORE_I8 && op <= WORD_STOREK_POINTER) {
    words[s->a]++;
    if ((op - WORD_STORE_I8) % 3 != 2) {
      words[s->b]++;
    }
    words[s->c] += (op - WORD_STORE_I8) % 3 == 1;
  } else if ((op >= WORD_IF_0 && op <= WORD_IF_9_K) ||
             (op >= WORD_IF64_0 && op <= WORD_IF64_9_K)) {
    uint32_t n = op >= WORD_IF64_0 ? op - WORD_IF64_0 : op - WORD_IF_0;
    words[s->a]++;
    words[s->b] += !(n & 1);
  }
}

/* The step that jumps back to step TOP, when what lies between is a loop that keeps to
   itself and that nothing enters behind its start. Else 0. */
static uint32_t x86_loop_end(const X86 *x, uint32_t top) {
  const ZxWords *plan = x->plan;
  uint32_t end = 0;
  for (uint32_t i = top; i < plan->count && i < top + 64; i++) {
    const ZxWordStep *s = &plan->steps[i];
    if (!x86_alone(s)) {
      break;
    }
    if ((word_goes(s->go) && i + (uint32_t)s->t == top) ||
        (s->go == WORD_MOVE2_JUMP && i + s->k == top)) {
      end = i;
    }
    i += (uint32_t)word_extra(s);
  }
  for (uint32_t i = 0; end && i < plan->count; i++) {
    const ZxWordStep *s = &plan->steps[i];
    uint32_t to = word_goes(s->go)           ? i + (uint32_t)s->t
                  : s->go == WORD_MOVE2_JUMP ? i + s->k
                                             : top;
    if ((i < top || i > end) && to > top && to <= end) {
      return 0;
    }
    i += (uint32_t)word_extra(s);
  }
  for (uint32_t i = 0; end && i < plan->loop_count; i++) {
    if (plan->loops[i].step > top && plan->loops[i].step <= end) {
      return 0;
    }
  }
  return end;
}

/* Gives the values that the loop from TOP to END uses most a register of their own. */
static void x86_begin_loop(X86 *x, uint32_t top, uint32_t end, uint32_t *words) {
  uint32_t n = x->plan->registers, *floats = words + n;
  memset(words, 0, 2 * (size_t)n * sizeof *words);
  for (uint32_t i = top; i <= end; i++) {
    x86_uses(&x->plan->steps[i], words, floats);
    i += (uint32_t)word_extra(&x->plan->steps[i]);
  }
  for (int i = 0; i < X86_PINS + X86_FLOATS; i++) {
    uint32_t *uses = i < X86_PINS ? words : floats, best = 0;
    for (uint32_t reg = 0; reg < n; reg++) {
      best = uses[reg] > uses[best] ? reg : best;
    }
    if (uses[best] < 2) {
      continue;
    }
    uses[best] = 0;
    if (i < X86_PINS) {
      int host = X86_HOSTS - X86_PINS + i;
      x->pins[host] = best;
      x86_load(x, 1, x86_hosts[host], RBX, x86_slot(best));
    } else {
      x->floats[i - X86_PINS] = best;
      x86_rm(x, 0xf2, 0, 0x110, i - X86_PINS + 2, RBX, X86_NONE, 1, x86_slot(best));
    }
  }
  x->loop = top;
  x->loop_end = end;
  x->loop_code = x->count;
  x86_forget_all(x);
}

static void x86_end_loop(X86 *x) {
  memset(x->pins, 0xff, sizeof x->pins);
  memset(x->floats, 0xff, sizeof x->floats);
  x->loop = x->loop_end = WORD_NONE;
  x86_forget_all(x);
}

/* Writes step I. Returns how many steps that took, or zero if it cannot. */
static int x86_step(X86 *x, uint32_t i) {
  const ZxWordStep *s = &x->plan->steps[i];
  const uint32_t op = (uint32_t)s->go, target = i + (uint32_t)s->t;
  const int32_t line = (int32_t)offsetof(ZxFrame, line) - WORD_HEAD;
  int to;
  /* Families of steps, each in the order of its table. */
  if (op >= WORD_I32_ADD && op <= WORD_I64_LSHR_K) {
    uint32_t n = op - WORD_I32_ADD;
    x86_binary(x, n / 4, (n & 2) != 0, s, n & 1);
    return 1;
  }
  if (op >= WORD_IS_0 && op <= WORD_IS_9_K) {
    uint32_t n = op - WORD_IS_0;
    x86_compare(x, 0, s->b, s->c, n & 1, s->k);
    x86_flag(x, s->a, x86_condition[n / 2]);
    return 1;
  }
  if (op >= WORD_IF_0 && op <= WORD_IF_9_K) {
    uint32_t n = op - WORD_IF_0;
    x86_compare(x, 0, s->a, s->b, n & 1, s->k);
    x86_branch(x, x86_condition[n / 2], target);
    return 1;
  }
  if (op >= WORD_IS64_0 && op <= WORD_IS64_9_K) {
    uint32_t n = op - WORD_IS64_0;
    x86_compare(x, 1, s->b, s->c, n & 1, s->k);
    x86_flag(x, s->a, x86_condition[n / 2]);
    return 1;
  }
  if (op >= WORD_IF64_0 && op <= WORD_IF64_9_K) {
    uint32_t n = op - WORD_IF64_0;
    x86_compare(x, 1, s->a, s->b, n & 1, s->k);
    x86_branch(x, x86_condition[n / 2], target);
    return 1;
  }
  if (op >= WORD_LOAD_U8 && op <= WORD_LOADX_F64) {
    uint32_t kind = (op - WORD_LOAD_U8) / 2, bytes = word_load_width[kind];
    x86_read(x, kind, s->a,
             (op - WORD_LOAD_U8) & 1 ? x86_indexed(x, s->b, s->c, s->d, s->k, bytes, i)
                                     : x86_address(x, s->b, s->k, bytes, i));
    return 1;
  }
  if (op >= WORD_STORE_I8 && op <= WORD_STOREK_POINTER) {
    uint32_t kind = (op - WORD_STORE_I8) / 3, form = (op - WORD_STORE_I8) % 3;
    uint32_t bytes = word_store_width[kind];
    if (form == 2) {
      x86_write_constant(x, kind, s->k, x86_address(x, s->a, s->b, bytes, i));
    } else {
      x86_write(x, kind, s->b,
                form ? x86_indexed(x, s->a, s->c, s->d, s->k, bytes, i)
                     : x86_address(x, s->a, s->k, bytes, i));
    }
    return 1;
  }
  if (op >= WORD_CALL0) {
    x86_enter_call(x, i);
    return 1;
  }
  switch (op) {
  case WORD_CALLN:
    x86_enter_call(x, i);
    return 1;
  case WORD_CONST:
  case WORD_CONST_JUMP:
    to = x86_new(x);
    x86_number(x, to, s->k);
    x86_set(x, s->a, to);
    break;
  case WORD_CONST64:
    to = x86_new(x);
    x86_number(x, to, ((const ZxWordMore *)(const void *)(s + 1))->bits);
    x86_set(x, s->a, to);
    break;
  case WORD_MOVE:
  case WORD_MOVE_JUMP:
    x86_move(x, s->a, s->b);
    break;
  case WORD_MOVE2:
  case WORD_MOVE2_JUMP:
    x86_move(x, s->a, s->b);
    x86_move(x, s->c, s->d);
    break;
  case WORD_MOVE3:
    x86_move(x, s->a, s->b);
    x86_move(x, s->c, s->d);
    x86_move(x, s->e, s->f);
    break;
  case WORD_ADDK:
  case WORD_ADDK_JUMP: {
    int b = x86_use(x, s->b);
    to = x86_new(x);
    x86_rm(x, 0, 0, 0x8d, to, b, X86_NONE, 1, (int32_t)s->k);
    x86_set(x, s->a, to);
    break;
  }
  case WORD_SHLK_ADD:
    x86_sum(x, R11, s->b, s->c, UINT32_C(1) << s->d, 0);
    to = x86_new(x);
    x86_copy(x, 1, to, R11);
    x86_set(x, s->a, to);
    break;
  case WORD_SCALE:
  case WORD_SUM:
    x86_sum(x, R11, op == WORD_SUM ? s->b : WORD_NONE, s->c, s->d, s->k);
    to = x86_new(x);
    x86_copy(x, 1, to, R11);
    x86_set(x, s->a, to);
    break;
  case WORD_RSUBK: {
    int b = x86_use(x, s->b);
    to = x86_new(x);
    x86_number(x, to, s->k);
    x86_rr(x, 0, 0, 0x2b, to, b);
    x86_set(x, s->a, to);
    break;
  }
  case WORD_ASHR:
  case WORD_ASHR64:
    x86_binary(x, 8, op == WORD_ASHR64, s, 0);
    break;
  case WORD_ASHRK:
  case WORD_ASHRK64:
    x86_binary(x, 8, op == WORD_ASHRK64, s, 1);
    break;
  case WORD_SDIV:
  case WORD_SREM:
    x86_divide(x, s, i, 1, op == WORD_SREM);
    break;
  case WORD_UDIV:
  case WORD_UREM:
    x86_divide(x, s, i, 0, op == WORD_UREM);
    break;
  case WORD_NEG64: {
    int b = x86_use(x, s->b);
    to = x86_new(x);
    x86_number(x, to, 0);
    x86_rr(x, 0, 1, 0x2b, to, b);
    x86_set(x, s->a, to);
    break;
  }
  case WORD_TRUNC:
  case WORD_SEXT: {
    int b = x86_use(x, s->b);
    to = x86_new(x);
    if (op == WORD_SEXT) {
      x86_rr(x, 0, 1, 0x63, to, b);
    } else {
      x86_copy(x, 0, to, b);
    }
    x86_set(x, s->a, to);
    break;
  }
  case WORD_SIGNED_F64:
  case WORD_WORD_F64:
    /* A zero-extended word is the same number as 64 signed bits. */
    x86_rr(x, 0, 0, 0x157, 0, 0);
    x86_rr(x, 0xf2, op == WORD_WORD_F64, 0x12a, 0, x86_use(x, s->b));
    x86_float_set(x, s->a, 0);
    break;
  case WORD_CONVERT:
    if (x86_converts(s->k)) {
      x86_convert(x, s, i);
      break;
    }
    /* Fall through. */
  case WORD_WIDE:
    x86_help(x, op == WORD_WIDE ? (uintptr_t)word_wide : (uintptr_t)word_convert, i);
    x86_forget_all(x);
    x->locked[x86_host_index(RAX)] = 1;
    x86_set(x, s->a, RAX);
    break;
  case WORD_F64_ADD:
  case WORD_F32_ADD:
    x86_float(x, s, 0x158, op == WORD_F32_ADD);
    break;
  case WORD_F64_SUB:
  case WORD_F32_SUB:
    x86_float(x, s, 0x15c, op == WORD_F32_SUB);
    break;
  case WORD_F64_MUL:
  case WORD_F32_MUL:
    x86_float(x, s, 0x159, op == WORD_F32_MUL);
    break;
  case WORD_F64_DIV:
  case WORD_F32_DIV:
    x86_float(x, s, 0x15e, op == WORD_F32_DIV);
    break;
  case WORD_F64_NEG: {
    int b = x86_use(x, s->b);
    to = x86_new(x);
    x86_copy(x, 1, to, b);
    x86_rr(x, 0, 1, 0x1ba, 7, to); /* btc: turn the sign bit */
    x86_byte(x, 63);
    x86_set(x, s->a, to);
    break;
  }
  case WORD_F64_EQ:
  case WORD_F64_NE:
  case WORD_F64_LT:
  case WORD_F64_LE:
  case WORD_F64_GT:
  case WORD_F64_GE:
    return 1 + x86_float_test(x, s, op, i);
  case WORD_SELECT: {
    int b = x86_use(x, s->b), c = x86_use(x, s->c), d = x86_use(x, s->d);
    x86_copy(x, 1, R11, c);
    x86_rr(x, 0, 1, 0x85, b, b);
    x86_rr(x, 0, 1, 0x140 | CC_E, R11, d);
    /* A loop leaves three registers for values, and the operands may have all. */
    x86_unlock(x);
    to = x86_new(x);
    x86_copy(x, 1, to, R11);
    x86_set(x, s->a, to);
    break;
  }
  case WORD_JUMP:
    break;
  case WORD_TURN:
    x86_forget_all(x);
    x86_help(x, (uintptr_t)word_turn, i);
    x86_memory_again(x);
    return 1;
  case WORD_IF_FALSE:
  case WORD_IF_TRUE:
    x86_compare(x, 1, s->a, 0, 1, 0);
    x86_branch(x, op == WORD_IF_TRUE ? CC_NE : CC_E, target);
    return 1;
  case WORD_UNLESS_DYN:
  case WORD_IF_DYN:
    x86_truth(x, RBX, x86_tagged(x, s->a), op == WORD_IF_DYN, target);
    return 1;
  case WORD_UNLESS_GLOBAL:
  case WORD_IF_GLOBAL:
    x86_globals(x, s->a);
    x86_truth(x, R10, (int32_t)(s->b * sizeof(ZxValue)), op == WORD_IF_GLOBAL, target);
    return 1;
  case WORD_IF_LOADED_EQ:
  case WORD_IF_LOADED_NE: {
    int at = x86_address(x, s->a, s->b, 4, i);
    x86_rm(x, 0, 0, 0x81, 7, R13, at, 1, 0);
    x86_word(x, s->k);
    x86_branch(x, op == WORD_IF_LOADED_EQ ? CC_E : CC_NE, target);
    return 1;
  }
  case WORD_IF_BYTE_EQ:
  case WORD_IF_BYTE_NE: {
    int at = x86_indexed(x, s->a, s->b, 1, 0, 1, i);
    x86_rm(x, 0, 0, 0x80, 7, R13, at, 1, 0);
    x86_byte(x, s->k);
    x86_branch(x, op == WORD_IF_BYTE_EQ ? CC_E : CC_NE, target);
    return 1;
  }
  case WORD_GLOBAL_WORD:
    x86_globals(x, s->k);
    to = x86_new(x);
    x86_rm(x, 0xf2, 1, 0x12c, to, R10, X86_NONE, 1,
           (int32_t)(s->c * sizeof(ZxValue) + offsetof(ZxValue, number)));
    x86_copy(x, 0, to, to);
    x86_set(x, s->a, to);
    break;
  case WORD_GLOBAL_BITS:
    x86_globals(x, s->k);
    to = x86_new(x);
    x86_load(x, 1, to, R10,
             (int32_t)(s->c * sizeof(ZxValue) + offsetof(ZxValue, word)));
    x86_set(x, s->a, to);
    break;
  case WORD_GLOBAL_DYN:
    x86_globals(x, s->k);
    x86_copy_value(x, RBX, x86_tagged(x, s->a), R10, (int32_t)(s->c * sizeof(ZxValue)));
    break;
  case WORD_SET_WORD:
  case WORD_SET_BITS: {
    const int32_t slot = (int32_t)(s->c * sizeof(ZxValue));
    int from = x86_use(x, s->a),
        tag = op == WORD_SET_BITS && s->b ? ZX_WORD : ZX_NUMBER;
    x86_globals(x, s->k);
    if (op == WORD_SET_WORD) {
      x86_rr(x, 0, 0, 0x157, 0, 0);
      x86_rr(x, 0xf2, 1, 0x12a, 0, from);
      x86_rm(x, 0xf2, 0, 0x111, 0, R10, X86_NONE, 1,
             slot + (int32_t)offsetof(ZxValue, number));
    } else {
      x86_store(x, 1, from, R10, slot + (int32_t)offsetof(ZxValue, word));
    }
    x86_rm(x, 0, 0, 0xc7, 0, R10, X86_NONE, 1, slot + (int32_t)offsetof(ZxValue, type));
    x86_word(x, (uint32_t)tag);
    break;
  }
  case WORD_COPY_DYN:
    x86_copy_value(x, RBX, x86_tagged(x, s->a), RBX, x86_tagged(x, s->b));
    break;
  case WORD_LINE:
    x86_rm(x, 0, 0, 0xc7, 0, RBX, X86_NONE, 1, line);
    x86_word(x, s->k);
    break;
  case WORD_CLEAR_DYN:
    x86_clear_values(x, RBX, x86_tagged(x, s->a), s->b);
    break;
  case WORD_ENTER:
    x86_load(x, 0, RCX, RBX, x86_slot(s->b));
    x86_help(x, (uintptr_t)word_enter, i);
    x86_memory_again(x);
    x86_forget_all(x);
    x86_copy(x, 0, RAX, RAX);
    x->locked[x86_host_index(RAX)] = 1;
    x86_set(x, s->a, RAX);
    break;
  case WORD_ENTERK:
    x86_enter_memory(x, s, i);
    x->locked[x86_host_index(RAX)] = 1;
    x86_set(x, s->a, RAX);
    break;
  case WORD_LEAVE:
    x86_rm(x, 0, 0, 0x8d, R10, x86_use(x, s->b), X86_NONE, 1, 15);
    x86_with(x, 0, 4, R10, -16);
    x86_rm(x, 0, 0, 0x01, R10, R15, X86_NONE, 1,
           offsetof(ZxRuntime, memory) + offsetof(ZxMemory, stack));
    break;
  case WORD_LEAVEK:
    x86_rm(x, 0, 0, 0x81, 0, R15, X86_NONE, 1,
           offsetof(ZxRuntime, memory) + offsetof(ZxMemory, stack));
    x86_word(x, (s->k + 15) & ~UINT32_C(15));
    break;
  case WORD_MEMORY:
  case WORD_MEMORY_VOID:
    x86_help(x, (uintptr_t)word_memory_step, i);
    x86_memory_again(x);
    x86_forget_all(x);
    if (op == WORD_MEMORY) {
      x86_copy(x, 0, RAX, RAX);
      x->locked[x86_host_index(RAX)] = 1;
      x86_set(x, s->a, RAX);
    }
    break;
  case WORD_ANY:
    x86_help(x, (uintptr_t)word_step_any, i);
    x86_memory_again(x);
    x86_forget_all(x);
    break;
  case WORD_RETURN:
    x86_copy(x, 1, RAX, x86_use(x, s->a));
    x86_leave(x);
    return 1;
  case WORD_RETURNK:
    x86_number(x, RAX, s->k);
    x86_leave(x);
    return 1;
  case WORD_RETURN_DYN:
    x86_rm(x, 0, 1, 0x8d, RAX, RBX, X86_NONE, 1, x86_tagged(x, s->a));
    x86_leave(x);
    return 1;
  default:
    return 0;
  }
  if (op == WORD_MOVE2_JUMP) {
    x86_jump(x, i + s->k);
  } else if (word_goes((int32_t)op)) {
    x86_jump(x, target);
  }
  return 1;
}

/* The code of a runtime: a stub that enters it, then the functions. */
typedef struct {
  const uint8_t *code;
  uint32_t function, size, fix_count, *fixes;
} X86Fresh;

typedef struct {
  uint8_t *base;
  size_t used;
  uint32_t functions;
  /* What this run wrote, for a host that keeps code. */
  X86Fresh *fresh;
  uint32_t fresh_count, fresh_capacity;
} X86Room;

static void x86_release(void *code) {
  X86Room *room = code;
  if (room->base) {
    munmap(room->base, X86_ROOM);
  }
  for (uint32_t i = 0; i < room->fresh_count; i++) {
    free(room->fresh[i].fixes);
  }
  free(room->fresh);
  free(room);
}

/* Moves code into the room and makes it executable. No page is ever writable and
   executable at once. Returns NULL when the host has no room or refuses. The FIXES of
   kept code get the addresses of this run. */
static uint8_t *x86_publish(X86Room *room, const uint8_t *bytes, size_t count,
                            const uint32_t *fixes, uint32_t fix_count,
                            const ZxWords *plan) {
  /* Different functions begin at different places of a page, so that their code does
     not compete for the same lines of the caches. */
  size_t skip = room->functions++ * 320 % 2048;
  size_t need = (skip + count + X86_PAGE - 1) & ~(size_t)(X86_PAGE - 1);
  if (need > X86_ROOM - room->used) {
    return NULL;
  }
  uint8_t *pages = room->base + room->used;
  memcpy(pages + skip, bytes, count);
  x86_fix(pages + skip, fixes, fix_count, (uintptr_t)word_enter, (uintptr_t)plan);
  if (mprotect(pages, need, PROT_READ | PROT_EXEC)) {
    return NULL;
  }
  room->used += need;
  return pages + skip;
}

typedef uint64_t X86Enter(ZxRuntime *r, uint64_t *regs, const void *code,
                          const void *limit);

/* The room for code of this runtime, or NULL when it runs the steps themselves. */
static X86Room *x86_room(ZxRuntime *r) {
  if (!r->steps->code) {
    X86Room *room = calloc(1, sizeof *room);
    X86 x = {.capacity = 256, .bytes = malloc(256)};
    if (!room || !x.bytes) {
      zx_error("out of memory");
    }
    r->steps->code = room;
    r->steps->release = x86_release;
    void *base = sysconf(_SC_PAGESIZE) == X86_PAGE
                     ? mmap(NULL, X86_ROOM, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0)
                     : MAP_FAILED;
    if (base != MAP_FAILED) {
      static const uint8_t kept[] = {RBX, RBP, R12, R13, R14, R15};
      room->base = base;
      for (int i = 0; i < 6; i++) {
        x86_opcode(&x, 0, 0, 0x50u | (kept[i] & 7), 0, 0, kept[i]);
      }
      x86_with(&x, 1, 5, RSP, 8);
      x86_copy(&x, 1, R15, RDI);
      x86_copy(&x, 1, RBX, RSI);
      x86_copy(&x, 1, R14, RCX);
      x86_load(&x, 1, R12, R15, offsetof(ZxRuntime, steps));
      x86_memory_again(&x);
      /* Call the end of this stub, which goes on to the code as if at its first step.
       */
      x86_byte(&x, 0xe8);
      size_t call = x.count;
      x86_word(&x, 0);
      x86_with(&x, 1, 0, RSP, 8);
      for (int i = 6; i-- > 0;) {
        x86_opcode(&x, 0, 0, 0x58u | (kept[i] & 7), 0, 0, kept[i]);
      }
      x86_byte(&x, 0xc3);
      x.bytes[call] = (uint8_t)(x.count - call - 4);
      x86_with(&x, 1, 5, RSP, 8);
      x86_rr(&x, 0, 0, 0xff, 4, RDX);
      if (!x86_publish(room, x.bytes, x.count, NULL, 0, NULL)) {
        munmap(base, X86_ROOM);
        room->base = NULL;
      }
    }
    free(x.bytes);
  }
  X86Room *room = r->steps->code;
  return room->base ? room : NULL;
}

/* Writes the code of PLAN. Returns zero when it has none. */
static int x86_compile(ZxRuntime *r, X86Room *room, ZxWords *plan) {
  uint32_t count = plan->count;
  X86 x = {.p = &r->program,
           .plan = plan,
           .capacity = count * 32u + 256,
           .jump_capacity = count + 64};
  x.bytes = malloc(x.capacity);
  /* The rare code of step I has the number COUNT + I. */
  x.place = calloc(2 * (size_t)count + 1, sizeof *x.place);
  x.label = calloc(2 * (size_t)count + 1, 1);
  x.jumps = malloc(x.jump_capacity * sizeof *x.jumps);
  if (!x.bytes || !x.place || !x.label || !x.jumps) {
    zx_error("out of memory");
  }
  for (uint32_t i = 0; i < count; i++) {
    const ZxWordStep *s = &plan->steps[i];
    if (word_goes(s->go)) {
      x.label[i + (uint32_t)s->t] = 1;
    } else if (s->go == WORD_MOVE2_JUMP) {
      x.label[i + s->k] = 1;
    }
    i += (uint32_t)word_extra(s);
  }
  for (uint32_t i = 0; i < plan->loop_count; i++) {
    x.label[plan->loops[i].step] = 1;
  }
  uint32_t *uses = malloc(2 * (size_t)plan->registers * sizeof *uses + 1);
  if (!uses) {
    zx_error("out of memory");
  }
  x86_end_loop(&x);
  x86_with(&x, 1, 5, RSP, 8);
  if (plan->boxed) {
    x86_clear_values(&x, RBX, x86_tagged(&x, 0), plan->boxed);
    const ZxFunction *f = &x.p->functions[plan->function];
    for (uint32_t j = 0; j < f->arity; j++) {
      if (word_type_of_parameter(f, j) >= WORD_DYNAMIC) {
        x86_load(&x, 1, RAX, RBX, x86_slot(j));
        x86_copy_value(&x, RBX, x86_tagged(&x, j), RAX, 0);
      }
    }
  }
  int complete = 1;
  for (uint32_t i = 0; complete && i < count; i++) {
    if (x.label[i]) {
      x86_forget_all(&x);
    }
    x.place[i] = (uint32_t)x.count;
    uint32_t end = x.label[i] && x.loop == WORD_NONE ? x86_loop_end(&x, i) : 0;
    if (end) {
      x86_begin_loop(&x, i, end, uses);
    }
    int steps = x86_step(&x, i);
    x86_unlock(&x);
    complete = steps > 0;
    i += steps == 2 ? 1 : (uint32_t)word_extra(&plan->steps[i]);
    if (x.loop != WORD_NONE && i >= x.loop_end) {
      x86_end_loop(&x);
    }
  }
  for (uint32_t j = 0; complete && j < x.jump_count; j++) {
    uint32_t step = x.jumps[j].step;
    if (step >= count && !x.place[step]) {
      x.place[step] = (uint32_t)x.count;
      x86_forget_all(&x);
      x86_rare_code(&x, step - count);
    }
  }
  for (uint32_t j = 0; complete && j < x.jump_count; j++) {
    uint32_t at = x.jumps[j].at, distance = x.place[x.jumps[j].step] - (at + 4);
    memcpy(x.bytes + at, &distance, sizeof distance);
  }
  uint8_t *code = complete ? x86_publish(room, x.bytes, x.count, NULL, 0, NULL) : NULL;
  if (code) {
    plan->entry = code;
    plan->start = code + x.place[0];
    for (uint32_t i = 0; i < plan->loop_count; i++) {
      plan->loops[i].code = code + x.place[plan->loops[i].step];
    }
  }
  if (code && r->steps->keeps) {
    if (room->fresh_count == room->fresh_capacity) {
      room->fresh_capacity = room->fresh_capacity ? 2 * room->fresh_capacity : 256;
      room->fresh = realloc(room->fresh, room->fresh_capacity * sizeof *room->fresh);
      if (!room->fresh) {
        zx_error("out of memory");
      }
    }
    room->fresh[room->fresh_count++] =
        (X86Fresh){code, plan->function, (uint32_t)x.count, x.fix_count, x.fixes};
    x.fixes = NULL;
  }
  free(x.fixes);
  free(uses);
  free(x.bytes);
  free(x.place);
  free(x.label);
  free(x.jumps);
  return code != NULL;
}

/* Runs the code of the frame at REGS from CODE until the frame returns. */
static ZxValue x86_run(ZxRuntime *r, X86Room *room, uint64_t *regs, const void *code) {
  const ZxWords *plan = word_frame(regs)->plan;
  X86Enter *enter;
  uint8_t *stub = room->base;
  memcpy(&enter, &stub, sizeof enter);
  uint64_t raw = enter(r, regs, code, r->stack->values + r->stack->capacity);
  r->depth++; /* The code leaves a frame as a call. Whoever placed this one counts it.
               */
  return plan->result < WORD_DYNAMIC ? word_tagged(plan->result, raw)
                                     : *(const ZxValue *)(uintptr_t)raw;
}
