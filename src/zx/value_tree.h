/* A tree of plain values as bytes in C memory, and back. docs/value-tree.md in
 * zx-spec describes the bytes. They hold no reference to a value, so a collection
 * never has to know about them. Included by value.c only. */

#include "../numeric_text.h"

enum {
  TREE_NOTHING, /* 0 undefined, 1 null, 2 false, 3 true */
  TREE_INTEGER, /* a signed number of 29 bits */
  TREE_NUMBER,  /* eight bytes of binary64 follow */
  TREE_DECIMAL, /* a number written with that many ASCII characters */
  TREE_TEXT,    /* that many bytes of UTF-8 follow */
  TREE_LIST,    /* that many values follow */
  TREE_RECORD,  /* that many pairs of a text and a value follow */
  TREE_DEPTH = 512,
  TREE_COUNT = (1 << 29) - 1,
  TREE_NAMES = 64
};

typedef struct {
  unsigned char *base;
  size_t at, capacity;
} TreeWriter;

/* AT keeps counting past the end, so the caller learns the size it needs. */
static void tree_head(TreeWriter *w, unsigned kind, uint32_t count) {
  uint32_t head = kind | count << 3;
  if (w->capacity - 4 >= w->at && w->capacity >= 4) {
    memcpy(w->base + w->at, &head, 4);
  }
  w->at += 4;
}

static int tree_number(TreeWriter *w, double value) {
  int32_t whole = value > -268435456.0 && value < 268435456.0 ? (int32_t)value : 0;
  if (whole == value && (whole || !signbit(value))) {
    tree_head(w, TREE_INTEGER, (uint32_t)whole & TREE_COUNT);
    return 1;
  }
  tree_head(w, TREE_NUMBER, 0);
  if (w->capacity >= 8 && w->at <= w->capacity - 8) {
    memcpy(w->base + w->at, &value, 8);
  }
  w->at += 8;
  return 1;
}

/* The UTF-8 size of a text, or -1 for a lone surrogate. OUT may be NULL. */
static int64_t tree_encode(const uint16_t *text, size_t length, unsigned char *out) {
  size_t used = 0;
  for (size_t i = 0; i < length; i++) {
    /* Mostly ASCII, so four units at once: their high bytes are zero. */
    for (uint64_t four; length - i >= 4; i += 4, used += 4) {
      memcpy(&four, text + i, 8);
      if (four & UINT64_C(0xff80ff80ff80ff80)) {
        break;
      }
      if (out) {
        four = (four | four >> 8) & UINT64_C(0x0000ffff0000ffff);
        uint32_t narrow = (uint32_t)(four | four >> 16);
        memcpy(out + used, &narrow, 4);
      }
    }
    if (i == length) {
      break;
    }
    uint32_t c = text[i];
    if (c >= 0xd800 && c < 0xe000) {
      if (c >= 0xdc00 || i + 1 == length || (text[i + 1] & 0xfc00) != 0xdc00) {
        return -1;
      }
      c = 0x10000 + ((c - 0xd800) << 10) + (text[++i] - 0xdc00u);
    }
    unsigned size = c < 128 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
    if (out) {
      if (size == 1) {
        out[used] = (unsigned char)c;
      } else {
        for (unsigned k = size - 1; k; k--, c >>= 6) {
          out[used + k] = (unsigned char)(0x80 | (c & 63));
        }
        out[used] = (unsigned char)((size == 2 ? 0xc0 : size == 3 ? 0xe0 : 0xf0) | c);
      }
    }
    used += size;
  }
  return (int64_t)used;
}

