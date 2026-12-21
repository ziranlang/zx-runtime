/* Exercise the runtime's backedge entry directly so a declined optimization
   cannot accidentally satisfy a result-only regression test. */
#include "zx/guarded.h"
#include "zx/opcodes.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#define INS(op, ...)                                                                   \
  {                                                                                    \
    ZX_OP_##op, sizeof((uint32_t[]){__VA_ARGS__}) / sizeof(uint32_t), (uint32_t[]) {   \
      __VA_ARGS__                                                                      \
    }                                                                                  \
  }

enum { COUNTER, LIMIT, STEP, TABLE, TEST, FLAG, GET, ITEM, PASS, NEXT, SAVE, REGS };

static void hook(ZxRuntime *r, unsigned event, uint32_t line) {
  (void)r;
  (void)event;
  (void)line;
  assert(0);
}

/* Only the counter may change. The caller must execute that iteration to
   reconstruct scratch registers before an exit or another backedge. */
static void expect(ZxRuntime *r, unsigned last) {
  ZxValue *regs = r->frame->registers, before[REGS];
  regs[COUNTER] = zx_number(1);
  memcpy(before, regs, sizeof before);
  int result = zx_native_trace(r, r->frame, 0, 10, NULL, NULL);
  assert(result == (last ? ZX_TRACE_REPLAY : 0));
  assert(regs[COUNTER].type == ZX_NUMBER && regs[COUNTER].number == (last ? last : 1));
  assert(!memcmp(before + 1, regs + 1, sizeof before - sizeof *regs));
}

