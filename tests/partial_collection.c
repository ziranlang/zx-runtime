/* A collection frees in steps while the program runs on, and in a large heap several
   threads look for what is alive. Check what a program can do in between. */
#include "zx/heap.h"
#include "zx/small_heap.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { ROWS = 60000, FIELDS = 4 };

static int finalized, live_data;

static void finalize(void *data) {
  finalized++;
  live_data--;
  free(data);
}

/* A module's value that keeps another one. */
typedef struct {
  ZxValue kept;
} Holder;

static void trace_holder(void *data, void (*mark)(ZxValue)) {
  mark(((Holder *)data)->kept);
}

static const ZxClass holder_class = {"test.Holder", finalize, trace_holder, NULL};

static ZxValue holder(ZxRuntime *r, ZxValue kept) {
  Holder *data = malloc(sizeof *data);
  data->kept = kept;
  live_data++;
  return zx_userdata(r, &holder_class, data, zx_void());
}

static ZxValue row(ZxRuntime *r, const ZxValue *keys, int i) {
  char text[32];
  snprintf(text, sizeof text, "row %d", i);
  ZxValue values[FIELDS] = {zx_number(i), zx_void(), zx_void(), zx_number(-i)};
  ZxRoots roots = {r->roots, values, FIELDS};
  r->roots = &roots;
  values[1] = zx_utf8(r, text);
  values[2] = zx_array(r, &values[1], 1);
  ZxValue made = zx_object(r, keys, values, FIELDS);
  r->roots = roots.parent;
  return made;
}

static void check_row(ZxValue v, int i) {
  assert(v.type == ZX_OBJECT && v.heap->length == FIELDS);
  char text[32];
  int length = snprintf(text, sizeof text, "row %d", i);
  const ZxValue *items = v.heap->items;
  assert(items[0].number == i && items[3].number == -i);
  assert(items[1].type == ZX_STRING && (int)items[1].heap->length == length);
  for (int c = 0; c < length; c++) {
    assert(items[1].heap->text[c] == text[c]);
  }
  assert(items[2].type == ZX_ARRAY && items[2].heap->length == 1 &&
         items[2].heap->items[0].heap == items[1].heap);
}

/* Makes garbage until the next safepoint has begun a collection. */
static void begin(ZxRuntime *r) {
  assert(!r->sweep.active);
  while (!r->sweep.active) {
    zx_array(r, NULL, 0);
    zx_safepoint(r);
  }
}

static void finish(ZxRuntime *r) {
  while (r->sweep.active) {
    zx_array(r, NULL, 0);
    zx_safepoint(r);
  }
}

static void collection_budget(void) {
  const size_t mb = 1024 * 1024;
  assert(zx_collection_budget(0, 0, UINT32_MAX) == mb);
  assert(zx_collection_budget(2 * mb, mb, UINT32_MAX) == 9 * mb);
  assert(zx_collection_budget(24 * mb, 0, UINT32_MAX) == 32 * mb);
  assert(zx_collection_budget(24 * mb, 3 * mb, UINT32_MAX) == 35 * mb);
  assert(zx_collection_budget(UINT32_MAX, UINT32_MAX - mb, UINT32_MAX) == UINT32_MAX);
#if SIZE_MAX > UINT32_MAX
  assert(zx_collection_budget(24 * mb, 3 * mb, SIZE_MAX) == 97 * mb);
#endif
}

