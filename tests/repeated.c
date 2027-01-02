/* Functions and loops that keep running switch to a second form of their
   code. Results, collection, errors and unwinding must not change with it. */
#include "zx/heap.h"
#include "zx/ops01.h"
#include "zx/memory.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define WORDS(...)                                                                     \
  (uint32_t[]) {                                                                       \
    __VA_ARGS__                                                                        \
  }
#define I(op, ...)                                                                     \
  {op, sizeof WORDS(__VA_ARGS__) / sizeof(uint32_t), WORDS(__VA_ARGS__)}

/* High words of small Numbers. The low word is zero. */
enum { ONE = 0x3ff00000, TWO = 0x40000000, NINE = 0x40220000 };

enum { LESS = 2 };

enum {
  FIB,
  LOOP,
  FAIL,
  FINAL_THROW,
  OUTER,
  KEEP,
  REASSIGN,
  ENDLESS,
  OFFSET,
  WRAPPED_LOAD,
  SIGNED_INDEX,
  WORD_TEST,
  BOUND_TEST,
  WIDE,
  LIVE_ADDRESS,
  STORE_OFFSET,
  STORE_FIELDS,
  INDEXED,
  INDEX_WORD,
  INDEX_ADDRESS,
  MOVES,
  TESTS,
  PREDICATES,
  ADD_BOUNDS,
  CHOOSE,
  FILL,
  COPY_BYTES,
  SHADOW,
  FIXED_FRAME,
  FRAME_TARGET,
  GATHER,
  ORDERED,
  SCATTERED,
  FORWARD,
  TRANSFER,
  ADD_TARGET,
  MOVE_TARGET,
  CONSTANT_CALL,
  CONSTANT_FRAME,
  WORD_RECURSION,
  SUM_BYTES,
  SUM_WORDS,
  LINEAR_BITS,
  BINARY_ALIAS,
  FUNCTIONS
};

/* Sum 1..n with a typed self call. Reusing a result from a shallower
   invocation must never let the next call exceed its depth budget. */
static ZxInstruction word_recursion[] = {
    I(ZX_OP_I32_ARGUMENT, 0, 0),
    I(ZX_OP_NUMBER, 1, 0, ONE),
    I(ZX_OP_I32, 2, ZX01_COMPARE, LESS, 0, 1),
    I(ZX_OP_BRANCH, 2, 5),
    I(ZX_OP_RETURN, 0),
    I(ZX_OP_NUMBER, 1, 0, ONE),
    I(ZX_OP_I32, 3, ZX01_SUB, 0, 0, 1),
    I(ZX_OP_DIRECT, 4, WORD_RECURSION, 3),
    I(ZX_OP_I32, 5, ZX01_ADD, 0, 4, 0),
    I(ZX_OP_RETURN, 5),
};

/* Sum an unaligned range with a low-bit mask and a variable first index. */
static ZxInstruction sum_words[] = {
    I(ZX_OP_I32_ARGUMENT, 0, 0),
    I(ZX_OP_I32_ARGUMENT, 1, 1),
    I(ZX_OP_NUMBER, 2, 0, NINE),
    I(ZX_OP_NUMBER, 3, 0, 0x40310000), /* 17 */
    I(ZX_OP_I32, 4, ZX01_COMPARE, 6, 1, 3),
    I(ZX_OP_BRANCH, 4, 16),
    I(ZX_OP_NUMBER, 3, 0, 0x40100000), /* 4 */
    I(ZX_OP_I32, 4, ZX01_MUL, 0, 1, 3),
    I(ZX_OP_I32, 5, ZX01_ADD, 0, 0, 4),
    I(ZX_OP_TYPED_LOAD, 6, ZX_LOAD_I32, 5),
    I(ZX_OP_I32, 2, ZX01_ADD, 0, 2, 6),
    I(ZX_OP_NUMBER, 3, 0, 0x402e0000), /* 15 */
    I(ZX_OP_I32, 2, ZX01_BAND, 0, 2, 3),
    I(ZX_OP_NUMBER, 3, 0, ONE),
    I(ZX_OP_I32, 1, ZX01_ADD, 0, 1, 3),
    I(ZX_OP_JUMP, 3),
    I(ZX_OP_RETURN, 2),
};

/* Return the last address and byte too, including when only one trip remains. */
static ZxInstruction sum_bytes[] = {
    I(ZX_OP_I32_ARGUMENT, 0, 0),
    I(ZX_OP_I32_ARGUMENT, 1, 1),
    I(ZX_OP_NUMBER, 2, 0, 0),
    I(ZX_OP_NUMBER, 3, 0, NINE),
    I(ZX_OP_I32, 4, ZX01_COMPARE, 6, 1, 3),
    I(ZX_OP_BRANCH, 4, 12),
    I(ZX_OP_I32, 5, ZX01_ADD, 0, 0, 1),
    I(ZX_OP_TYPED_LOAD, 6, ZX_LOAD_U8, 5),
    I(ZX_OP_I32, 2, ZX01_ADD, 0, 2, 6),
    I(ZX_OP_NUMBER, 3, 0, ONE),
    I(ZX_OP_I32, 1, ZX01_ADD, 0, 1, 3),
    I(ZX_OP_JUMP, 3),
    I(ZX_OP_ARRAY, 0, 1, 2, 5, 6),
    I(ZX_OP_RETURN, 0),
};

/* A full-width linear transform with an unmasked running sum. */
static ZxInstruction linear_bits[] = {
    I(ZX_OP_I32_ARGUMENT, 0, 0),
    I(ZX_OP_NUMBER, 1, 0, 0),
    I(ZX_OP_NUMBER, 2, 0, 0),
    I(ZX_OP_NUMBER, 3, 0, 0x40c00000),
    I(ZX_OP_I32, 4, ZX01_COMPARE, 6, 1, 3),
    I(ZX_OP_BRANCH, 4, 14),
    I(ZX_OP_NUMBER, 3, 0, NINE),
    I(ZX_OP_I32, 4, ZX01_SHL, 0, 0, 3),
    I(ZX_OP_I32, 0, ZX01_XOR, 0, 4, 0),
    I(ZX_OP_I32, 2, ZX01_ADD, 0, 2, 0),
    I(ZX_OP_NUMBER, 3, 0, ONE),
    I(ZX_OP_I32, 1, ZX01_ADD, 0, 1, 3),
    I(ZX_OP_MOVE, 5, 2),
    I(ZX_OP_JUMP, 3),
    I(ZX_OP_ARRAY, 6, 0, 1, 2, 5),
    I(ZX_OP_RETURN, 6),
};

