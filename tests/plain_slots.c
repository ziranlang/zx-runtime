/* Exercise both register aliases and the boundary between existing storage
   and general property operations in the shared GET and SET instructions. */
#include "zx/guarded.h"
#include "zx/opcodes.h"
#include <assert.h>
#include <stdio.h>

static void check_guard(void) {
  ZxValue items[] = {zx_boolean(0), zx_null(), zx_void(), {ZX_VOID, .number = 1}};
  ZxHeap h = {.type = ZX_ARRAY, .items = items, .length = 4};
  ZxValue array = {ZX_ARRAY, .heap = &h};
  ZxValue first = zx_number(-0.0);
  assert(zx_plain_slot(array, first) == items);
  assert(zx_plain_slot(array, zx_number(1)) == items + 1);
  assert(!zx_plain_slot(zx_null(), first));
  assert(!zx_plain_slot(array, zx_boolean(1)));
  double misses[] = {-INFINITY, -1, 0.5, 2, 3, 4, UINT32_MAX, INFINITY, NAN};
  for (size_t i = 0; i < sizeof misses / sizeof *misses; ++i) {
    assert(!zx_plain_slot(array, zx_number(misses[i])));
  }
  h.builtin = 1;
  assert(!zx_plain_slot(array, first));
  h.builtin = 0;
  h.data = &h;
  assert(!zx_plain_slot(array, first));
  h.data = NULL;
  h.array_prototype = &h;
  assert(!zx_plain_slot(array, first));
}

static void check_instructions(void) {
  ZxInstruction code[] = {
      {ZX_OP_ARGUMENT, 2, (uint32_t[]){0, 0}}, {ZX_OP_ARGUMENT, 2, (uint32_t[]){1, 1}},
      {ZX_OP_ARGUMENT, 2, (uint32_t[]){2, 2}}, {ZX_OP_SET, 3, (uint32_t[]){0, 1, 2}},
      {ZX_OP_GET, 3, (uint32_t[]){1, 0, 1}},   {ZX_OP_RETURN, 1, (uint32_t[]){1}},
  };
  unsigned char parameters[] = {255, 255, 255};
  ZxFunction fn = {.arity = 3,
                   .locals = 3,
                   .registers = 3,
                   .length = sizeof code / sizeof *code,
                   .code = code,
                   .parameters = parameters};
  ZxRuntime r = {0};
  r.program = (ZxProgram){.functions = &fn, .function_count = 1};
  ZxValue closure = zx_closure(&r, 0, NULL, 0);
  ZxValue initial = zx_number(17);
  ZxValue array = zx_array(&r, &initial, 1);
  ZxValue args[] = {array, zx_number(-0.0), zx_boolean(0)};
  ZxValue value = zx_interpret(&r, closure, args, 3);
  assert(value.type == ZX_BOOLEAN && !value.number);
  assert(array.heap->items[0].type == ZX_BOOLEAN);
  args[1] = zx_number(3);
  args[2] = array;
  value = zx_interpret(&r, closure, args, 3);
  assert(value.type == ZX_ARRAY && value.heap == array.heap);
  assert(array.heap->length == 4 && !zx_has(&r, array, zx_number(2)));
  args[1] = zx_number(2);
  args[2] = zx_void();
  value = zx_interpret(&r, closure, args, 3);
  assert(value.type == ZX_VOID && zx_has(&r, array, args[1]));
  /* Overwrite the object register while reading an existing own slot. */
  code[4].args[0] = code[5].args[0] = 0;
  args[1] = zx_number(3);
  args[2] = zx_number(73);
  value = zx_interpret(&r, closure, args, 3);
  assert(value.type == ZX_NUMBER && value.number == 73);
  assert(array.heap->items[3].number == 73);
  /* Non-index properties must leave the length and first value intact. */
  double keys[] = {-1, 0.5, NAN, INFINITY, UINT32_MAX};
  for (size_t i = 0; i < sizeof keys / sizeof *keys; ++i) {
    args[1] = zx_number(keys[i]);
    args[2] = zx_number(42 + i);
    value = zx_interpret(&r, closure, args, 3);
    assert(value.type == ZX_NUMBER && value.number == 42 + i);
  }
  assert(array.heap->length == 4 && array.heap->items[0].type == ZX_BOOLEAN);
  r.program = (ZxProgram){0};
  zx_dispose(&r);
}

/* Sparse array sizes should not reserve a full run each. Repeated sizes
   should still batch allocations, including after crossing a page. */
static void check_array_runs(void) {
  ZxRuntime r = {0};
  ZxValue items[8] = {0};
  for (int round = 0; round < 2; round++) {
    for (int n = 1; n <= 8; n++) {
      r.root = zx_array(&r, items, n);
      assert(!zx_runs_unused(&r));
    }
    assert(r.allocation_bytes < 8 * 256);
    size_t before = r.heap_count;
    int batched = 0;
    for (int i = 0; i < 1024; i++) {
      items[0] = zx_number(i);
      ZxValue array = zx_array(&r, items, 8);
      assert(array.heap->items[0].number == i);
      size_t unused = zx_runs_unused(&r);
      assert(r.heap_count - unused == before + i + 1);
      if (unused > 8) {
        batched = 1;
      }
    }
    assert(batched);
    zx_collect(&r);
    assert(r.heap_count == 1 && r.root.heap->length == 8);
  }
  zx_dispose(&r);
}

int main(void) {
  check_array_runs();
  check_guard();
  check_instructions();
  puts("PASS ordinary array slots, register aliases, holes and property keys");
  return 0;
}