int main(void) {
  collection_budget();
  ZxRuntime r = {0};
  zx_initialize(&r);
  ZxValue live[8] = {0}, keys[FIELDS];
  ZxRoots roots = {r.roots, live, 8}, names = {&roots, keys, FIELDS};
  r.roots = &names;
  for (int i = 0; i < FIELDS; i++) {
    char key[] = "field0";
    key[5] += i;
    keys[i] = zx_void();
  }
  for (int i = 0; i < FIELDS; i++) {
    char key[] = "field0";
    key[5] += i;
    keys[i] = zx_utf8(&r, key);
  }
  live[0] = zx_array(&r, NULL, 0);
  for (int i = 0; i < ROWS; i++) {
    zx_set(&r, live[0], zx_number(i), row(&r, keys, i));
    zx_safepoint(&r);
  }
  /* A chain that only trace functions of a module connect. */
  for (int i = 0; i < 100; i++) {
    ZxValue kept = zx_array(&r, NULL, 0);
    live[2] = kept;
    zx_set(&r, kept, zx_number(0), live[1]);
    zx_set(&r, kept, zx_number(1), row(&r, keys, i));
    live[1] = holder(&r, kept);
  }
  live[2] = zx_void();
  zx_collect(&r);
  assert(!r.sweep.active && live_data == 100);
  size_t whole = r.heap_count, budget = 0;

  for (int round = 0; round < 3; round++) {
    /* What the steps free must not come back to the program or be freed twice. */
    int dead = finalized;
    for (int i = 0; i < 50; i++) {
      holder(&r, live[0]);
    }
    begin(&r);
    assert(r.next_collection_bytes <= r.allocation_bytes + 64 * 1024);
    /* Change references between steps: move a row that only one old array holds into
       a new value, drop the old reference, and make values of the same names. */
    live[3] = zx_array(&r, NULL, 0);
    int between = 0;
    for (int i = 0; i < 2000; i++) {
      int at = i * 29 % ROWS;
      ZxValue moved = live[0].heap->items[at];
      check_row(moved, at);
      zx_set(&r, live[3], zx_number(i), moved);
      zx_set(&r, live[0], zx_number(at), zx_void());
      live[4] = row(&r, keys, at);
      zx_set(&r, live[0], zx_number(at), live[4]);
      zx_safepoint(&r);
      between += r.sweep.active;
    }
    assert(between > 100);
    finish(&r);
    for (int i = 0; i < 2000; i++) {
      check_row(live[3].heap->items[i], i * 29 % ROWS);
    }
    for (int i = 0; i < ROWS; i++) {
      check_row(live[0].heap->items[i], i);
    }
    zx_collect(&r);
    assert(finalized - dead == 50 && live_data == 100);
    live[3] = live[4] = zx_void();
    zx_collect(&r);
    assert(r.heap_count == whole);
    /* The first record keeps its own names, until the first round replaces it. */
    assert(!round || r.next_collection_bytes == budget);
    budget = r.next_collection_bytes;
  }

  /* A whole collection in the middle of the steps of another. */
  live[5] = live[0].heap->items[5];
  begin(&r);
  zx_set(&r, live[0], zx_number(5), zx_void());
  zx_collect(&r);
  assert(!r.sweep.active);
  check_row(live[5], 5);
  zx_set(&r, live[0], zx_number(5), live[5]);
  live[5] = zx_void();

  /* Weak keys lose their entries at the start of the collection, before any step. */
  live[6] = zx_collection_new(&r, ZX_BUILTIN_WEAK_MAP);
  for (int i = 0; i < 100; i++) {
    live[7] = zx_array(&r, NULL, 0);
    zx_set(&r, live[7], zx_number(0), live[0].heap->items[i]);
    zx_collection_insert(live[6], i % 2 ? live[0].heap->items[i] : live[7], live[7]);
  }
  live[7] = zx_void();
  begin(&r);
  finish(&r);
  zx_collect(&r);
  assert(r.heap_count == whole + 1 + 50);
  live[6] = zx_void();

  /* The chain of module values, then all rows. */
  begin(&r);
  live[1] = zx_void();
  finish(&r);
  assert(live_data == 100);
  zx_collect(&r);
  assert(live_data == 0);

  /* Turning collection off and on, and closing, in the middle of the steps. */
  begin(&r);
  r.collection_paused = 1;
  r.next_collection = SIZE_MAX;
  r.next_collection_bytes = 0;
  for (int i = 0; i < 1000; i++) {
    zx_array(&r, NULL, 0);
    zx_safepoint(&r);
  }
  assert(r.sweep.active);
  r.collection_paused = 0;
  r.next_collection = 0;
  zx_safepoint(&r);
  for (int i = 0; i < ROWS; i += 7) {
    check_row(live[0].heap->items[i], i);
  }
  zx_collect_rest(&r);
  assert(!r.sweep.active);
  live[1] = holder(&r, live[0]);
  holder(&r, live[0]);
  live[0] = zx_void();
  begin(&r);
  assert(r.sweep.active);
  r.roots = names.parent->parent;
  zx_dispose(&r);
  assert(live_data == 0);
  puts("PASS collections in steps");
  return 0;
}
