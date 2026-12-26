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
  /* Retain two edited snapshots. Shared rows have the same addresses but
     edits, an appended row and a reordered range must be traced independently. */
  ZxValue versions[] = {rows, zx_array(&r, rows.heap->items, ROWS),
                        zx_array(&r, rows.heap->items, ROWS)};
  roots.values = versions;
  roots.count = 3;
  for (int i = 1; i <= 2; i++) {
    values[1] = zx_number(-i);
    zx_set(&r, versions[i], zx_number(ROWS / 2), zx_object(&r, keys, values, FIELDS));
  }
  zx_set(&r, versions[1], zx_number(ROWS), zx_utf8(&r, "append"));
  for (int i = 0; i < 512; i++) {
    zx_set(&r, versions[2], zx_number(i), rows.heap->items[511 - i]);
  }
  zx_collect(&r);
  size_t snapshots = r.heap_count;
  assert(snapshots == live + 5);
  for (int round = 0; round < 7; round++) {
    clock_t start = clock();
    for (int pass = 0; pass < PASSES; pass++) {
      zx_collect(&r);
      assert(r.heap_count == snapshots);
    }
    printf("%d snapshot collections in %.3f CPU ms\n", PASSES,
           (clock() - start) * 1000.0 / CLOCKS_PER_SEC);
    for (int i = 1; i <= 2; i++) {
      assert(versions[i].heap->items[ROWS / 2].heap->items[1].number == -i);
    }
    assert(versions[1].heap->items[ROWS].heap->length == 6);
    assert(versions[2].heap->items[0].heap == rows.heap->items[511].heap);
  }
  roots.count = 1;
  zx_collect(&r);
  assert(r.heap_count == live);
  /* A weak key may have only a page mark. Its value must stay alive until
     the last strong reference disappears, even after repeated collections. */
  ZxValue map = zx_collection_new(&r, ZX_BUILTIN_WEAK_MAP);
  zx_set(&r, rows, zx_number(ROWS + 4), map);
  zx_collect(&r);
  size_t with_map = r.heap_count;
  zx_collection_insert(map, rows.heap->items[ROWS / 2], zx_array(&r, NULL, 0));
  zx_collect(&r);
  assert(r.heap_count == with_map + 1);
  zx_set(&r, rows, zx_number(ROWS / 2), zx_void());
  zx_collect(&r);
  assert(r.heap_count == with_map - 1);
  /* Remove scattered records and reuse the holes. Live neighbors, names
     and the allowance for their inline fields must survive the transition. */
  size_t budget = r.next_collection_bytes;
  for (int i = 1; i < ROWS; i += 3) {
    zx_set(&r, rows, zx_number(i), zx_void());
  }
  zx_collect(&r);
  assert(r.heap_count == with_map - 1 - ROWS / 3);
  for (int i = 1; i < ROWS; i += 3) {
    values[1] = zx_number(i);
    zx_set(&r, rows, zx_number(i), zx_object(&r, keys, values, FIELDS));
  }
  zx_collect(&r);
  assert(r.heap_count == with_map - 1 && r.next_collection_bytes == budget);
  for (int i = 0; i < ROWS; i++) {
    if (i != ROWS / 2) {
      assert(rows.heap->items[i].heap->items[1].number == i);
    }
  }
  r.roots = roots.parent;
  zx_dispose(&r);
  return 0;
}
