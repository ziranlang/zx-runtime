/* Keeps the last answers of LOCALE that depend on their operands alone, such as the
 * pattern of a skeleton, and the last date formatter. A program that writes one date
 * after another asks the same each time, and the data takes long to answer. */
#ifndef ZIRAN_LOCALE_MEMO_H
#define ZIRAN_LOCALE_MEMO_H
#include "heap.h"

enum {
  MEMO_ROWS = 8,
  MEMO_WAYS = 4,
  MEMO_UNITS = 120,
  MEMO_PARTS = 3,
  MEMO_ABSENT = 0xffff
};

typedef struct {
  uint16_t key[MEMO_UNITS], text[MEMO_UNITS];
  uint16_t key_length, parts[MEMO_PARTS]; /* lengths, or MEMO_ABSENT */
  uint8_t kind;                           /* ZX_VOID, ZX_STRING or ZX_ARRAY */
} LocaleAnswer;

typedef struct {
  LocaleAnswer answers[MEMO_ROWS][MEMO_WAYS];
  uint8_t next[MEMO_ROWS]; /* the place of a row to fill next */
  LocaleAnswer date;       /* the operands DATE_FORMAT was made for */
  void *date_format;
  void (*close_date)(void *);
} LocaleMemo;

static void locale_memo_close(ZxRuntime *r) {
  LocaleMemo *memo = r->locale_memo;
  if (memo->date_format) {
    memo->close_date(memo->date_format);
  }
  free(memo);
  r->locale_memo = NULL;
}

static LocaleMemo *locale_memo(ZxRuntime *r) {
  if (!r->locale_memo) {
    r->locale_memo = allocate(sizeof(LocaleMemo));
    memset(r->locale_memo, 0, sizeof(LocaleMemo));
    r->close_locale = locale_memo_close;
  }
  return r->locale_memo;
}

/* Writes the operation and its operands as a key, and gives its length. 0 when an
 * operand is neither text nor a number, or they are too long. */
static uint16_t locale_key(int operation, const ZxValue *args, size_t count,
                           uint16_t key[MEMO_UNITS]) {
  size_t used = 0;
  key[used++] = (uint16_t)operation;
  for (size_t i = 0; i < count; i++) {
    const void *from = &args[i].number;
    size_t units = sizeof(double) / sizeof *key;
    if (args[i].type == ZX_STRING) {
      from = args[i].heap->text;
      units = args[i].heap->length;
    } else if (args[i].type != ZX_NUMBER) {
      return 0;
    }
    if (units + 2 > MEMO_UNITS - used) {
      return 0;
    }
    key[used++] = (uint16_t)args[i].type;
    key[used++] = (uint16_t)units;
    memcpy(key + used, from, units * sizeof *key);
    used += units;
  }
  return (uint16_t)used;
}

static int locale_key_is(const LocaleAnswer *answer, const uint16_t *key,
                         uint16_t length) {
  return length && answer->key_length == length &&
         !memcmp(answer->key, key, length * sizeof *key);
}

/* Whether operation O gives the same for the same operands, as text or a few texts. */
static int locale_steady(int o, size_t count) {
  return count && (o == LOCALE_TAG || o == LOCALE_PART || o == LOCALE_AVAILABLE ||
                   o == LOCALE_DEFAULTS || o == LOCALE_ZONE || o == LOCALE_PATTERN ||
                   o == LOCALE_STYLE_PATTERN || o == LOCALE_SKELETON);
}

/* The kept answer for KEY, or else the place for it. */
static LocaleAnswer *locale_answer(ZxRuntime *r, const uint16_t *key, uint16_t length) {
  LocaleMemo *memo = locale_memo(r);
  uint32_t hash = 2166136261u;
  for (uint16_t i = 0; i < length; i++) {
    hash = (hash ^ key[i]) * 16777619u;
  }
  size_t row = (hash ^ hash >> 15) % MEMO_ROWS;
  for (int i = 0; i < MEMO_WAYS; i++) {
    if (locale_key_is(&memo->answers[row][i], key, length)) {
      return &memo->answers[row][i];
    }
  }
  return &memo->answers[row][memo->next[row]++ % MEMO_WAYS];
}

static ZxValue locale_recall(ZxRuntime *r, const LocaleAnswer *answer) {
  if (answer->kind != ZX_ARRAY) {
    return answer->kind == ZX_STRING ? zx_string(r, answer->text, answer->parts[0])
                                     : zx_void();
  }
  ZxValue live[MEMO_PARTS] = {zx_void(), zx_void(), zx_void()};
  ZxRoots roots = {r->roots, live, MEMO_PARTS};
  r->roots = &roots;
  const uint16_t *text = answer->text;
  for (int i = 0; i < MEMO_PARTS; i++) {
    if (answer->parts[i] != MEMO_ABSENT) {
      live[i] = zx_string(r, text, answer->parts[i]);
      text += answer->parts[i];
    }
  }
  ZxValue result = zx_array(r, live, MEMO_PARTS);
  r->roots = roots.parent;
  return result;
}

static void locale_keep(LocaleAnswer *answer, const uint16_t *key, uint16_t length,
                        ZxValue result) {
  const ZxValue *parts = result.type == ZX_ARRAY ? result.heap->items : &result;
  size_t count = result.type == ZX_ARRAY ? result.heap->length : 1, used = 0;
  if (result.type != ZX_VOID && result.type != ZX_STRING &&
      !(result.type == ZX_ARRAY && count == MEMO_PARTS)) {
    return;
  }
  answer->key_length = 0;
  for (size_t i = 0; i < count; i++) {
    answer->parts[i] = MEMO_ABSENT;
    if (parts[i].type == ZX_STRING) {
      const ZxHeap *text = parts[i].heap;
      if (text->length > MEMO_UNITS - used) {
        return;
      }
      memcpy(answer->text + used, text->text, text->length * sizeof *answer->text);
      answer->parts[i] = (uint16_t)text->length;
      used += text->length;
    } else if (parts[i].type != ZX_VOID) {
      return;
    }
  }
  answer->kind = (uint8_t)result.type;
  memcpy(answer->key, key, length * sizeof *key);
  answer->key_length = length;
}
#endif