static ZxInstruction fib[] = {
    I(ZX_OP_LINE, 10),
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_NUMBER, 1, 0, TWO),
    I(ZX_OP_I32, 2, ZX01_COMPARE, LESS, 0, 1),
    I(ZX_OP_BRANCH, 2, 6),
    I(ZX_OP_RETURN, 0),
    I(ZX_OP_NUMBER, 1, 0, ONE),
    I(ZX_OP_I32, 3, ZX01_SUB, 0, 0, 1),
    I(ZX_OP_DIRECT, 4, FIB, 3),
    I(ZX_OP_NUMBER, 1, 0, TWO),
    I(ZX_OP_I32, 3, ZX01_SUB, 0, 0, 1),
    I(ZX_OP_DIRECT, 5, FIB, 3),
    I(ZX_OP_I32, 6, ZX01_ADD, 0, 4, 5),
    I(ZX_OP_RETURN, 6),
};
/* for (i = 0; i < n; i++) sum = (sum - 2 + i) * 9; */
static ZxInstruction loop[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_NUMBER, 1, 0, 0),
    I(ZX_OP_NUMBER, 2, 0, 0),
    I(ZX_OP_LINE, 20),
    I(ZX_OP_I32, 3, ZX01_COMPARE, LESS, 1, 0),
    I(ZX_OP_BRANCH, 3, 15),
    I(ZX_OP_NUMBER, 4, 0, TWO),
    I(ZX_OP_I32, 5, ZX01_SUB, 0, 2, 4),
    I(ZX_OP_I32, 5, ZX01_ADD, 0, 5, 1),
    I(ZX_OP_NUMBER, 4, 0, NINE),
    I(ZX_OP_I32, 2, ZX01_MUL, 0, 5, 4),
    I(ZX_OP_NUMBER, 4, 0, ONE),
    I(ZX_OP_I32, 6, ZX01_ADD, 0, 1, 4),
    I(ZX_OP_MOVE, 1, 6),
    I(ZX_OP_JUMP, 3),
    I(ZX_OP_RETURN, 2),
};
/* Throws its argument unless it is a Number. */
static ZxInstruction fail[] = {
    I(ZX_OP_ARGUMENT, 0, 0), I(ZX_OP_NUMBER, 1, 0, 0), I(ZX_OP_ARITH, 2, 6, 1, 0),
    I(ZX_OP_BRANCH, 2, 5),   I(ZX_OP_RETURN, 0),       I(ZX_OP_LINE, 31),
    I(ZX_OP_THROW, 0),       I(ZX_OP_RETURN, 0),
};
/* Calls the closure in its first argument with the second. */
static ZxInstruction outer[] = {
    I(ZX_OP_ARGUMENT, 0, 0), I(ZX_OP_ARGUMENT, 1, 1), I(ZX_OP_LINE, 40),
    I(ZX_OP_CALL, 2, 0, 1),  I(ZX_OP_RETURN, 2),
};
/* keep(n): n ? [n, keep(n - 1)] : n */
static ZxInstruction keep[] = {
    I(ZX_OP_ARGUMENT, 0, 0),     I(ZX_OP_BRANCH, 0, 7),
    I(ZX_OP_NUMBER, 1, 0, ONE),  I(ZX_OP_I32, 1, ZX01_SUB, 0, 0, 1),
    I(ZX_OP_DIRECT, 2, KEEP, 1), I(ZX_OP_ARRAY, 3, 0, 2),
    I(ZX_OP_RETURN, 3),          I(ZX_OP_RETURN, 0),
};
/* A parameter slot changes, while ARGUMENT still reads what was passed. */
static ZxInstruction reassign[] = {
    I(ZX_OP_NUMBER, 0, 0, NINE), I(ZX_OP_LOCAL_SET, 0, 0), I(ZX_OP_ARGUMENT, 1, 0),
    I(ZX_OP_LOCAL_GET, 2, 0),    I(ZX_OP_ARRAY, 3, 1, 2),  I(ZX_OP_RETURN, 3),
};
static ZxInstruction endless[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_DIRECT, 1, ENDLESS, 0),
    I(ZX_OP_RETURN, 1),
};

/* Test a changing global, an aliased address and a jump directly to a load. */
static ZxInstruction offset[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_GLOBAL_GET, 1, 0, 0),
    I(ZX_OP_BRANCH, 1, 7),
    I(ZX_OP_NUMBER, 2, 0, TWO),
    I(ZX_OP_I32, 0, ZX01_ADD, 0, 0, 2),
    I(ZX_OP_TYPED_LOAD, 3, ZX_LOAD_I32, 0),
    I(ZX_OP_RETURN, 3),
    I(ZX_OP_GLOBAL_GET, 4, 0, 1),
    I(ZX_OP_BRANCH, 4, 11),
    I(ZX_OP_NUMBER, 2, 0, TWO),
    I(ZX_OP_I32, 0, ZX01_ADD, 0, 0, 2),
    I(ZX_OP_TYPED_LOAD, 0, ZX_LOAD_POINTER, 0),
    I(ZX_OP_RETURN, 0),
};

/* Dead word and predicate slots. The second test overwrites its input. */
static ZxInstruction word_test[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_LINE, 84),
    I(ZX_OP_TYPED_LOAD, 1, ZX_LOAD_I32, 0),
    I(ZX_OP_NUMBER, 2, 0xffe00000u, 0x41efffff),
    I(ZX_OP_I32, 3, ZX01_COMPARE, 0, 1, 2),
    I(ZX_OP_LINE, 85),
    I(ZX_OP_BRANCH, 3, 9),
    I(ZX_OP_NUMBER, 4, 0, NINE),
    I(ZX_OP_RETURN, 4),
    I(ZX_OP_TYPED_LOAD, 1, ZX_LOAD_I32, 0),
    I(ZX_OP_NUMBER, 2, 0, ONE),
    I(ZX_OP_I32, 1, ZX01_COMPARE, 1, 1, 2),
    I(ZX_OP_BRANCH, 1, 15),
    I(ZX_OP_NUMBER, 4, 0, TWO),
    I(ZX_OP_RETURN, 4),
    I(ZX_OP_RETURN, 2),
};

/* The first bound dies at the comparison. The true edge compares a word
   to itself. The false edge needs the second bound after the comparison. */
static ZxInstruction bound_test[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_LINE, 86),
    I(ZX_OP_TYPED_LOAD, 1, ZX_LOAD_I32, 0),
    I(ZX_OP_I32, 1, ZX01_COMPARE, 6, 0, 1),
    I(ZX_OP_LINE, 87),
    I(ZX_OP_BRANCH, 1, 12),
    I(ZX_OP_TYPED_LOAD, 2, ZX_LOAD_I32, 0),
    I(ZX_OP_I32, 3, ZX01_COMPARE, 6, 2, 2),
    I(ZX_OP_BRANCH, 3, 10),
    I(ZX_OP_RETURN, 2),
    I(ZX_OP_NUMBER, 4, 0, NINE),
    I(ZX_OP_RETURN, 4),
    I(ZX_OP_TYPED_LOAD, 2, ZX_LOAD_I32, 0),
    I(ZX_OP_I32, 3, ZX01_COMPARE, 6, 0, 2),
    I(ZX_OP_BRANCH, 3, 16),
    I(ZX_OP_RETURN, 0),
    I(ZX_OP_RETURN, 2),
};

/* Keep the multiplier live, overwrite the shift count, then divide. The
   zero divisor on the other edge must trap at the operation's own line. */
static ZxInstruction wide[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_TYPED_CONVERT, 1, 2, ZX01_I32, ZX01_I64, 0),
    I(ZX_OP_TYPED_CONST, 2, ZX01_I64, 3, 0x80000001u),
    I(ZX_OP_TYPED, 1, ZX01_I64, ZX01_MUL, 1, 2),
    I(ZX_OP_TYPED, 1, ZX01_I64, ZX01_XOR, 1, 2),
    I(ZX_OP_TYPED_CONST, 3, ZX01_I64, 96, 0),
    I(ZX_OP_TYPED, 3, ZX01_I64, ZX01_LSHR, 1, 3),
    I(ZX_OP_BRANCH, 0, 12),
    I(ZX_OP_TYPED_CONST, 4, ZX01_I64, 3, 0),
    I(ZX_OP_TYPED, 3, ZX01_I64, ZX01_UDIV, 3, 4),
    I(ZX_OP_TYPED_CONVERT, 5, 0, ZX01_I64, ZX01_I32, 3),
    I(ZX_OP_RETURN, 5),
    I(ZX_OP_LINE, 88),
    I(ZX_OP_TYPED_CONST, 4, ZX01_I64, 0, 0),
    I(ZX_OP_LINE, 89),
    I(ZX_OP_TYPED, 3, ZX01_I64, ZX01_UDIV, 3, 4),
    I(ZX_OP_RETURN, 3),
};

static ZxInstruction wrapped_load[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_NUMBER, 1, 0xffe00000u, 0x41efffff), /* UINT32_MAX */
    I(ZX_OP_I32, 2, ZX01_ADD, 0, 0, 1),
    I(ZX_OP_LINE, 83),
    I(ZX_OP_TYPED_LOAD, 3, ZX_LOAD_POINTER, 2),
    I(ZX_OP_RETURN, 3),
};

