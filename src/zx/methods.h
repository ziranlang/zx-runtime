/* Named methods of plain values. The image registers each name it uses with a
 * core operation over plain operands, and with a function of the source
 * language for every operand the core does not cover. The engine itself knows
 * no method name. A core number holds the receiver's kind in its upper part. */
enum { CORE_KIND = 64 };

enum {
  CORE_NUMBER = 0 * CORE_KIND,
  CORE_NUMBER_SELF,
  CORE_NUMBER_RADIX,
  CORE_NUMBER_FIXED,
  CORE_NUMBER_EXPONENT,
  CORE_NUMBER_PRECISION,
  CORE_TEXT = 1 * CORE_KIND,
  CORE_TEXT_NONE = CORE_TEXT, /* A method that only the source language has. */
  CORE_TEXT_SELF,
  CORE_TEXT_UNIT,
  CORE_TEXT_POINT,
  CORE_TEXT_CHAR,
  CORE_TEXT_AT,
  CORE_TEXT_SLICE, /* Positions count from the end when negative. */
  CORE_TEXT_SPAN,  /* Positions in either order. */
  CORE_TEXT_COUNT, /* A position and a length. */
  CORE_TEXT_INDEX,
  CORE_TEXT_LAST_INDEX,
  CORE_TEXT_INCLUDES,
  CORE_TEXT_STARTS,
  CORE_TEXT_ENDS,
  CORE_TEXT_CONCAT,
  CORE_TEXT_REPEAT,
  CORE_TEXT_PAD_START,
  CORE_TEXT_PAD_END,
  CORE_TEXT_TRIM,
  CORE_TEXT_TRIM_START,
  CORE_TEXT_TRIM_END,
  CORE_TEXT_LOWER,
  CORE_TEXT_UPPER,
  CORE_TEXT_LANGUAGE_LOWER,
  CORE_TEXT_LANGUAGE_UPPER,
  CORE_TEXT_IS_WELL_FORMED,
  CORE_TEXT_WELL_FORMED,
  CORE_TEXT_SPLIT,
  CORE_TEXT_REPLACE,
  CORE_TEXT_REPLACE_ALL,
  CORE_TEXT_MATCH, /* No core: a pattern belongs to the source language. */
  CORE_TEXT_MATCH_ALL,
  CORE_TEXT_SEARCH,
  CORE_ARRAY = 2 * CORE_KIND, /* A method that only the source language has. */
  CORE_ARRAY_KEYS,
  CORE_ARRAY_VALUES,
  CORE_ARRAY_ENTRIES,
  CORE_ARRAY_AT,
  CORE_ARRAY_SLICE,
  CORE_ARRAY_INCLUDES,
  CORE_ARRAY_INDEX,
  CORE_ARRAY_LAST_INDEX,
  CORE_ARRAY_FIND,
  CORE_ARRAY_FIND_LAST,
  CORE_ARRAY_FIND_INDEX,
  CORE_ARRAY_FIND_LAST_INDEX,
  CORE_ARRAY_EVERY,
  CORE_ARRAY_SOME,
  CORE_ARRAY_FILTER,
  CORE_ARRAY_EACH,
  CORE_ARRAY_MAP,
  CORE_ARRAY_FLAT_MAP,
  CORE_ARRAY_REDUCE,
  CORE_ARRAY_REDUCE_RIGHT,
  CORE_ARRAY_FLAT,
  CORE_ARRAY_CONCAT,
  CORE_ARRAY_WITH,
  CORE_ARRAY_TO_REVERSED,
  CORE_ARRAY_TO_SORTED,
  CORE_ARRAY_TO_SPLICED,
  CORE_ARRAY_POP, /* From here to COPY_WITHIN an operation changes the array. */
  CORE_ARRAY_SHIFT,
  CORE_ARRAY_PUSH,
  CORE_ARRAY_UNSHIFT,
  CORE_ARRAY_SPLICE,
  CORE_ARRAY_REVERSE,
  CORE_ARRAY_SORT,
  CORE_ARRAY_FILL,
  CORE_ARRAY_COPY_WITHIN,
  CORE_ARRAY_JOIN,
  CORE_ARRAY_TEXT,
  /* Numeric views run the operations of arrays that keep the length. */
  CORE_VIEW = 3 * CORE_KIND,
  CORE_VIEW_SUBARRAY = CORE_VIEW + 40,
  CORE_VIEW_SET,
  CORE_VIEW_BASE64, /* From here on only for views of unsigned bytes. */
  CORE_VIEW_HEX,
  CORE_VIEW_FROM_BASE64,
  CORE_VIEW_FROM_HEX,
  CORE_KINDS = 4
};

static const char *const method_owners[] = {"Number", "String", "Array", "TypedArray"};
static const int method_types[] = {ZX_NUMBER, ZX_STRING, ZX_ARRAY, ZX_USERDATA};

static const char *method_owner(unsigned core) {
  return core >= CORE_VIEW_BASE64 ? "Uint8Array" : method_owners[core / CORE_KIND];
}

