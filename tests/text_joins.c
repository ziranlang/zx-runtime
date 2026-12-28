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
    held[0] =
        front ? zx_join_strings(r, unit, held[0]) : zx_join_strings(r, held[0], unit);
    written += held[0].heap->text == before ? 1 : held[0].heap->length;
  }
  assert(held[0].heap->length == 100000 && written < 900000);
  held[0] = zx_utf8(r, "");
  zx_collect(r);
  assert(r->heap_count < 200);
}

/* The two pieces can be separate allocations. A different byte between
 * sampled positions must never compare equal, even at a shared boundary. */
static void byte_joins(ZxRuntime *r) {
  enum { LENGTH = 33513, SPLIT = 12037 };

  unsigned char data[LENGTH];
  for (size_t i = 0; i < LENGTH; i++) {
    data[i] = (unsigned char)(i * 13 + i / 17);
  }
  held[0] = zx_byte_string(r, (const char *)data, SPLIT);
  held[1] = zx_byte_string(r, (const char *)data + SPLIT, LENGTH - SPLIT);
  held[2] = zx_byte_string(r, (const char *)data, LENGTH);
  for (int round = 0; round < 2; round++) {
    ZxValue combined = zx_join_strings(r, held[0], held[1]);
    assert(combined.heap == held[2].heap);
    assert(combined.heap->builtin == ZX_HEAP_BYTES);
    for (size_t i = SPLIT - 1; i <= SPLIT; i++) {
      data[i] ^= 1;
      ZxValue a = zx_byte_string(r, (const char *)data, SPLIT);
      ZxValue b = zx_byte_string(r, (const char *)data + SPLIT, LENGTH - SPLIT);
      ZxValue different = zx_join_strings(r, a, b);
      assert(!zx_same_value(different, held[2]));
      assert(!memcmp(zx_byte_view(r, different), data, LENGTH));
      data[i] ^= 1;
    }
    zx_collect(r);
  }
  ZxValue text = zx_string(r, held[0].heap->text, SPLIT);
  ZxValue mixed = zx_join_strings(r, text, held[1]);
  assert(mixed.heap->builtin != ZX_HEAP_BYTES && zx_same_value(mixed, held[2]));
  held[2] = zx_void();
  zx_collect(r);
  ZxValue fresh = zx_join_strings(r, held[0], held[1]);
  assert(!memcmp(zx_byte_view(r, fresh), data, LENGTH));
}

static void conversion_blocks(ZxRuntime *r) {
  char bytes[96], out[100];
  const char *special[] = {"\x7f", "\xc2\x80", "\xe2\x82\xac", "\xf0\x9f\x98\x80"};
  for (size_t n = 0; n <= 80; n++) {
    for (size_t k = 0; k < 4; k++) {
      size_t size = strlen(special[k]);
      memset(bytes, 'a', sizeof bytes);
      bytes[3] = 0;
      memcpy(bytes + n, special[k], size);
      size_t length = n + size + (80 - n) / 2;
      ZxValue text = zx_utf8_bytes(r, bytes, length);
      assert(text.heap->length == length - size + 1 + (size == 4));
      memset(out, 1, sizeof out);
      assert(zx_encode_utf8(text.heap, out + 1) == length);
      assert(!memcmp(bytes, out + 1, length));
      assert(out[0] == 1 && !out[length + 1] && out[length + 2] == 1);
    }
  }
  uint16_t units[33] = {0};
  units[15] = 0xd800;
  units[32] = 0xdc00;
  ZxValue broken = zx_string(r, units, 33);
  assert(zx_encode_utf8(broken.heap, out) == 37);
  assert(!memcmp(out + 15, "\xef\xbf\xbd", 3));
  assert(!memcmp(out + 34, "\xef\xbf\xbd", 3));
}

/* Check every start position against a scalar scan, including overlapping
   candidates with matching endpoints but different interiors. */
static void search_positions(ZxRuntime *r) {
  unsigned saved = r->texts.searches;
  r->texts.searches |= (1u << ZX_SEARCH_INDEX) | (1u << ZX_SEARCH_LAST_INDEX);
  uint16_t units[160], pattern[18];
  const uint16_t alphabet[] = {0, 'a', 'a', 'a', 0x20ac, 0xd800, 0xdc00};
  for (size_t trial = 0; trial < 2048; trial++) {
    size_t length = trial % 161, width = draw(19);
    for (size_t i = 0; i < length; i++) {
      units[i] = alphabet[draw(7)];
    }
    if (width <= length && trial % 2) {
      memcpy(pattern, units + draw(length - width + 1), width * sizeof *units);
    } else {
      for (size_t i = 0; i < width; i++) {
        pattern[i] = 'a';
      }
    }
    ZxHeap source = {.text = units, .length = length};
    ZxHeap target = {.text = pattern, .length = width};
    ZxValue text = {ZX_STRING, .heap = &source}, part = {ZX_STRING, .heap = &target};
    for (size_t from = 0; from <= length; from++) {
      int first = -1, last = -1;
      for (size_t i = 0; i + width <= length; i++) {
        if (!memcmp(units + i, pattern, width * sizeof *units)) {
          if (i >= from && first < 0) {
            first = (int)i;
          }
          if (i <= from) {
            last = (int)i;
          }
        }
      }
      ZxValue at = zx_number(from), result;
      assert(zx_text_search(r, ZX_SEARCH_INDEX, &result, &text, &part, &at));
      assert(result.number == first);
      assert(zx_text_search(r, ZX_SEARCH_LAST_INDEX, &result, &text, &part, &at));
      assert(result.number == last);
    }
  }
  r->texts.searches = saved;
}

static void short_translations(ZxRuntime *r) {
  const char sample[] = "a\0\xc3\xa9\xf0\x9f\x8c\xb1";
  ZxValue first = zx_utf8_bytes(r, sample, sizeof sample - 1);
  size_t before = r->heap_count;
  for (int i = 0; i < 1000; ++i) {
    assert(zx_utf8_bytes(r, sample, sizeof sample - 1).heap == first.heap);
  }
  assert(r->heap_count == before);
  const uint16_t expected[] = {'a', 0, 0xe9, 0xd83c, 0xdf31};
  assert(first.heap->length == 5 &&
         !memcmp(first.heap->text, expected, sizeof expected));
  zx_collect(r);
  char invalid[ZX_SHORT_TEXT_LIMIT];
  memset(invalid, 0xff, sizeof invalid);
  ZxValue replacement = zx_utf8_bytes(r, invalid, sizeof invalid);
  assert(replacement.heap->length == sizeof invalid);
  for (size_t i = 0; i < sizeof invalid; i++) {
    assert(replacement.heap->text[i] == 0xfffd);
  }
}

int main(void) {
  ZxRuntime r = {0};
  zx_initialize(&r);
  ZxRoots roots = {r.roots, held, HELD};
  for (int i = 0; i < HELD; i++) {
    keep(i, zx_utf8(&r, ""), calloc(1, 2), 0);
  }
  r.roots = &roots;
  short_translations(&r);
  conversion_blocks(&r);
  random_joins(&r);
  growth(&r, 0);
  growth(&r, 1);
  byte_joins(&r);
  search_positions(&r);
  r.roots = roots.parent;
  zx_dispose(&r);
  for (int i = 0; i < HELD; i++) {
    free(copies[i]);
  }
  puts("PASS joined texts keep their contents and grow in linear time");
  return 0;
}
