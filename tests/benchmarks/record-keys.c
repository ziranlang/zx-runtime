/* CPU time for enumerating the names of a list cell's props, including collection.
 * Run from the runtime checkout after make -j1 with
 * cc -O2 -std=c11 -D_DEFAULT_SOURCE -DZX_PORTABLE -Isrc -I.deps/spec/src \
 *   tests/benchmarks/record-keys.c src/zx/context.c build/libzx.a -lm \
 *   -o build/record-keys
 */
#include "zx/heap.h"
#include "zx/json.h"
#include <assert.h>
#include <stdio.h>
#include <time.h>

int main(void) {
  static const char *const names[] = {"list",        "item",   "index",     "cellKey",
                                      "previousKey", "render", "component", "renderer",
                                      "separator",   "pass",   "stuck"};

  enum { FIELDS = sizeof names / sizeof *names, CALLS = 200000 };

  ZxRuntime r = {0};
  zx_initialize(&r);
  ZxValue cell = zx_object(&r, NULL, NULL, 0);
  ZxRoots roots = {r.roots, &cell, 1};
  r.roots = &roots;
  for (int i = 0; i < FIELDS; i++) {
    zx_set(&r, cell, zx_utf8(&r, names[i]), zx_number(i));
  }
  ZxValue first = zx_object_keys(&r, cell);
  zx_set(&r, first, zx_number(0), zx_void());
  ZxValue second = zx_object_keys(&r, cell);
  assert(second.heap->length == FIELDS);
  for (int i = 0; i < FIELDS; i++) {
    assert(second.heap->items[i].heap == cell.heap->keys[i].heap);
  }
  for (int round = 0; round < 7; round++) {
    zx_collect(&r);
    clock_t start = clock();
    size_t count = 0;
    for (int i = 0; i < CALLS; i++) {
      count += zx_object_keys(&r, cell).heap->length;
      if (i % 1024 == 1023) {
        zx_collect(&r);
      }
    }
    zx_collect(&r);
    assert(count == CALLS * FIELDS);
    printf("%d enumerations in %.3f CPU ms\n", CALLS,
           (clock() - start) * 1000.0 / CLOCKS_PER_SEC);
  }
  r.roots = roots.parent;
  zx_dispose(&r);
  return 0;
}