/* PROTOTYPES tells in which realm FIELDS holds the method at SLOT. */
struct ZxMethodEntry {
  ZxValue name, other;
  unsigned core, length;
  const ZxHeap *prototypes, *fields;
  size_t slot;
};

ZxValue zx_radix_string(ZxRuntime *, double, double);
ZxValue zx_number_string(ZxRuntime *, double, double, int, int);
static void method_publish(ZxRuntime *, ZxMethodEntry *);
static ZxValue sequence_member(ZxRuntime *, int, ZxValue, ZxValue);
static int text_core(ZxRuntime *, unsigned, ZxValue, const ZxValue *, size_t,
                     ZxValue *);
static int array_core(ZxRuntime *, unsigned, ZxValue, const ZxValue *, size_t,
                      ZxValue *);
static int view_core(ZxRuntime *, unsigned, ZxValue, const ZxValue *, size_t,
                     ZxValue *);
static int typed_array_object(ZxValue);
static ZxValue array_iterator(ZxRuntime *, unsigned, ZxValue);
static ZxValue array_text(ZxRuntime *, ZxValue);
static int text_pattern(ZxRuntime *, unsigned, ZxValue, ZxValue, const ZxValue *,
                        size_t, ZxValue *);

static int method_kind(int type) {
  return type == ZX_NUMBER     ? CORE_NUMBER / CORE_KIND
         : type == ZX_STRING   ? CORE_TEXT / CORE_KIND
         : type == ZX_ARRAY    ? CORE_ARRAY / CORE_KIND
         : type == ZX_USERDATA ? CORE_VIEW / CORE_KIND
                               : -1;
}

static int value_kind(ZxValue v) {
  return v.type == ZX_USERDATA && !typed_array_object(v) ? -1 : method_kind(v.type);
}

/* Images register a few names, so a short probe from the hash finds one. */
static ZxMethodEntry *method_slot(const ZxRuntime *r, int kind, ZxValue name) {
  if (!r->method_capacity || name.type != ZX_STRING) {
    return NULL;
  }
  size_t mask = r->method_capacity - 1;
  size_t at = (zx_property_hash(name.heap) + (size_t)kind * 31) & mask;
  while (r->methods[at].name.type == ZX_STRING &&
         ((int)(r->methods[at].core / CORE_KIND) != kind ||
          (r->methods[at].name.heap != name.heap &&
           !same_string(r->methods[at].name.heap, name.heap)))) {
    at = (at + 1) & mask;
  }
  return &r->methods[at];
}

static const ZxMethodEntry *method_find(const ZxRuntime *r, int kind, ZxValue name) {
  const ZxMethodEntry *entry = kind < 0 ? NULL : method_slot(r, kind, name);
  return entry && entry->name.type == ZX_STRING ? entry : NULL;
}

static ZxMethodEntry *method_add(ZxRuntime *r, int kind, ZxValue name) {
  if ((r->method_count + 1) * 2 > r->method_capacity) {
    ZxMethodEntry *old = r->methods;
    size_t count = r->method_capacity;
    r->method_capacity = count ? count * 2 : 16;
    r->methods = allocate(r->method_capacity * sizeof *old);
    for (size_t i = 0; i < count; i++) {
      if (old[i].name.type == ZX_STRING) {
        *method_slot(r, (int)(old[i].core / CORE_KIND), old[i].name) = old[i];
      }
    }
    free(old);
  }
  ZxMethodEntry *entry = method_slot(r, kind, name);
  if (entry->name.type != ZX_STRING) {
    r->method_count++;
    entry->name = name;
  }
  return entry;
}

/* Whether numeric views have the array operation CORE too. */
static int view_shares(unsigned core) {
  return core >= CORE_ARRAY && core <= CORE_ARRAY_TEXT && core != CORE_ARRAY_FLAT_MAP &&
         core != CORE_ARRAY_FLAT && core != CORE_ARRAY_CONCAT &&
         (core < CORE_ARRAY_TO_SPLICED || core > CORE_ARRAY_SPLICE);
}

static void method_register(ZxRuntime *r, unsigned core, ZxValue name, unsigned length,
                            ZxValue other) {
  int kind = (int)(core / CORE_KIND);
  if (kind >= CORE_KINDS) {
    zx_error("METHOD_DEFINE names an unknown core operation");
  }
  ZxMethodEntry *entry = method_add(r, kind, name);
  entry->core = core;
  entry->length = length;
  if (other.type == ZX_FUNCTION) {
    entry->other = other;
  }
  method_publish(r, entry);
  /* One name in an image serves both kinds of lists. */
  if (view_shares(core) && !method_find(r, CORE_VIEW / CORE_KIND, name)) {
    method_register(r, core + CORE_KIND, name, length, zx_void());
  }
}

/* A text that lists methods without a function of the source language: a name,
 * and then the core number and the length as units from 256 up. */