/* The second read consumes the pointer and overwrites the original base.
   Keep both results live and report the line of whichever read failed. */
static ZxInstruction chained_load[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_LINE, 88),
    I(ZX_OP_TYPED_LOAD, 1, ZX_LOAD_POINTER, 0),
    I(ZX_OP_LINE, 89),
    I(ZX_OP_TYPED_LOAD, 0, ZX_LOAD_I32, 1),
    I(ZX_OP_I32, 2, ZX01_ADD, 0, 0, 1),
    I(ZX_OP_RETURN, 2),
};

static ZxInstruction signed_index[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_I32, 0, ZX01_ADD, 0, 0, 1),
    I(ZX_OP_TYPED_LOAD, 0, ZX_LOAD_S8, 0),
    I(ZX_OP_RETURN, 0),
};

/* Both address inputs are variable. The load must retain its own line
   when its dead result feeds an immediate branch. */
static ZxInstruction byte_test[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_I32, 0, ZX01_ADD, 0, 0, 1),
    I(ZX_OP_LINE, 94),
    I(ZX_OP_TYPED_LOAD, 2, ZX_LOAD_S8, 0),
    I(ZX_OP_NUMBER, 3, 0, NINE),
    I(ZX_OP_I32, 3, ZX01_COMPARE, 0, 2, 3),
    I(ZX_OP_LINE, 95),
    I(ZX_OP_BRANCH, 3, 11),
    I(ZX_OP_NUMBER, 4, 0, ONE),
    I(ZX_OP_RETURN, 4),
    I(ZX_OP_NUMBER, 4, 0, TWO),
    I(ZX_OP_RETURN, 4),
};

/* One successor still needs the computed address. */
static ZxInstruction live_address[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_NUMBER, 2, 0, TWO),
    I(ZX_OP_I32, 3, ZX01_ADD, 0, 0, 2),
    I(ZX_OP_TYPED_LOAD, 4, ZX_LOAD_I32, 3),
    I(ZX_OP_BRANCH, 1, 7),
    I(ZX_OP_RETURN, 3),
    I(ZX_OP_RETURN, 4),
};

/* Store the computed address itself, then store the offset constant. */
static ZxInstruction store_offset[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_NUMBER, 1, 0, ONE),
    I(ZX_OP_I32, 2, ZX01_ADD, 0, 0, 1),
    I(ZX_OP_TYPED_STORE, ZX_STORE_POINTER, 2, 2),
    I(ZX_OP_NUMBER, 1, 0, NINE),
    I(ZX_OP_I32, 0, ZX01_ADD, 0, 0, 1),
    I(ZX_OP_TYPED_STORE, ZX_STORE_I32, 0, 1),
    I(ZX_OP_RETURN, 0),
};

/* Each address overwrites its literal and dies at an unaligned store. */
static ZxInstruction store_fields[] = {
    I(ZX_OP_ARGUMENT, 0, 0),     I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_NUMBER, 2, 0, ONE),  I(ZX_OP_I32, 2, ZX01_ADD, 0, 0, 2),
    I(ZX_OP_LINE, 96),           I(ZX_OP_TYPED_STORE, ZX_STORE_POINTER, 2, 1),
    I(ZX_OP_NUMBER, 2, 0, NINE), I(ZX_OP_I32, 2, ZX01_ADD, 0, 0, 2),
    I(ZX_OP_LINE, 97),           I(ZX_OP_TYPED_STORE, ZX_STORE_I32, 2, 0),
    I(ZX_OP_RETURN, 1),
};

/* Keep the product and the address live across a load into the index slot. */
static ZxInstruction indexed[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_NUMBER, 2, 0, TWO),
    I(ZX_OP_I32, 3, ZX01_MUL, 0, 1, 2),
    I(ZX_OP_I32, 4, ZX01_ADD, 0, 0, 3),
    I(ZX_OP_TYPED_LOAD, 1, ZX_LOAD_I32, 4),
    I(ZX_OP_ARRAY, 5, 3, 4, 1),
    I(ZX_OP_RETURN, 5),
};

/* Both intermediate values die, including when the load overwrites the
   original index. The reversed addition below must keep the final address. */
static ZxInstruction index_word[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_NUMBER, 2, 0, TWO),
    I(ZX_OP_I32, 3, ZX01_MUL, 0, 1, 2),
    I(ZX_OP_I32, 4, ZX01_ADD, 0, 0, 3),
    I(ZX_OP_LINE, 92),
    I(ZX_OP_TYPED_LOAD, 1, ZX_LOAD_I32, 4),
    I(ZX_OP_RETURN, 1),
};
static ZxInstruction index_address[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_NUMBER, 2, 0, TWO),
    I(ZX_OP_I32, 3, ZX01_MUL, 0, 1, 2),
    I(ZX_OP_I32, 4, ZX01_ADD, 0, 3, 0),
    I(ZX_OP_TYPED_LOAD, 1, ZX_LOAD_I32, 4),
    I(ZX_OP_I32, 0, ZX01_XOR, 0, 4, 1),
    I(ZX_OP_RETURN, 0),
};

/* Copies depend on their predecessors within and across triples. */
static ZxInstruction moves[] = {
    I(ZX_OP_ARGUMENT, 0, 0), I(ZX_OP_MOVE, 1, 0), I(ZX_OP_MOVE, 2, 1),
    I(ZX_OP_MOVE, 3, 2),     I(ZX_OP_MOVE, 4, 3), I(ZX_OP_MOVE, 5, 4),
    I(ZX_OP_MOVE, 6, 5),     I(ZX_OP_MOVE, 0, 6), I(ZX_OP_MOVE, 1, 0),
    I(ZX_OP_RETURN, 1),
};

/* Preserve both original arguments across overwriting and clearing their
   sources. The fill has no result reader, but all three inputs matter. */
static ZxInstruction fill[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_MOVE, 2, 0),
    I(ZX_OP_MOVE, 3, 1),
    I(ZX_OP_NUMBER, 0, 0, TWO),
    I(ZX_OP_CLEAR, 1, 1),
    I(ZX_OP_TYPED_MEMORY, 4, ZX_MEMORY_FILL, 2, 3, 0),
    I(ZX_OP_TYPED_LOAD, 5, ZX_LOAD_U16, 2),
    I(ZX_OP_RETURN, 5),
};

/* The void result reuses the destination address. */
static ZxInstruction copy_bytes[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_NUMBER, 2, 0, NINE),
    I(ZX_OP_LINE, 93),
    I(ZX_OP_TYPED_MEMORY, 0, ZX_MEMORY_COPY, 0, 1, 2),
    I(ZX_OP_RETURN, 0),
};

/* Reuse the size register for each result, including the void release. */
static ZxInstruction shadow[] = {
    I(ZX_OP_ARGUMENT, 0, 0), I(ZX_OP_TYPED_MEMORY, 0, ZX_MEMORY_ENTER, 0, 0, 0),
    I(ZX_OP_ARGUMENT, 1, 0), I(ZX_OP_TYPED_MEMORY, 1, ZX_MEMORY_LEAVE, 1, 1, 1),
    I(ZX_OP_ARRAY, 2, 0, 1), I(ZX_OP_RETURN, 2),
};

/* Keep the size live across a fixed allocation. A branch to the allocation
   itself must use its incoming size instead of the preceding literal. */