static int tree_text(TreeWriter *w, const ZxHeap *text) {
  if (text->builtin || text->length > TREE_COUNT / 4) {
    return 0;
  }
  size_t start = w->at + 4;
  int fits = start <= w->capacity && w->capacity - start >= 3 * text->length + 3;
  int64_t size = tree_encode(text->text, text->length, fits ? w->base + start : NULL);
  if (size < 0) {
    return 0;
  }
  size_t whole = ((size_t)size + 3) & ~(size_t)3;
  if (!fits && start <= w->capacity && w->capacity - start >= whole) {
    tree_encode(text->text, text->length, w->base + start);
    fits = 1;
  }
  if (fits) {
    memset(w->base + start + size, 0, whole - (size_t)size);
  }
  tree_head(w, TREE_TEXT, (uint32_t)size);
  w->at += whole;
  return 1;
}

/* A record of ordinary fields under the default parent. */
static int tree_plain(ZxRuntime *r, ZxValue value) {
  const ZxHeap *heap = value.heap;
  if (heap->builtin || is_exotic(value)) {
    return 0;
  }
  const ObjectIndex *info = heap->data;
  return !info || ((info->prototype.type == ZX_VOID ||
                    equal(info->prototype, known_prototype(r, PARENT_RECORD))) &&
                   info->descriptors.type == ZX_VOID && info->boxed.type == ZX_VOID &&
                   info->state.type == ZX_VOID && !info->iterator_state);
}

typedef struct {
  const ZxHeap *heap;
  Property *order;
  size_t next;
} TreeFrame;

static int tree_open(ZxRuntime *r, TreeWriter *w, TreeFrame *frames, int *depth,
                     ZxValue value) {
  const ZxHeap *heap = value.heap;
  if (*depth == TREE_DEPTH || heap->length > TREE_COUNT) {
    return 0;
  }
  for (int i = 0; i < *depth; i++) {
    if (frames[i].heap == heap) {
      return 0;
    }
  }
  if (value.type == ZX_ARRAY) {
    if (heap->builtin || heap->data || heap->array_prototype) {
      return 0;
    }
    tree_head(w, TREE_LIST, (uint32_t)heap->length);
  } else {
    if (!tree_plain(r, value)) {
      return 0;
    }
    tree_head(w, TREE_RECORD, (uint32_t)heap->length);
  }
  frames[(*depth)++] =
      (TreeFrame){heap, value.type == ZX_OBJECT ? properties(value) : NULL, 0};
  return 1;
}

/* Gives the size of the bytes, which are complete only if it is at most CAPACITY,
 * or -1 for a value that is not plain. Runs no program code. */
static int32_t tree_write(ZxRuntime *r, ZxValue value, unsigned char *base,
                          size_t capacity) {
  TreeWriter w = {base, 0, capacity};
  TreeFrame frames[TREE_DEPTH];
  int depth = 0, plain = 1;
  for (;;) {
    switch (value.type) {
    case ZX_VOID:
      plain = !is_hole(value);
      tree_head(&w, TREE_NOTHING, 0);
      break;
    case ZX_NULL:
      tree_head(&w, TREE_NOTHING, 1);
      break;
    case ZX_BOOLEAN:
      tree_head(&w, TREE_NOTHING, value.number != 0 ? 3 : 2);
      break;
    case ZX_NUMBER:
      tree_number(&w, value.number);
      break;
    case ZX_STRING:
      plain = tree_text(&w, value.heap);
      break;
    case ZX_ARRAY:
    case ZX_OBJECT:
      plain = tree_open(r, &w, frames, &depth, value);
      break;
    default:
      plain = 0;
    }
    while (plain && depth && frames[depth - 1].next == frames[depth - 1].heap->length) {
      free(frames[--depth].order);
    }
    if (!plain || !depth || w.at > INT32_MAX) {
      break;
    }
    TreeFrame *frame = &frames[depth - 1];
    size_t i = frame->next++;
    if (frame->heap->type == ZX_OBJECT) {
      i = frame->order ? frame->order[i].index : i;
      ZxValue key = frame->heap->keys[i];
      if (key.type != ZX_STRING || !tree_text(&w, key.heap)) {
        plain = 0;
        break;
      }
    }
    value = frame->heap->items[i];
  }
  while (depth) {
    free(frames[--depth].order);
  }
  return plain && w.at <= INT32_MAX ? (int32_t)w.at : -1;
}