int main(void) {
  ZxInstruction loop[] = {INS(BINARY, FLAG, ZX_GUARD_LE, COUNTER, LIMIT),
                          INS(BRANCH, FLAG, 11),
                          INS(BUILTIN, GET, ZX_BUILTIN_TABLE_GET),
                          INS(CALL, ITEM, GET, TABLE, COUNTER),
                          INS(CALL, PASS, TEST, ITEM),
                          INS(BRANCH, PASS, 11),
                          INS(GLOBAL_GET, SAVE, 0, 0),
                          INS(GLOBAL_SET, 0, 0, SAVE),
                          INS(BINARY, NEXT, ZX_GUARD_ADD, COUNTER, STEP),
                          INS(MOVE, COUNTER, NEXT),
                          INS(JUMP, 0),
                          INS(RETURN, COUNTER)};
  ZxInstruction predicate[] = {INS(ARGUMENT, 0, 0), INS(CAPTURE_GET, 1, 0),
                               INS(BINARY, 2, ZX_GUARD_NE, 0, 1), INS(RETURN, 2)};
  unsigned char parameter = 255;
  ZxFunction functions[] = {{.code = loop, .registers = REGS, .length = 12},
                            {.code = predicate,
                             .registers = 3,
                             .locals = 1,
                             .arity = 1,
                             .parameters = &parameter,
                             .length = 4,
                             .captures = 1}};
  ZxValue items[100], other[100], key = zx_number(4), global = zx_number(9);
  ZxHeap table = {.type = ZX_TABLE, .length = 100, .items = items}, replacement = table;
  replacement.items = other;
  ZxHeap cell = {.type = ZX_CELL, .items = &key, .length = 1};
  ZxValue capture = {ZX_CELL, .heap = &cell};
  ZxHeap owner = {.type = ZX_FUNCTION, .builtin = ZX_HEAP_CLOSURE},
         test = {.type = ZX_FUNCTION,
                 .builtin = ZX_HEAP_CLOSURE,
                 .function = 1,
                 .length = 1,
                 .items = &capture},
         get = {.type = ZX_FUNCTION, .builtin = ZX_BUILTIN_TABLE_GET};
  ZxValue regs[REGS] = {[LIMIT] = zx_number(100),
                        [STEP] = zx_number(1),
                        [TABLE] = {ZX_TABLE, .heap = &table},
                        [TEST] = {ZX_FUNCTION, .heap = &test}};
  ZxModule module = {.slots = 1, .globals = &global};
  ZxStackChunk *stack = calloc(1, sizeof *stack + 32 * sizeof(ZxValue));
  assert(stack);
  stack->capacity = 32;
  ZxFrame frame = {.closure = {ZX_FUNCTION, .heap = &owner},
                   .registers = regs,
                   .nregisters = REGS,
                   .stack = stack};
  ZxRuntime r = {.stack = stack,
                 .frame = &frame,
                 .program = {.function_count = 2,
                             .functions = functions,
                             .modules = &module,
                             .module_count = 1}};
  r.builtins[ZX_BUILTIN_TABLE_GET] = (ZxValue){ZX_FUNCTION, .heap = &get};
  for (unsigned i = 0; i < 100; i++) {
    items[i] = other[i] = zx_number(1);
  }
  expect(&r, 100);
  items[53] = zx_number(4);
  expect(&r, 53);
  items[23] = zx_void();
  expect(&r, 23);
  items[23] = zx_number(NAN);
  expect(&r, 53);
  other[31] = zx_number(4);
  regs[TABLE].heap = &replacement;
  expect(&r, 31);
  ZxValue new_key = zx_number(1);
  ZxHeap new_cell = {.type = ZX_CELL, .items = &new_key, .length = 1};
  ZxValue new_capture = {ZX_CELL, .heap = &new_cell};
  ZxHeap new_test = test;
  new_test.items = &new_capture;
  regs[TEST].heap = &new_test;
  expect(&r, 0);
  new_key = zx_number(8);
  expect(&r, 100);
  regs[LIMIT] = zx_number(27.75);
  expect(&r, 27);
  regs[LIMIT] = zx_number(15);
  expect(&r, 0);
  regs[LIMIT] = zx_number(100);
  regs[STEP] = zx_number(2);
  expect(&r, 0);
  regs[STEP] = zx_number(1);
  r.lua_debug_event = hook;
  expect(&r, 0);
  r.lua_debug_event = NULL;
  r.heap_count = 1;
  expect(&r, 0);
  r.heap_count = 0;
  r.next_collection_bytes = r.allocation_bytes;
  assert(r.next_collection_bytes);
  expect(&r, 0);
  r.next_collection_bytes = 0;
  stack->used = 31;
  expect(&r, 0);
  stack->used = 0;
  r.depth = 511;
  expect(&r, 0);
  r.depth = 1;
  expect(&r, 100);
  zx_clear_trace_sites(&r);
  loop[7].args[2] = STEP;
  expect(&r, 0);
  assert(global.number == 9);
  loop[7].args[2] = SAVE;
  /* Both comparison outcomes reach the increment. They may share a scan
     only when replay reconstructs the same set of scratch registers. */
  loop[5].args[1] = 6;
  for (unsigned i = 0; i < 100; i++) {
    other[i] = zx_number(i % 2 ? 1 : 8);
  }
  expect(&r, 100);
  other[65] = zx_boolean(1);
  expect(&r, 65);
  zx_clear_trace_sites(&r);
  loop[5].args[1] = 8;
  expect(&r, 0);
  zx_clear_trace_sites(&r);
  loop[5].args[1] = 11;
  /* A global store that originally preserved identity must be reconsidered
     after rebinding to a different table with the same type. */
  loop[7].args[2] = TABLE;
  global = regs[TABLE];
  expect(&r, 0);
  new_key = zx_number(10);
  expect(&r, 65);
  global.heap = &table;
  expect(&r, 0);
  assert(global.heap == &table);
  zx_clear_trace_sites(&r);
  loop[7].args[2] = SAVE;
  /* Differential comparison with ordinary scalar operations, including
     reversed operands, equality, unordered inputs and the first side exit. */
  const double values[] = {-INFINITY, -1, -0.0, 0, 1, INFINITY, NAN};
  new_key = zx_number(0);
  unsigned cases = 0;
  for (unsigned op = ZX_GUARD_EQ; op <= ZX_GUARD_GE; op++) {
    for (unsigned reverse = 0; reverse <= 1; reverse++) {
      zx_clear_trace_sites(&r);
      predicate[2].args[1] = op;
      predicate[2].args[2] = reverse;
      predicate[2].args[3] = 1 - reverse;
      for (unsigned a = 0; a < 7; a++) {
        for (unsigned b = 0; b < 7; b++) {
          for (unsigned i = 0; i < 100; i++) {
            other[i] = zx_number(values[i == 56 ? b : a]);
          }
          unsigned i = 0;
          for (; i < 100; i++) {
            ZxValue left = reverse ? new_key : other[i],
                    right = reverse ? other[i] : new_key;
            if (!zx_condition(zx_eval_binary(&r, op, left, right))) {
              break;
            }
          }
          expect(&r, i);
          cases++;
        }
      }
    }
  }
  zx_clear_trace_sites(&r);
  free(stack);
  printf("PASS %u differential scan comparisons and backedge guards\n", cases);
}