static ZxInstruction fixed_frame[] = {
    I(ZX_OP_NUMBER, 0, 0, NINE),
    I(ZX_OP_TYPED_MEMORY, 1, ZX_MEMORY_ENTER, 0, 0, 0),
    I(ZX_OP_TYPED_MEMORY, 2, ZX_MEMORY_LEAVE, 0, 0, 0),
    I(ZX_OP_ARRAY, 3, 0, 1),
    I(ZX_OP_RETURN, 3),
};
static ZxInstruction frame_target[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_BRANCH, 1, 4),
    I(ZX_OP_NUMBER, 0, 0, NINE),
    I(ZX_OP_TYPED_MEMORY, 2, ZX_MEMORY_ENTER, 0, 0, 0),
    I(ZX_OP_TYPED_MEMORY, 3, ZX_MEMORY_LEAVE, 0, 0, 0),
    I(ZX_OP_RETURN, 2),
};

/* Both calls read the same source twice. The first callee overwrites an
   argument register, then projects the original argument again. The second
   uses nonconsecutive destinations and reads an untouched register. */
static ZxInstruction gather[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_DIRECT, 2, ORDERED, 1, 0, 1),
    I(ZX_OP_DIRECT, 3, SCATTERED, 1, 2, 1),
    I(ZX_OP_RETURN, 3),
};
static ZxInstruction ordered[] = {
    I(ZX_OP_ARGUMENT, 0, 0), I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_ARGUMENT, 2, 2), I(ZX_OP_I32, 0, ZX01_ADD, 0, 0, 1),
    I(ZX_OP_ARGUMENT, 3, 0), I(ZX_OP_ARRAY, 4, 0, 1, 2, 3),
    I(ZX_OP_RETURN, 4),
};
static ZxInstruction scattered[] = {
    I(ZX_OP_ARGUMENT, 4, 0),       I(ZX_OP_ARGUMENT, 0, 1), I(ZX_OP_ARGUMENT, 5, 2),
    I(ZX_OP_ARRAY, 6, 4, 0, 5, 2), I(ZX_OP_RETURN, 6),
};

/* The five slots after the arguments include a hole and a repeated write.
   The following argument overwrite must leave the saved original intact. */
static ZxInstruction constant_call[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_DIRECT, 2, CONSTANT_FRAME, 1, 0),
    I(ZX_OP_RETURN, 2),
};
static ZxInstruction constant_frame[] = {
    I(ZX_OP_ARGUMENT, 0, 0),     I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_NUMBER, 6, 0, ONE),  I(ZX_OP_NUMBER, 2, 0, 0x80000000),
    I(ZX_OP_NUMBER, 6, 0, NINE), I(ZX_OP_NUMBER, 0, 0, TWO),
    I(ZX_OP_ARGUMENT, 4, 0),     I(ZX_OP_ARRAY, 5, 0, 1, 2, 3, 4, 6),
    I(ZX_OP_RETURN, 5),
};

/* Both moves read slots the range then releases. A branch directly to
   the final clear must skip the preceding move. */
static ZxInstruction transfer[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_MOVE, 2, 0),
    I(ZX_OP_MOVE, 3, 1),
    I(ZX_OP_CLEAR, 0, 2),
    I(ZX_OP_MOVE, 4, 2),
    I(ZX_OP_CLEAR, 2, 1),
    I(ZX_OP_BRANCH, 3, 9),
    I(ZX_OP_MOVE, 5, 4),
    I(ZX_OP_CLEAR, 4, 1),
    I(ZX_OP_ARRAY, 6, 0, 1, 2, 3, 4, 5),
    I(ZX_OP_RETURN, 6),
};

/* Both jumps have an entry that skips the addition. Check the loop counter,
   the wrapped sum and the separate literal register after either path. */
static ZxInstruction add_target[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_NUMBER, 2, 0, TWO),
    I(ZX_OP_NUMBER, 3, 0, NINE),
    I(ZX_OP_BRANCH, 2, 11),
    I(ZX_OP_NUMBER, 4, 0, ONE),
    I(ZX_OP_I32, 2, ZX01_SUB, 0, 2, 4),
    I(ZX_OP_BRANCH, 1, 10),
    I(ZX_OP_NUMBER, 4, 0, ONE),
    I(ZX_OP_I32, 0, ZX01_ADD, 0, 0, 4),
    I(ZX_OP_JUMP, 4),
    I(ZX_OP_BRANCH, 1, 14),
    I(ZX_OP_NUMBER, 3, 0, TWO),
    I(ZX_OP_I32, 0, ZX01_ADD, 0, 0, 3),
    I(ZX_OP_JUMP, 16),
    I(ZX_OP_NUMBER, 0, 0, NINE),
    I(ZX_OP_ARRAY, 5, 0, 2, 3),
    I(ZX_OP_RETURN, 5),
};

/* The first jump is also a branch target. The later pairs must preserve
   their register dependencies and skip the intervening writes. */
static ZxInstruction move_target[] = {
    I(ZX_OP_ARGUMENT, 0, 0),     I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_NUMBER, 2, 0, TWO),  I(ZX_OP_BRANCH, 1, 5),
    I(ZX_OP_MOVE, 2, 0),         I(ZX_OP_JUMP, 7),
    I(ZX_OP_NUMBER, 2, 0, NINE), I(ZX_OP_MOVE, 3, 2),
    I(ZX_OP_MOVE, 4, 3),         I(ZX_OP_JUMP, 11),
    I(ZX_OP_NUMBER, 4, 0, NINE), I(ZX_OP_MOVE, 5, 4),
    I(ZX_OP_JUMP, 14),           I(ZX_OP_NUMBER, 5, 0, NINE),
    I(ZX_OP_RETURN, 5),
};

/* Both sides enter jump chains. The failing path must still record the
   source line attached to the last jump before the invalid call. */
static ZxInstruction forward[] = {
    I(ZX_OP_ARGUMENT, 0, 0), I(ZX_OP_ARGUMENT, 1, 1), I(ZX_OP_BRANCH, 0, 4),
    I(ZX_OP_JUMP, 5),        I(ZX_OP_JUMP, 6),        I(ZX_OP_JUMP, 9),
    I(ZX_OP_JUMP, 7),        I(ZX_OP_LINE, 71),       I(ZX_OP_JUMP, 10),
    I(ZX_OP_RETURN, 0),      I(ZX_OP_CALL, 2, 1, 0),  I(ZX_OP_RETURN, 2),
};

/* The second equality is a taken branch target. Its false path reads the
   boolean result and its true path reads the constant written by the test. */
static ZxInstruction tests[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_NUMBER, 1, 0, ONE),
    I(ZX_OP_I32, 2, ZX01_COMPARE, 0, 0, 1),
    I(ZX_OP_BRANCH, 2, 5),
    I(ZX_OP_RETURN, 2),
    I(ZX_OP_NUMBER, 1, 0, TWO),
    I(ZX_OP_I32, 2, ZX01_COMPARE, 0, 0, 1),
    I(ZX_OP_BRANCH, 2, 9),
    I(ZX_OP_RETURN, 1),
    I(ZX_OP_RETURN, 2),
};

/* The first comparison overwrites its own input. The second result dies on
   both edges, but its literal is returned on the false edge. */
static ZxInstruction predicates[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_I32, 0, ZX01_COMPARE, 6, 0, 1),
    I(ZX_OP_BRANCH, 0, 6),
    I(ZX_OP_NUMBER, 2, 0, ONE),
    I(ZX_OP_RETURN, 2),
    I(ZX_OP_NUMBER, 3, 0, TWO),
    I(ZX_OP_I32, 4, ZX01_COMPARE, 0, 1, 3),
    I(ZX_OP_BRANCH, 4, 11),
    I(ZX_OP_NUMBER, 2, 0, NINE),
    I(ZX_OP_RETURN, 2),
    I(ZX_OP_RETURN, 3),
};

/* Both bounds consume a fresh sum. The first literal is overwritten,
   while the second remains live on the false edge. */