static void method_list(ZxRuntime *r, ZxValue list) {
  const uint16_t *text = list.heap->text;
  for (size_t start = 0, i = 0; i < list.heap->length; i++) {
    if (text[i] >= 256) {
      if (i + 1 == list.heap->length || text[i + 1] < 256 || i == start) {
        zx_error("METHOD_DEFINE has an incomplete list");
      }
      method_register(r, text[i] - 256u, zx_string(r, text + start, i - start),
                      text[i + 1] - 256u, zx_void());
      start = ++i + 1;
    }
  }
}

/* METHOD_DEFINE core, name, length, other, repeated. A later call can supply the
 * language's function for a name that has only its core operation. */
static ZxValue method_define(ZxRuntime *r, const ZxValue *args, size_t n) {
  if (n == 1 && args[0].type == ZX_STRING) {
    method_list(r, args[0]);
    return zx_void();
  }
  for (size_t i = 0; i + 4 <= n; i += 4) {
    double core = args[i].type == ZX_NUMBER ? args[i].number : -1;
    double length = args[i + 2].type == ZX_NUMBER ? args[i + 2].number : -1;
    if (!(core >= 0 && core < CORE_KINDS * CORE_KIND) || core != trunc(core) ||
        args[i + 1].type != ZX_STRING || !(length >= 0 && length < 256)) {
      zx_error("METHOD_DEFINE takes a core number, a name, a length and a function");
    }
    method_register(r, (unsigned)core, args[i + 1], (unsigned)length, args[i + 3]);
  }
  return zx_void();
}

static void methods_mark(const ZxRuntime *r, void (*mark)(ZxValue)) {
  for (size_t i = 0; i < r->method_capacity; i++) {
    if (r->methods[i].name.type == ZX_STRING) {
      mark(r->methods[i].name);
      mark(r->methods[i].other);
    }
  }
}

/* The text of a number: shortest or in a radix, or with a given number of
 * digits. A missing operand selects the shortest text or no fraction. */
static int number_core(ZxRuntime *r, unsigned core, double number, const ZxValue *args,
                       size_t n, ZxValue *out) {
  if (core == CORE_NUMBER_SELF) {
    *out = zx_number(number);
    return 1;
  }
  int omitted = !n || args[0].type == ZX_VOID;
  if (!omitted && args[0].type != ZX_NUMBER) {
    return 0;
  }
  double digits = omitted ? 0 : args[0].number;
  switch (core) {
  case CORE_NUMBER_RADIX:
    *out = zx_radix_string(r, number, omitted ? 10 : digits);
    return 1;
  case CORE_NUMBER_FIXED:
    *out = zx_number_string(r, number, digits, 1, 0);
    return 1;
  case CORE_NUMBER_EXPONENT:
    *out = zx_number_string(r, number, digits, 0, omitted ? -1 : 1);
    return 1;
  case CORE_NUMBER_PRECISION:
    *out = omitted ? zx_text(r, zx_number(number))
                   : zx_number_string(r, number, digits, 0, 0);
    return 1;
  default:
    return 0;
  }
}

static ZxValue method_apply(ZxRuntime *r, const ZxMethodEntry *entry, ZxValue receiver,
                            const ZxValue *args, size_t n) {
  ZxValue out = zx_void();
  int kind = (int)(entry->core / CORE_KIND);
  if (kind == CORE_VIEW / CORE_KIND) {
    if (typed_array_object(receiver) &&
        view_core(r, entry->core, receiver, args, n, &out)) {
      return out;
    }
  } else if (receiver.type == ZX_ARRAY && method_types[kind] == ZX_ARRAY) {
    if (array_core(r, entry->core, receiver, args, n, &out)) {
      return out;
    }
  } else if (receiver.type == method_types[kind]) {
    if (receiver.type == ZX_STRING
            ? text_core(r, entry->core, receiver, args, n, &out) ||
                  (!getenv("ZIRAN_REGEXP_MODULE") &&
                   text_pattern(r, entry->core, receiver, entry->name, args, n, &out))
            : number_core(r, entry->core, receiver.number, args, n, &out)) {
      return out;
    }
  } else if (entry->core >= CORE_ARRAY_KEYS && entry->core <= CORE_ARRAY_ENTRIES) {
    /* The iterator reads any object by its length and its positions. */
    return array_iterator(r, entry->core, receiver);
  }
  if (entry->other.type != ZX_FUNCTION) {
    char *name = zx_to_utf8(r, entry->name);
    char message[160];
    snprintf(message, sizeof message, "'%.60s' does not accept these operands here",
             name);
    free(name);
    property_error(r, message);
  }
  /* The method itself is an operand too: its name can lead to a replacement. */
  ZxValue operands[] = {receiver, zx_void(), zx_void()};
  ZxRoots roots = {r->roots, operands, 3};
  r->roots = &roots;
  operands[1] = zx_array(r, args, n);
  operands[2] = sequence_member(r, method_types[kind], zx_void(), entry->name);
  out = zx_call(r, entry->other, operands, 3);
  r->roots = roots.parent;
  return out;
}
