/* Texts that grow at either end share buffers. Every text that is still held must
   keep its contents, whichever of them grows next and whenever values are collected. */
#include "zx/heap.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { HELD = 24, STEPS = 20000, LIMIT = 6000 };

static ZxValue held[HELD];
static uint16_t *copies[HELD];
static size_t lengths[HELD];
static uint32_t seed = 1;

static uint32_t draw(uint32_t n) {
  seed = seed * 1664525u + 1013904223u;
  return (seed >> 8) % n;
}

static void keep(int slot, ZxValue value, uint16_t *units, size_t length) {
  free(copies[slot]);
  held[slot] = value;
  copies[slot] = units;
  lengths[slot] = length;
}

static void check(int slot) {
  assert(held[slot].type == ZX_STRING && held[slot].heap->length == lengths[slot]);
  assert(!memcmp(held[slot].heap->text, copies[slot], lengths[slot] * 2));
}

static void random_joins(ZxRuntime *r) {
  for (int step = 0; step < STEPS; step++) {
    int from = draw(HELD), to = draw(3) ? from : (int)draw(HELD), other = draw(HELD);
    uint16_t added[40];
    size_t size = draw(20) ? draw(40) : lengths[other];
    const uint16_t *units = copies[other];
    ZxValue right = held[other];
    if (size < 40) {
      for (size_t i = 0; i < size; i++) {
        /* Halves of surrogate pairs meet at the seams too. */
        added[i] = (uint16_t)(draw(8) ? draw(256) : 0xd800 + draw(0x800));
      }
      right = zx_string(r, added, size);
      units = added;
    }
    size_t length = lengths[from] + size;
    if (length > LIMIT) {
      keep(from, zx_utf8(r, ""), calloc(1, 2), 0);
      continue;
    }
    uint16_t *copy = malloc(length * 2 + 2);
    int front = draw(2);
    memcpy(copy + (front ? size : 0), copies[from], lengths[from] * 2);
    memcpy(copy + (front ? 0 : lengths[from]), units, size * 2);
    keep(to,
         front ? zx_join_strings(r, right, held[from])
               : zx_join_strings(r, held[from], right),
         copy, length);
    if (!draw(16)) {
      uint16_t *one = malloc(2);
      *one = 'x';
      keep(other, zx_utf8(r, "x"), one, 1);
    }
    zx_collect(r);
    for (int i = 0; i < HELD; i++) {
      check(i);
    }
  }
}

/* N joins of one unit write about 5 * N units, and a text that is no longer held
   gives its buffer back. */
static void growth(ZxRuntime *r, int front) {
  ZxValue unit = zx_utf8(r, "a"), text = zx_utf8(r, "");
  held[0] = text;
  held[1] = unit;
  size_t written = 0;
  for (int i = 0; i < 100000; i++) {
    const uint16_t *before = held[0].heap->text - front;
    held[0] = front ? zx_join_strings(r, unit, held[0])
                    : zx_join_strings(r, held[0], unit);
    written += held[0].heap->text == before ? 1 : held[0].heap->length;
  }
  assert(held[0].heap->length == 100000 && written < 900000);
  held[0] = zx_utf8(r, "");
  zx_collect(r);
  assert(r->heap_count < 200);
}

int main(void) {
  ZxRuntime r = {0};
  zx_initialize(&r);
  ZxRoots roots = {r.roots, held, HELD};
  for (int i = 0; i < HELD; i++) {
    keep(i, zx_utf8(&r, ""), calloc(1, 2), 0);
  }
  r.roots = &roots;
  random_joins(&r);
  growth(&r, 0);
  growth(&r, 1);
  r.roots = roots.parent;
  zx_dispose(&r);
  for (int i = 0; i < HELD; i++) {
    free(copies[i]);
  }
  puts("PASS joined texts keep their contents and grow in linear time");
  return 0;
}