static ZxInstruction add_bounds[] = {
    I(ZX_OP_ARGUMENT, 0, 0),
    I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_NUMBER, 2, 0, ONE),
    I(ZX_OP_I32, 2, ZX01_ADD, 0, 1, 2),
    I(ZX_OP_LINE, 91),
    I(ZX_OP_TYPED_LOAD, 3, ZX_LOAD_I32, 0),
    I(ZX_OP_I32, 4, ZX01_COMPARE, 6, 2, 3),
    I(ZX_OP_BRANCH, 4, 13),
    I(ZX_OP_NUMBER, 3, 0, TWO),
    I(ZX_OP_I32, 2, ZX01_ADD, 0, 2, 3),
    I(ZX_OP_I32, 4, ZX01_COMPARE, 6, 2, 0),
    I(ZX_OP_BRANCH, 4, 14),
    I(ZX_OP_RETURN, 2),
    I(ZX_OP_RETURN, 2),
    I(ZX_OP_RETURN, 3),
};

/* A select can overwrite the Boolean it just read. Branch on the selected
   value to cover numbers and heap values as well as Booleans. */
static ZxInstruction choose[] = {
    I(ZX_OP_ARGUMENT, 0, 0),     I(ZX_OP_ARGUMENT, 1, 1),
    I(ZX_OP_NUMBER, 2, 0, ONE),  I(ZX_OP_TYPED_SELECT, 0, 0, 1, 2),
    I(ZX_OP_BRANCH, 0, 6),       I(ZX_OP_RETURN, 2),
    I(ZX_OP_NUMBER, 3, 0, NINE), I(ZX_OP_RETURN, 3),
};

/* Neither argument has a fixed type. Write the sum over the right operand,
   then the comparison over the left. Both values must survive the array. */
static ZxInstruction binary_alias[] = {
    I(ZX_OP_ARGUMENT, 0, 0),    I(ZX_OP_ARGUMENT, 1, 1), I(ZX_OP_ARITH, 1, 0, 0, 1),
    I(ZX_OP_ARITH, 0, 6, 0, 1), I(ZX_OP_ARRAY, 2, 0, 1), I(ZX_OP_RETURN, 2),
};

static unsigned returned_throws;

static void return_from_throw(ZxRuntime *r, ZxValue value) {
  assert(r->frame->line == 31 && value.type == ZX_BOOLEAN && value.number == 1);
  returned_throws++;
}

static ZxValue call(ZxRuntime *r, uint32_t id, ZxValue a, ZxValue b, size_t n) {
  ZxValue args[] = {a, b};
  return zx_call_values(r, zx_direct_closure(r, id), args, n);
}

static int caught(ZxRuntime *r, uint32_t id, ZxValue a, ZxValue b, size_t n,
                  ZxValue *result) {
  ZxValue args[] = {a, b};
  unsigned depth = r->depth;
  size_t used = r->stack->used;
  int ok = zx_protected_call(r, zx_direct_closure(r, id), args, n, result);
  assert(!r->frame && r->depth == depth && r->stack->used == used);
  return !ok;
}

/* The message starts with the line of the instruction that failed. */
static void failed_at(ZxRuntime *r, ZxValue message, const char *place) {
  char *text = zx_to_utf8(r, message);
  assert(!strncmp(text, place, strlen(place)));
  free(text);
}

static double chain(ZxValue value) {
  double sum = 0;
  while (value.type == ZX_ARRAY) {
    assert(value.heap->length == 2);
    sum += value.heap->items[0].number;
    value = value.heap->items[1];
  }
  return sum;
}

static void check_clear(void) {
  ZxValue slots[67];
  for (size_t n = 0; n <= 65; n++) {
    memset(slots, 0xa5, sizeof slots);
    zx_clear_values(slots + 1, n);
    const unsigned char *bytes = (const unsigned char *)slots;
    for (size_t i = 0; i < sizeof slots; i++) {
      size_t slot = i / sizeof *slots;
      assert(bytes[i] == (slot > 0 && slot <= n ? 0 : 0xa5));
    }
  }
}