typedef struct {
  const unsigned char *base;
  size_t at, size;
} TreeReader;

typedef struct {
  ZxHeap *heap;
  size_t left;
  ZxValue key;
} TreeBuild;

typedef struct {
  const unsigned char *bytes;
  uint32_t size;
  ZxValue text;
} TreeName;

static _Noreturn void tree_malformed(TreeBuild *frames) {
  free(frames);
  zx_error("malformed value tree");
}

/* The number that ASCII digits, a point and an exponent stand for. */
static int tree_decimal(const unsigned char *text, size_t length, double *number) {
  static const double powers[] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
                                  1e8,  1e9,  1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
                                  1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
  uint64_t digits = 0;
  size_t i = 0, seen = 0, point = 0;
  int negative = length && text[0] == '-', pointed = 0, digit = 0;
  for (i = (size_t)negative; i < length; i++) {
    unsigned c = text[i];
    if (c - '0' < 10u) {
      digits = seen < 19 ? digits * 10 + (c - '0') : digits;
      digit = 1;
      seen += digits != 0;
      point += (size_t)pointed;
    } else if (c == '.' && !pointed) {
      pointed = 1;
    } else {
      break;
    }
  }
  if (!digit) {
    return 0;
  }
  /* Both operands are exact, so the one operation rounds correctly. */
  if (i == length && seen < 19 && point < 23 && digits <= UINT64_C(1) << 53) {
    double value = (double)digits / powers[point];
    *number = negative ? -value : value;
    return 1;
  }
  for (; i < length; i++) {
    unsigned c = text[i] | 32;
    if (c - '0' >= 10u && c != 'e' && text[i] != '+' && text[i] != '-') {
      return 0;
    }
  }
  char small[64], *copy = length < sizeof small ? small : memory(length + 1), *end;
  memcpy(copy, text, length);
  copy[length] = 0;
  *number = ascii_strtod(copy, &end);
  int whole = end == copy + length;
  if (copy != small) {
    free(copy);
  }
  return whole;
}

static int tree_take(TreeReader *in, uint32_t *head) {
  if (in->size - in->at < 4) {
    return 0;
  }
  memcpy(head, in->base + in->at, 4);
  in->at += 4;
  return 1;
}

/* The bytes of a text or decimal, or NULL if they pass the end. */
static const unsigned char *tree_bytes(TreeReader *in, uint32_t size) {
  size_t whole = ((size_t)size + 3) & ~(size_t)3;
  if (in->size - in->at < whole) {
    return NULL;
  }
  const unsigned char *bytes = in->base + in->at;
  in->at += whole;
  return bytes;
}

/* A repeated name gives its value to the first field of that name. */
static void tree_field(ZxRuntime *r, ZxHeap *heap, ZxValue key, ZxValue value) {
  if (heap->data || heap->length >= OBJECT_INDEX_MIN) {
    put_field(r, (ZxValue){ZX_OBJECT, .heap = heap}, key, value);
    return;
  }
  for (size_t i = 0; i < heap->length; i++) {
    if (heap->keys[i].heap == key.heap || same_string(heap->keys[i].heap, key.heap)) {
      heap->items[i] = value;
      return;
    }
  }
  heap->keys[heap->length] = key;
  heap->items[heap->length++] = value;
}

