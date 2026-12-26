/* Build like record-keys.c. Measure tracing a retained array of flat records,
 * including aliases, an indirect cycle and an object with private keys. */
#include "zx/heap.h"
#include <assert.h>
#include <stdio.h>
#include <time.h>

int main(void) {
  enum { ROWS = 90000, FIELDS = 7, PASSES = 12 };

  ZxRuntime r = {0};
  zx_initialize(&r);
  ZxValue rows = zx_array(&r, NULL, 0);
  ZxRoots roots = {r.roots, &rows, 1};
  r.roots = &roots;
  ZxValue keys[FIELDS], values[FIELDS];
  for (int i = 0; i < FIELDS; i++) {
    char key[] = "field0";
    key[5] += i;
    keys[i] = zx_utf8(&r, key);
    values[i] = zx_number(i);
  }
  values[0] = zx_utf8(&r, "shared value");
  for (int i = 0; i < ROWS; i++) {
    values[1] = zx_number(i);
    zx_set(&r, rows, zx_number(i), zx_object(&r, keys, values, FIELDS));
  }
  ZxValue last = rows.heap->items[ROWS - 1];
  assert(last.heap->keys == rows.heap->items[2].heap->keys);
  zx_set(&r, last, keys[2], zx_array(&r, &last, 1));
  zx_set(&r, rows, zx_number(ROWS), last);
  zx_set(&r, rows, zx_number(ROWS + 1), zx_number(42));
  zx_set(&r, rows, zx_number(ROWS + 2), rows);
  zx_set(&r, rows, zx_number(ROWS + 3), zx_utf8(&r, "tail"));
  zx_collect(&r);
  size_t live = r.heap_count;
  for (int round = 0; round < 7; round++) {
    clock_t start = clock();
    for (int pass = 0; pass < PASSES; pass++) {
      zx_collect(&r);
      assert(r.heap_count == live);
    }
    printf("%d collections in %.3f CPU ms\n", PASSES,
           (clock() - start) * 1000.0 / CLOCKS_PER_SEC);
    assert(last.heap->items[2].heap->items[0].heap == last.heap);
    assert(rows.heap->items[ROWS].heap == last.heap);
    assert(rows.heap->items[ROWS + 1].number == 42);
    assert(rows.heap->items[ROWS + 2].heap == rows.heap);
    assert(rows.heap->items[ROWS + 3].heap->length == 4);
    for (int i = 0; i < ROWS; i++) {
      ZxHeap *row = rows.heap->items[i].heap;
      assert(row->items[0].heap == values[0].heap && row->items[1].number == i);
      assert(row->keys[1].heap == keys[1].heap);
    }
  }
  r.roots = roots.parent;
  zx_dispose(&r);
  return 0;
}