int main(void) {
  check_clear();
  unsigned char any[] = {255, 255, 255}, number[] = {ZX_NUMBER};
#define FUNCTION(body, count, types)                                                   \
  {.arity = count,                                                                     \
   .locals = count,                                                                    \
   .registers = 7,                                                                     \
   .length = sizeof body / sizeof *body,                                               \
   .code = body,                                                                       \
   .parameters = types}
  ZxFunction functions[FUNCTIONS] = {
      [WORD_RECURSION] = FUNCTION(word_recursion, 1, number),
      [SUM_BYTES] = FUNCTION(sum_bytes, 2, any),
      [SUM_WORDS] = FUNCTION(sum_words, 2, any),
      [LINEAR_BITS] = FUNCTION(linear_bits, 1, number),
      [BINARY_ALIAS] = FUNCTION(binary_alias, 2, any),
      [FIB] = FUNCTION(fib, 1, number),
      [LOOP] = FUNCTION(loop, 1, number),
      [FAIL] = FUNCTION(fail, 1, any),
      [FINAL_THROW] = FUNCTION(fail, 1, any),
      [OUTER] = FUNCTION(outer, 2, any),
      [KEEP] = FUNCTION(keep, 1, number),
      [REASSIGN] = FUNCTION(reassign, 1, any),
      [ENDLESS] = FUNCTION(endless, 1, number),
      [OFFSET] = FUNCTION(offset, 1, number),
      [WORD_TEST] = FUNCTION(word_test, 1, number),
      [BOUND_TEST] = FUNCTION(bound_test, 1, number),
      [WIDE] = FUNCTION(wide, 1, number),
      [WRAPPED_LOAD] = FUNCTION(wrapped_load, 1, number),
      [SIGNED_INDEX] = FUNCTION(signed_index, 2, any),
      [LIVE_ADDRESS] = FUNCTION(live_address, 2, any),
      [STORE_OFFSET] = FUNCTION(store_offset, 1, number),
      [STORE_FIELDS] = FUNCTION(store_fields, 2, any),
      [INDEXED] = FUNCTION(indexed, 2, any),
      [INDEX_WORD] = FUNCTION(index_word, 2, any),
      [INDEX_ADDRESS] = FUNCTION(index_address, 2, any),
      [MOVES] = FUNCTION(moves, 1, any),
      [CHOOSE] = FUNCTION(choose, 2, any),
      [PREDICATES] = FUNCTION(predicates, 2, any),
      [ADD_BOUNDS] = FUNCTION(add_bounds, 2, any),
      [TESTS] = FUNCTION(tests, 1, number),
      [FILL] = FUNCTION(fill, 2, any),
      [COPY_BYTES] = FUNCTION(copy_bytes, 2, any),
      [SHADOW] = FUNCTION(shadow, 1, number),
      [FIXED_FRAME] = FUNCTION(fixed_frame, 0, any),
      [FRAME_TARGET] = FUNCTION(frame_target, 2, any),
      [GATHER] = FUNCTION(gather, 2, any),
      [ORDERED] = FUNCTION(ordered, 3, any),
      [SCATTERED] = FUNCTION(scattered, 3, any),
      [FORWARD] = FUNCTION(forward, 2, any),
      [TRANSFER] = FUNCTION(transfer, 2, any),
      [ADD_TARGET] = FUNCTION(add_target, 2, any),
      [MOVE_TARGET] = FUNCTION(move_target, 2, any),
      [CONSTANT_CALL] = FUNCTION(constant_call, 2, any),
      [CONSTANT_FRAME] = FUNCTION(constant_frame, 2, any),
  };
  /* Same body, with the unreachable return after THROW removed. */
  functions[FINAL_THROW].length--;
  ZxRuntime r = {0};
  ZxValue name = zx_string(&r, u"main", 4);
  ZxValue globals[2] = {0};
  ZxModule module = {.globals = globals, .slots = 2};
  r.program = (ZxProgram){.strings = &name,
                          .string_count = 1,
                          .modules = &module,
                          .module_count = 1,
                          .functions = functions,
                          .function_count = FUNCTIONS};
  ZxValue none = zx_void(), result;

  assert(call(&r, FIB, zx_number(3), none, 1).number == 2);
  assert(!r.steps->sites[FIB].steps);
  assert(call(&r, FIB, zx_number(20), none, 1).number == 6765);
  assert(r.steps->sites[FIB].steps);
  for (unsigned i = 0; i < 48; ++i) {
    assert(call(&r, WORD_RECURSION, zx_number(i), none, 1).number == i * (i + 1) / 2);
  }
  assert(caught(&r, WORD_RECURSION, zx_number(ZX_CALL_DEPTH), none, 1, &result));

  /* A loop counts for more than an entry. Words wrap below zero and above 2^32. */
  uint32_t expected = 0;
  for (uint32_t i = 0; i < 1000; i++) {
    expected = (expected - 2 + i) * 9;
  }
  for (unsigned i = 0;
       !r.steps || !(r.steps->sites[LOOP].steps || r.steps->sites[LOOP].words); ++i) {
    assert(i < 8 && call(&r, LOOP, zx_number(1000), none, 1).number == expected);
  }
  assert(call(&r, LOOP, zx_number(1000), none, 1).number == expected);

  uint32_t state = 0x87654321, total = 0;
  ZxValue bits = call(&r, LINEAR_BITS, zx_number(state), none, 1);
  for (unsigned i = 0; i < 8192; ++i) {
    state ^= state << 9;
    total += state;
  }
  assert(bits.type == ZX_ARRAY && bits.heap->length == 4);
  assert(bits.heap->items[0].number == state && bits.heap->items[1].number == 8192);
  assert(bits.heap->items[2].number == total && bits.heap->items[3].number == total);
  uint32_t words = zx_memory_alloc(&r.memory, 1 + 17 * 4) + 1;
  for (unsigned i = 0; i < 17; ++i) {
    zx_memory_set_word(&r.memory, words + 4 * i, UINT32_MAX - i);
  }
  for (unsigned i = 0; i < 68; ++i) {
    uint32_t sum = 9;
    for (unsigned j = i % 17; j < 17; ++j) {
      sum = (sum + UINT32_MAX - j) & 15;
    }
    assert(call(&r, SUM_WORDS, zx_number(words), zx_number(i % 17), 2).number == sum);
  }
  assert(r.steps->sites[SUM_WORDS].steps);
  uint32_t base = zx_memory_alloc(&r.memory, 16);
  for (unsigned i = 0; i < 9; ++i) {
    r.memory.base[base + i] = 200 + i;
  }
  for (unsigned i = 0; i < 9; ++i) {
    ZxValue bytes = call(&r, SUM_BYTES, zx_number(base), zx_number(i), 2);
    assert(bytes.type == ZX_ARRAY && bytes.heap->length == 4);
    ZxValue *v = bytes.heap->items;
    assert(v[0].number == 9 && v[1].number == (408 + i) * (9 - i) / 2);
    assert(v[2].number == base + 8 && v[3].number == 208);
  }
  for (unsigned i = 0; i < 256; i++) {
    r.memory.base[base + (i & 7)] = (unsigned char)i;
    result = call(&r, SIGNED_INDEX, zx_number(base), zx_number(i & 7), 2);
    assert(result.number == (uint32_t)(int8_t)i);
  }
  assert(r.steps->sites[SIGNED_INDEX].steps);
  zx_memory_set_word(&r.memory, base, 0x12345678);
  zx_memory_set_word(&r.memory, base + 2, 0xabcdef01);
  for (unsigned i = 0; i < 64; i++) {
    globals[0] = zx_boolean(i & 1);
    globals[1] = zx_boolean(i & 2);
    result = call(&r, OFFSET, zx_number(base), none, 1);
    assert(result.number == zx_memory_word(&r.memory, base + (i % 4 ? 2 : 0)));
  }
  assert(r.steps->sites[OFFSET].steps);
  for (unsigned i = 0; i < 64; i++) {
    uint32_t address = base + (i & 1);
    result = call(&r, WRAPPED_LOAD, zx_number(address + 1), none, 1);
    assert(result.number == zx_memory_word(&r.memory, address));
    result = call(&r, LIVE_ADDRESS, zx_number(base), zx_boolean(i & 1), 2);
    assert(result.number == (i & 1 ? base + 2 : zx_memory_word(&r.memory, base + 2)));
  }
  for (unsigned i = 0; i < 72; i++) {
    uint32_t value = i % 3 == 0 ? UINT32_MAX : i % 3;
    zx_memory_set_word(&r.memory, base, value);
    result = call(&r, WORD_TEST, zx_number(base), none, 1);
    assert(result.type == ZX_NUMBER && result.number == (i % 3 ? i % 3 : 9));
  }
  assert(r.steps->sites[WORD_TEST].tidied);
  for (unsigned i = 0; i < 72; i++) {
    uint32_t limit = i % 3 == 0 ? UINT32_MAX : i % 3 == 1 ? base : 0;
    zx_memory_set_word(&r.memory, base, limit);
    result = call(&r, BOUND_TEST, zx_number(base), none, 1);
    assert(result.type == ZX_NUMBER && result.number == (base < limit ? 9 : limit));
  }
  assert(r.steps->sites[BOUND_TEST].tidied);
  for (unsigned i = 0; i < 64; i++) {
    uint32_t x = i & 1 ? UINT32_MAX : base + i;
    uint32_t limit = i & 2 ? UINT32_MAX : 0;
    zx_memory_set_word(&r.memory, base, limit);
    uint32_t sum = x + 1;
    if (sum < limit) {
      sum = sum + 2 < base ? sum + 2 : 2;
    }
    result = call(&r, ADD_BOUNDS, zx_number(base), zx_number(x), 2);
    assert(result.type == ZX_NUMBER && result.number == sum);
  }
  assert(r.steps->sites[ADD_BOUNDS].tidied);
  for (unsigned i = 1; i <= 72; i++) {
    uint64_t k = UINT64_C(0x8000000100000003);
    result = call(&r, WIDE, zx_number(i), none, 1);
    assert(result.type == ZX_NUMBER && result.number == (((i * k) ^ k) >> 32) / 3);
  }
  assert(r.steps->sites[WIDE].steps);
  assert(caught(&r, WIDE, zx_number(0), none, 1, &result));
  failed_at(&r, result, "main:89:");
  assert(r.steps->sites[WRAPPED_LOAD].tidied && r.steps->sites[LIVE_ADDRESS].tidied);
  for (unsigned i = 0; i < 64; i++) {
    uint32_t index = (i & 1) | ((i & 2) ? UINT32_C(0x80000000) : 0);
    uint32_t address = base + index * 2;
    uint32_t word = zx_memory_word(&r.memory, address);
    assert(call(&r, INDEX_WORD, zx_number(base), zx_number(index), 2).number == word);
    assert(call(&r, INDEX_ADDRESS, zx_number(base), zx_number(index), 2).number ==
           (word ^ address));
    result = call(&r, INDEXED, zx_number(base), zx_number(index), 2);
    assert(result.heap->items[0].number == index * 2);
    assert(result.heap->items[1].number == address);
    assert(result.heap->items[2].number == zx_memory_word(&r.memory, address));
  }
  assert(r.steps->sites[INDEXED].steps && r.steps->sites[INDEXED].tidied);
  for (unsigned i = 0; i < 64; i++) {
    memset(r.memory.base + base, 0xff, 16);
    result = call(&r, STORE_OFFSET, zx_number(base), none, 1);
    assert(result.number == base + 9);
    assert(zx_memory_word(&r.memory, base + 1) == base + 1);
    assert(zx_memory_word(&r.memory, base + 5) == 0);
    assert(zx_memory_word(&r.memory, base + 9) == 9);
    assert(r.memory.base[base] == 0xff && r.memory.base[base + 13] == 0xff);
  }
  assert(r.steps->sites[STORE_OFFSET].steps);
  for (unsigned i = 0; i < 64; i++) {
    memset(r.memory.base + base, 0xff, 16);
    result = call(&r, STORE_FIELDS, zx_number(base), zx_number(UINT32_MAX - i), 2);
    assert(result.number == UINT32_MAX - i);
    assert(zx_memory_word(&r.memory, base + 1) == UINT32_MAX - i);
    assert(zx_memory_word(&r.memory, base + 5) == 0);
    assert(zx_memory_word(&r.memory, base + 9) == base);
    assert(r.memory.base[base] == 0xff && r.memory.base[base + 13] == 0xff);
  }
  assert(r.steps->sites[STORE_FIELDS].tidied);
  for (unsigned i = 0; i < 64; i++) {
    result = call(&r, FILL, zx_number(base), zx_number(i), 2);
    assert(result.type == ZX_NUMBER && result.number == i * 257);
  }
  assert(r.steps->sites[FILL].tidied);
  /* Overlapping byte and reference copies before and after planning. */
  for (unsigned i = 0; i < 64; i++) {
    uint32_t from = base + (i & 1), to = base + 1 - (i & 1);
    memset(r.memory.base + base, 0, 16);
    r.memory.base[from + 8] = (unsigned char)i;
    if (i & 2) {
      zx_memory_store_value(&r.memory, from + 1, zx_number(i));
    }
    result = call(&r, COPY_BYTES, zx_number(to), zx_number(from), 2);
    assert(result.type == ZX_VOID && r.memory.base[to + 8] == i);
    assert(zx_memory_load_value(&r.memory, to + 1).number == (i & 2 ? i : 0));
  }
  assert(r.steps->sites[COPY_BYTES].steps);
  uint32_t top = zx_memory_stack_enter(&r.memory, 0);
  for (unsigned i = 0; i < 64; i++) {
    uint32_t size = i % 2 ? 17 : 8;
    uint32_t address = top - (i % 2 ? 32 : 16);
    zx_memory_set_word(&r.memory, address, 123);
    result = call(&r, SHADOW, zx_number(size), none, 1);
    assert(result.heap->items[0].number == address);
    assert(result.heap->items[1].type == ZX_VOID);
    assert(r.memory.stack == top && !zx_memory_word(&r.memory, address));
  }
  assert(r.steps->sites[SHADOW].steps);
  for (unsigned i = 0; i < 64; i++) {
    memset(r.memory.base + top - 16, 0xa5, 16);
    result = call(&r, FIXED_FRAME, none, none, 0);
    assert(result.heap->items[0].number == 9 &&
           result.heap->items[1].number == top - 16);
    assert(r.memory.stack == top && !r.memory.base[top - 8] &&
           r.memory.base[top - 7] == 0xa5);
    result = call(&r, FRAME_TARGET, zx_number(17), zx_boolean(i & 1), 2);
    assert(result.number == top - ((i & 1) ? 16 : 32) && r.memory.stack == top);
  }
  assert(r.steps->sites[FIXED_FRAME].steps && r.steps->sites[FRAME_TARGET].steps);

  for (unsigned i = 0; i < 64; i++) {
    ZxValue input = i & 1 ? name : zx_number(i);
    result = call(&r, MOVES, input, none, 1);
    assert(result.type == input.type && result.word == input.word);
  }
  assert(r.steps->sites[MOVES].steps);

  for (unsigned i = 0; i < 64; i++) {
    result = call(&r, TRANSFER, name, zx_boolean(i & 1), 2);
    assert(result.type == ZX_ARRAY && result.heap->length == 6);
    ZxValue *slots = result.heap->items;
    assert(slots[0].type == ZX_VOID && slots[1].type == ZX_VOID);
    assert(slots[2].type == ZX_VOID && slots[4].type == ZX_VOID);
    assert(slots[3].type == ZX_BOOLEAN && slots[3].number == (i & 1));
    assert(i & 1 ? slots[5].heap == name.heap : slots[5].type == ZX_VOID);
  }
  for (unsigned i = 0; i < 64; i++) {
    result = call(&r, ADD_TARGET, zx_number(UINT32_MAX), zx_boolean(i & 1), 2);
    assert(result.type == ZX_ARRAY && result.heap->length == 3);
    assert(result.heap->items[0].number == (i & 1 ? 3 : UINT32_MAX));
    assert(result.heap->items[1].number == 0);
    assert(result.heap->items[2].number == (i & 1 ? 2 : 9));
    result = call(&r, MOVE_TARGET, name, zx_boolean(i & 1), 2);
    assert(i & 1 ? result.heap == name.heap
                 : result.type == ZX_NUMBER && result.number == 2);
  }
  assert(r.steps->sites[ADD_TARGET].steps);
  assert(r.steps->sites[MOVE_TARGET].steps);
  assert(r.steps->sites[TRANSFER].steps);

  for (unsigned i = 0; i < 72; i++) {
    result = call(&r, PREDICATES, zx_number(2), zx_number(i % 3 + 1), 2);
    assert(result.type == ZX_NUMBER && result.number == (i % 3 == 2 ? 1
                                                         : i % 3    ? 9
                                                                    : 2));
    result = call(&r, TESTS, zx_number(i % 3), none, 1);
    assert(result.type == (i % 3 == 2 ? ZX_NUMBER : ZX_BOOLEAN));
    assert(result.number == i % 3);
  }
  assert(r.steps->sites[TESTS].steps);
  assert(r.steps->sites[PREDICATES].tidied);
  ZxValue conditions[] = {zx_number(-0.0),
                          zx_number(NAN),
                          zx_number(INFINITY),
                          zx_number(-2),
                          zx_boolean(0),
                          zx_boolean(1),
                          none,
                          name};
  for (unsigned i = 0; i < 64; i++) {
    ZxValue condition = conditions[i % (sizeof conditions / sizeof *conditions)];
    int select = (i / 8) % 2;
    result = call(&r, CHOOSE, zx_boolean(select), condition, 2);
    assert(result.type == ZX_NUMBER &&
           result.number == (select && !zx_truth(condition) ? 9 : 1));
  }
  assert(r.steps->sites[CHOOSE].steps && r.steps->sites[CHOOSE].tidied);

  for (unsigned i = 0; i < 64; ++i) {
    if (i % 3 == 0) {
      result = call(&r, BINARY_ALIAS, name, name, 2);
      assert(result.heap->items[0].type == ZX_BOOLEAN && !result.heap->items[0].number);
      assert(result.heap->items[1].type == ZX_STRING);
      char *joined = zx_to_utf8(&r, result.heap->items[1]);
      assert(!strcmp(joined, "mainmain"));
      free(joined);
    } else {
      result = call(&r, BINARY_ALIAS, zx_number(17), zx_number(i % 2), 2);
      assert(result.heap->items[0].type == ZX_BOOLEAN &&
             result.heap->items[0].number == !(i % 2));
      assert(result.heap->items[1].type == ZX_NUMBER &&
             result.heap->items[1].number == 17 + i % 2);
    }
  }
  assert(r.steps->sites[BINARY_ALIAS].steps && r.steps->sites[BINARY_ALIAS].tidied);

  /* Earn the plan indirectly before any direct closure exists. */
  ZxValue saved = globals[0];
  globals[0] = zx_closure(&r, ORDERED, NULL, 0);
  ZxValue ordered_args[] = {zx_number(1), zx_number(2), zx_number(3)};
  for (unsigned i = 0; i < 64; i++) {
    result = zx_call_values(&r, globals[0], ordered_args, 3);
    assert(result.heap->items[0].number == 3);
  }
  assert(r.steps->sites[ORDERED].steps &&
         !r.direct_functions.heap->items[ORDERED].heap);
  globals[0] = saved;
  zx_collect(&r);

  for (unsigned i = 0; i < 64; i++) {
    if (i == 16) {
      ZxHeap *direct = zx_direct_closure(&r, ORDERED).heap;
      for (unsigned j = 0; j < FUNCTIONS * 2; j++) {
        zx_array_push(&r, r.direct_functions, none);
      }
      zx_collect(&r);
      assert(zx_direct_closure(&r, ORDERED).heap == direct);
    }
    r.next_collection = 0;
    result = call(&r, GATHER, zx_number(i), zx_number(i + 3), 2);
    ZxValue *outer_values = result.heap->items;
    assert(outer_values[0].number == i + 3 && outer_values[2].number == i + 3);
    assert(outer_values[3].type == ZX_VOID);
    ZxValue *inner = outer_values[1].heap->items;
    assert(inner[0].number == 2 * i + 3 && inner[1].number == i);
    assert(inner[2].number == i + 3 && inner[3].number == i + 3);
  }
  assert(r.steps->sites[GATHER].steps && r.steps->sites[ORDERED].steps &&
         r.steps->sites[SCATTERED].steps);

  for (unsigned i = 0; i < 64; i++) {
    result = call(&r, CONSTANT_CALL, zx_number(i), zx_boolean(i & 1), 2);
    assert(result.type == ZX_ARRAY && result.heap->length == 6);
    const ZxValue *v = result.heap->items;
    assert(v[0].number == 2 && v[1].number == i && v[2].type == ZX_NUMBER);
    assert(v[2].number == 0 && signbit(v[2].number) && v[3].type == ZX_VOID);
    assert(v[4].type == ZX_BOOLEAN && zx_truth(v[4]) == (int)(i & 1));
    assert(v[5].number == 9);
  }
  assert(r.steps->sites[CONSTANT_CALL].steps && r.steps->sites[CONSTANT_FRAME].steps);

  for (unsigned i = 0; i < 40; i++) {
    assert(call(&r, FORWARD, zx_boolean(1), zx_direct_closure(&r, FIB), 2).number == 1);
    assert(caught(&r, FORWARD, zx_boolean(0), zx_direct_closure(&r, FIB), 2, &result));
    failed_at(&r, result, "main:71:");
  }
  assert(r.steps->sites[FORWARD].steps);

  /* Collect at every chance while each level holds a live array. */
  for (int i = 0; i < 12; i++) {
    r.next_collection = 0;
    assert(chain(call(&r, KEEP, zx_number(100), none, 1)) == 5050);
  }

  /* An error leaves every nested frame, and the next call starts clean. */
  ZxValue thrower = zx_direct_closure(&r, FAIL), text = zx_boolean(1);
  for (int i = 0; i < 40; i++) {
    assert(call(&r, OUTER, thrower, zx_number(0), 2).number == 0);
    assert(caught(&r, OUTER, thrower, text, 2, &result));
    assert(result.type == ZX_BOOLEAN && result.number == 1);
  }
  assert(r.steps->sites[OUTER].steps && r.steps->sites[FAIL].steps);

  /* A terminal throw must still earn a plan and unwind from it. A frontend
     hook that returns may continue only when another instruction exists. */
  for (unsigned i = 0; i < 48; ++i) {
    assert(call(&r, FINAL_THROW, zx_number(0), none, 1).number == 0);
    assert(caught(&r, FINAL_THROW, text, none, 1, &result));
    assert(result.type == ZX_BOOLEAN && result.number == 1);
  }
  assert(r.steps->sites[FINAL_THROW].steps);
  static const ZxFrontend hooks = {.throw_value = return_from_throw};
  r.frontend = &hooks;
  assert(call(&r, FAIL, text, none, 1).type == ZX_BOOLEAN);
  assert(caught(&r, FINAL_THROW, text, none, 1, &result));
  failed_at(&r, result, "main:31: function has no return");
  assert(returned_throws == 2);
  r.frontend = NULL;

  /* A closure call still checks argument types and counts. */
  ZxValue typed = zx_direct_closure(&r, FIB);
  assert(call(&r, OUTER, typed, zx_number(10), 2).number == 55);
  assert(caught(&r, OUTER, typed, text, 2, &result));
  failed_at(&r, result, "main:40:");
  assert(caught(&r, OUTER, zx_number(1), text, 2, &result));

  ZxValue changes = zx_direct_closure(&r, REASSIGN);
  for (int i = 0; i < 20; i++) {
    result = call(&r, OUTER, changes, zx_number(i), 2);
    assert(result.heap->items[0].number == i && result.heap->items[1].number == 9);
  }

  /* The call limit is the same however often a function has run. */
  for (int i = 0; i < 3; i++) {
    assert(caught(&r, ENDLESS, zx_number(0), none, 1, &result));
    assert(call(&r, FIB, zx_number(15), none, 1).number == 610);
  }
  /* Out-of-bounds writes trap even when the result is unused. */
  ZxValue bad[] = {zx_number(UINT32_MAX), zx_number(3)};
  assert(!zx_protected_call(&r, zx_direct_closure(&r, FILL), bad, 2, &result));
  assert(r.trapped);
  r.program = (ZxProgram){0};
  zx_dispose(&r);
  /* An invalid access still traps at its own line after warmup, including
     when a subsequent branch records a different line. */
  ZxFunction loads[] = {
      FUNCTION(wrapped_load, 1, number), FUNCTION(word_test, 1, number),
      FUNCTION(bound_test, 1, number),   FUNCTION(chained_load, 1, number),
      FUNCTION(chained_load, 1, number), FUNCTION(add_bounds, 2, any),
      FUNCTION(index_word, 2, any),      FUNCTION(byte_test, 2, any),
      FUNCTION(store_fields, 2, any)};
  const char *locations[] = {"main:83:", "main:84:", "main:86:", "main:88:", "main:89:",
                             "main:91:", "main:92:", "main:94:", "main:96:"};
  for (unsigned test = 0; test < sizeof loads / sizeof *loads; test++) {
    ZxRuntime check = {0};
    name = zx_string(&check, u"main", 4);
    ZxModule empty = {0};
    check.program = (ZxProgram){.strings = &name,
                                .string_count = 1,
                                .modules = &empty,
                                .module_count = 1,
                                .functions = &loads[test],
                                .function_count = 1};
    base = zx_memory_alloc(&check.memory, test == 8 ? 16 : 8);
    for (unsigned i = 0; i < 64; i++) {
      if (test == 7) {
        check.memory.base[base] = i & 1 ? 9 : 255;
        result = call(&check, 0, zx_number(base + 1), zx_number(UINT32_MAX), 2);
        assert(result.number == (i & 1 ? 1 : 2));
      } else if (loads[test].arity == 2) {
        call(&check, 0, zx_number(base), zx_number(test == 6 ? i & 1 : i), 2);
      } else if (test >= 3) {
        zx_memory_set_word(&check.memory, base, base + 4);
        zx_memory_set_word(&check.memory, base + 4, i);
        assert(call(&check, 0, zx_number(base), none, 1).number == base + 4 + i);
      } else {
        call(&check, 0, zx_number(base + 1), none, 1);
      }
    }
    assert(check.steps->sites[0].tidied);
    ZxValue invalid = zx_number(test ? UINT32_MAX : 0);
    if (test == 8) {
      /* Keep the first store at UINT32_MAX instead of wrapping to zero. */
      invalid = zx_number(UINT32_MAX - 1);
    }
    if (test == 4) {
      zx_memory_set_word(&check.memory, base, UINT32_MAX);
      invalid = zx_number(base);
    }
    ZxValue inputs[] = {invalid, zx_number(0)};
    assert(!zx_protected_call(&check, zx_direct_closure(&check, 0), inputs,
                              loads[test].arity, &result));
    assert(check.trapped);
    failed_at(&check, result, locations[test]);
    check.program = (ZxProgram){0};
    zx_dispose(&check);
  }
  puts("PASS repeated functions, loops, collection, errors and call limits");
  return 0;
}
