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
  /* Keyed tables. An image names each operation once, and the runner registers it for
   * those of the six classes that have it, each of which has CORE_KIND numbers. */
  CORE_TABLE = 4 * CORE_KIND,
  CORE_TABLE_GET = CORE_TABLE,
  CORE_TABLE_SET,
  CORE_TABLE_ADD,
  CORE_TABLE_HAS,
  CORE_TABLE_DELETE,
  CORE_TABLE_CLEAR,
  CORE_TABLE_SIZE, /* An accessor, unlike all others. */
  CORE_TABLE_EACH,
  CORE_TABLE_KEYS,
  CORE_TABLE_VALUES,
  CORE_TABLE_ENTRIES,
  CORE_TABLE_DEREF,
  CORE_TABLE_REGISTER,
  CORE_TABLE_UNREGISTER,
  /* No method: fills a new table where that takes the source language's rules. */
  CORE_TABLE_FILL,
  CORE_KINDS = 4 + 6
};

/* Values without a parent of their own share the one of their kind. The numbers are
 * those of ZX01's parents: keyed tables, buffers and errors follow the order of the
 * builtins that make them. Slot 0 of a realm's parents holds a record of all others by
 * name. */
enum {
  PARENT_OTHERS,
  PARENT_RECORD,
  PARENT_LIST,
  PARENT_FUNCTION,
  PARENT_ASYNC_FUNCTION,
  PARENT_GENERATOR_FUNCTION,
  PARENT_ASYNC_GENERATOR_FUNCTION,
  PARENT_BOOLEAN,
  PARENT_NUMBER,
  PARENT_TEXT,
  PARENT_BIG,
  PARENT_SYMBOL,
  PARENT_AWAITABLE,
  PARENT_ITERATOR,
  PARENT_ASYNC_ITERATOR,
  PARENT_GENERATOR,
  PARENT_ASYNC_GENERATOR,
  PARENT_VIEW,
  PARENT_ITERATORS = 19, /* plus an IteratorKind */
  PARENT_TABLES = 32,
  PARENT_VIEWS = 48, /* plus a view kind */
  PARENT_ERRORS = 64,
  PARENT_COUNT = 73
};

static const unsigned char method_owners[] = {
    PARENT_NUMBER,     PARENT_TEXT,       PARENT_LIST,       PARENT_VIEW,
    PARENT_TABLES,     PARENT_TABLES + 1, PARENT_TABLES + 2, PARENT_TABLES + 3,
    PARENT_TABLES + 4, PARENT_TABLES + 5};
static const int method_types[] = {ZX_NUMBER, ZX_STRING, ZX_ARRAY, ZX_USERDATA};

enum {
  TABLE_MAP = 1,
  TABLE_SET = 2,
  TABLE_WEAK_MAP = 4,
  TABLE_WEAK_SET = 8,
  TABLE_REFERENCE = 16,
  TABLE_REGISTRY = 32,
  TABLE_MAPS = TABLE_MAP | TABLE_WEAK_MAP,
  TABLE_SETS = TABLE_SET | TABLE_WEAK_SET,
  TABLE_ANY = TABLE_MAPS | TABLE_SETS,
  TABLE_LISTS = TABLE_MAP | TABLE_SET
};

/* The classes that have each operation of keyed tables. */
static const unsigned char table_classes[] = {
    TABLE_MAPS,  TABLE_MAPS,      TABLE_SETS,     TABLE_ANY,     TABLE_ANY,
    TABLE_LISTS, TABLE_LISTS,     TABLE_LISTS,    TABLE_LISTS,   TABLE_LISTS,
    TABLE_LISTS, TABLE_REFERENCE, TABLE_REGISTRY, TABLE_REGISTRY};