/* Collections happen at safepoints only, and nothing here reaches one. */
static ZxValue tree_read(ZxRuntime *r, const unsigned char *base, size_t size) {
  TreeReader in = {base, 0, size};
  TreeName names[TREE_NAMES] = {0};
  size_t depth = 0, room = 0;
  TreeBuild *frames = NULL;
  ZxValue value;
  for (;;) {
    uint32_t head;
    if (depth && frames[depth - 1].heap->type == ZX_OBJECT) {
      TreeBuild *frame = &frames[depth - 1];
      if (!tree_take(&in, &head) || (head & 7) != TREE_TEXT) {
        tree_malformed(frames);
      }
      const unsigned char *bytes = tree_bytes(&in, head >> 3);
      if (!bytes) {
        tree_malformed(frames);
      }
      /* Records of one list mostly repeat their names in the same places. */
      TreeName *name = &names[(depth * 13 + frame->left) & (TREE_NAMES - 1)];
      if (!name->bytes || name->size != head >> 3 ||
          memcmp(name->bytes, bytes, name->size)) {
        *name = (TreeName){bytes, head >> 3,
                           zx_utf8_bytes(r, (const char *)bytes, head >> 3)};
      }
      frame->key = name->text;
    }
    if (!tree_take(&in, &head)) {
      tree_malformed(frames);
    }
    uint32_t count = head >> 3;
    int opened = 0;
    switch (head & 7) {
    case TREE_NOTHING:
      if (count > 3) {
        tree_malformed(frames);
      }
      value = count == 0   ? zx_void()
              : count == 1 ? (ZxValue){.type = ZX_NULL}
                           : zx_boolean(count == 3);
      break;
    case TREE_INTEGER:
      value = zx_number((double)((int32_t)head >> 3));
      break;
    case TREE_NUMBER: {
      double number;
      if (in.size - in.at < 8 || count) {
        tree_malformed(frames);
      }
      memcpy(&number, in.base + in.at, 8);
      in.at += 8;
      value = zx_number(isnan(number) ? NAN : number);
      break;
    }
    case TREE_DECIMAL: {
      const unsigned char *bytes = tree_bytes(&in, count);
      double number;
      if (!bytes || !tree_decimal(bytes, count, &number)) {
        tree_malformed(frames);
      }
      value = zx_number(number);
      break;
    }
    case TREE_TEXT: {
      const unsigned char *bytes = tree_bytes(&in, count);
      if (!bytes) {
        tree_malformed(frames);
      }
      value = zx_utf8_bytes(r, (const char *)bytes, count);
      break;
    }
    case TREE_LIST:
    case TREE_RECORD: {
      int record = (head & 7) == TREE_RECORD;
      /* Every value takes at least four bytes, so a count cannot ask for more
       * memory than the bytes themselves justify. */
      if (count > (in.size - in.at) / (record ? 8 : 4) || depth == TREE_DEPTH) {
        tree_malformed(frames);
      }
      value = heap(r, record ? ZX_OBJECT : ZX_ARRAY, count);
      value.heap->length = 0;
      if (count) {
        if (depth == room) {
          room = room ? room * 2 : 16;
          TreeBuild *grown = realloc(frames, room * sizeof *frames);
          if (!grown) {
            free(frames);
            zx_error("out of memory");
          }
          frames = grown;
        }
        frames[depth++] = (TreeBuild){value.heap, count, zx_void()};
        opened = 1;
      }
      break;
    }
    default:
      tree_malformed(frames);
    }
    /* An opened container joins its own parent when it is complete. */
    while (!opened) {
      if (!depth) {
        free(frames);
        if (in.at != in.size) {
          zx_error("malformed value tree");
        }
        return value;
      }
      TreeBuild *frame = &frames[depth - 1];
      if (frame->heap->type == ZX_OBJECT) {
        tree_field(r, frame->heap, frame->key, value);
      } else {
        frame->heap->items[frame->heap->length++] = value;
      }
      if (--frame->left) {
        break;
      }
      value = (ZxValue){frame->heap->type, .heap = frame->heap};
      depth--;
    }
  }
}

int32_t zx_tree_write(ZxRuntime *r, ZxValue value, unsigned char *base,
                      size_t capacity) {
  return tree_write(r, value, base, capacity);
}

ZxValue zx_tree_read(ZxRuntime *r, const unsigned char *base, size_t size) {
  return tree_read(r, base, size);
}