static int method_owner(unsigned core) {
  return core >= CORE_VIEW_BASE64 && core < CORE_TABLE
             ? PARENT_VIEWS + ZX_TA_U8
             : method_owners[core / CORE_KIND];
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
static ZxValue table_core(ZxRuntime *, unsigned, ZxValue, const ZxValue *, size_t);
static ZxValue array_iterator(ZxRuntime *, unsigned, ZxValue);
static ZxValue array_text(ZxRuntime *, ZxValue);

static int method_kind(int type) {
  return type == ZX_NUMBER     ? CORE_NUMBER / CORE_KIND
         : type == ZX_STRING   ? CORE_TEXT / CORE_KIND
         : type == ZX_ARRAY    ? CORE_ARRAY / CORE_KIND
         : type == ZX_USERDATA ? CORE_VIEW / CORE_KIND
                               : -1;
}

static int value_kind(ZxValue v) {
  if (v.type != ZX_USERDATA || typed_array_object(v)) {
    return method_kind(v.type);
  }
  int table = zx_collection_kind(v);
  return table ? CORE_TABLE / CORE_KIND + table - ZX_BUILTIN_MAP : -1;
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
  zx_parents_changed(r);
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

static void table_register(ZxRuntime *r, unsigned core, ZxValue name, unsigned length,
                           ZxValue other) {
  unsigned operation = core - CORE_TABLE;
  if (core == CORE_TABLE_FILL) {
    r->table_fill = other;
    return;
  }
  if (operation >= sizeof table_classes) {
    zx_error("METHOD_DEFINE names an unknown core operation");
  }
  for (unsigned i = 0; i < CORE_KINDS - CORE_TABLE / CORE_KIND; i++) {
    if (table_classes[operation] >> i & 1) {
      ZxMethodEntry *entry = method_add(r, (int)(CORE_TABLE / CORE_KIND + i), name);
      entry->core = core + i * CORE_KIND;
      entry->length = length;
      if (core == CORE_TABLE_SET || core == CORE_TABLE_ADD) {
        r->table_adders[core == CORE_TABLE_ADD] = entry->name;
      }
      method_publish(r, entry);
    }
  }
}

static void method_register(ZxRuntime *r, unsigned core, ZxValue name, unsigned length,
                            ZxValue other) {
  int kind = (int)(core / CORE_KIND);
  if (core >= CORE_TABLE) {
    table_register(r, core, name, length, other);
    return;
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
    if (!(core >= 0 && core < CORE_TABLE + CORE_KIND) || core != trunc(core) ||
        args[i + 1].type != ZX_STRING || !(length >= 0 && length < 256)) {
      zx_error("METHOD_DEFINE takes a core number, a name, a length and a function");
    }
    method_register(r, (unsigned)core, args[i + 1], (unsigned)length, args[i + 3]);
  }
  return zx_void();
}

static void kind_functions(ZxRuntime *, int, ZxValue);

/* METHODS kind: name, core number and a function of each registered method, and what
 * only the runner can do for the kind. */
static ZxValue methods_of(ZxRuntime *r, const ZxValue *args, size_t n) {
  if (n != 1 || args[0].type != ZX_NUMBER) {
    zx_error("METHODS takes a kind of value");
  }
  ZxValue out = zx_array(r, NULL, 0);
  ZxRoots roots = {r->roots, &out, 1};
  r->roots = &roots;
  if (args[0].number >= 0 && args[0].number < PARENT_COUNT) {
    kind_functions(r, (int)args[0].number, out);
  }
  for (size_t i = 0; i < r->method_capacity; i++) {
    const ZxMethodEntry *entry = &r->methods[i];
    if (entry->name.type == ZX_STRING && method_owner(entry->core) == args[0].number) {
      /* The classes of tables share their numbers. */
      unsigned core =
          entry->core < CORE_TABLE ? entry->core : CORE_TABLE + entry->core % CORE_KIND;
      int kind = (int)(entry->core / CORE_KIND);
      zx_array_push(r, out, entry->name);
      zx_array_push(r, out, zx_number(core));
      zx_array_push(r, out, sequence_member(r, kind, zx_void(), r->methods[i].name));
    }
  }
  r->roots = roots.parent;
  return out;
}

static void methods_mark(const ZxRuntime *r, void (*mark)(ZxValue)) {
  for (size_t i = 0; i < r->method_capacity; i++) {
    if (r->methods[i].name.type == ZX_STRING) {
      mark(r->methods[i].name);
      mark(r->methods[i].other);
    }
  }
  mark(r->table_fill);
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
    ZX_ONLY_METHOD(CORE_NUMBER_RADIX);
    *out = zx_radix_string(r, number, omitted ? 10 : digits);
    return 1;
  case CORE_NUMBER_FIXED:
    ZX_ONLY_METHOD(CORE_NUMBER_FIXED);
    *out = zx_number_string(r, number, digits, 1, 0);
    return 1;
  case CORE_NUMBER_EXPONENT:
    ZX_ONLY_METHOD(CORE_NUMBER_EXPONENT);
    *out = zx_number_string(r, number, digits, 0, omitted ? -1 : 1);
    return 1;
  case CORE_NUMBER_PRECISION:
    ZX_ONLY_METHOD(CORE_NUMBER_PRECISION);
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
  if (kind >= CORE_TABLE / CORE_KIND) {
    return table_core(r, entry->core, receiver, args, n);
  }
  if (kind == CORE_VIEW / CORE_KIND) {
    if (typed_array_object(receiver) &&
        view_core(r, entry->core, receiver, args, n, &out)) {
      return out;
    }
  } else if (entry->core == CORE_ARRAY_TEXT && typed_array_object(receiver)) {
    /* Lists and numeric views have the same toString. */
    if (view_core(r, entry->core + CORE_VIEW - CORE_ARRAY, receiver, args, n, &out)) {
      return out;
    }
  } else if (receiver.type == ZX_ARRAY && method_types[kind] == ZX_ARRAY) {
    if (array_core(r, entry->core, receiver, args, n, &out)) {
      return out;
    }
  } else if (receiver.type == method_types[kind]) {
    if (receiver.type == ZX_STRING
            ? text_core(r, entry->core, receiver, args, n, &out)
            : number_core(r, entry->core, receiver.number, args, n, &out)) {
      return out;
    }
  } else if (entry->core >= CORE_ARRAY_KEYS && entry->core <= CORE_ARRAY_ENTRIES) {
    /* The iterator reads any object by its length and its positions. */
    ZX_ONLY_METHODS(CORE_ARRAY_KEYS, CORE_ARRAY_ENTRIES);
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
  operands[2] = sequence_member(r, kind, zx_void(), entry->name);
  out = zx_call(r, entry->other, operands, 3);
  r->roots = roots.parent;
  return out;
}
