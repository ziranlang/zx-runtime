/* Insertion order is independent of the hash buckets. A deleted slot is
 * skipped by live iterators. Reinserting a key appends a new slot. */
typedef struct {
  ZxValue key, value, token;
  size_t next;
  int live;
} CollectionEntry;

typedef struct Collection Collection;

struct Collection {
  CollectionEntry *entries;
  size_t *buckets, capacity, used, size;
  /* Raised by every write, so a copy can tell whether it is current. */
  uint64_t changes;
  int kind;
  ZxValue cleanup;
  Collection *weak_next;
};

static void collection_free(void *data) {
  Collection *c = data;
  free(c->entries);
  free(c->buckets);
  free(c);
}

static void collection_trace(void *data, void (*mark)(ZxValue)) {
  Collection *c = data;
  mark(c->cleanup);
  for (size_t i = 0; i < c->used; i++) {
    CollectionEntry *e = &c->entries[i];
    if (!e->live) {
      continue;
    }
    if (c->kind == ZX_BUILTIN_MAP || c->kind == ZX_BUILTIN_SET) {
      mark(e->key);
      mark(e->value);
    } else if (c->kind == ZX_BUILTIN_FINALIZATION_REGISTRY) {
      mark(e->value);
    }
  }
}

static const ZxClass collection_classes[] = {
    {"Map", collection_free, collection_trace},
    {"Set", collection_free, collection_trace},
    {"WeakMap", collection_free, collection_trace},
    {"WeakSet", collection_free, collection_trace},
    {"WeakRef", collection_free, collection_trace},
    {"FinalizationRegistry", collection_free, collection_trace}};

static const char *zx_collection_name(int index) {
  const int count = sizeof collection_classes / sizeof *collection_classes;
  return index < count ? collection_classes[index].name : NULL;
}

int zx_collection_kind(ZxValue value) {
  if (value.type != ZX_USERDATA) {
    return 0;
  }
  uintptr_t offset =
      (uintptr_t)value.heap->userdata_class - (uintptr_t)collection_classes;
  return offset < sizeof collection_classes
             ? ZX_BUILTIN_MAP + (int)(offset / sizeof *collection_classes)
             : 0;
}

ZxValue zx_collection_new(ZxRuntime *r, int kind) {
  if (kind < ZX_BUILTIN_MAP || kind > ZX_BUILTIN_FINALIZATION_REGISTRY) {
    zx_error("invalid collection kind");
  }
  Collection *c = allocate(sizeof *c);
  c->kind = kind;
  const ZxClass *cls = &collection_classes[kind - ZX_BUILTIN_MAP];
  ZxValue result = zx_userdata(r, cls, c, zx_void());
  result.heap->items[1] = stored_parent(r, PARENT_TABLES + kind - ZX_BUILTIN_MAP);
  return result;
}

static size_t collection_hash(ZxValue key) {
  if (key.type == ZX_STRING) {
    return zx_property_hash(key.heap);
  }
  /* SameValueZero folds both signs of zero and all NaN payloads. */
  uint64_t bits = 0;
  if (zx_is_reference(key)) {
    bits = big_data(key) ? big_low64(big_data(key)) : (uintptr_t)key.heap;
  } else if (key.type == ZX_NUMBER && key.number != 0 && !isnan(key.number)) {
    memcpy(&bits, &key.number, sizeof bits);
  }
  bits ^= (unsigned)key.type;
  bits ^= bits >> 33;
  bits *= UINT64_C(0xff51afd7ed558ccd);
  return (size_t)(bits ^ (bits >> 33));
}

/* FNV-1a over code points. A lone surrogate counts as itself, and the empty text
 * has the hash 0. */
static uint32_t text_hash(ZxValue text) {
  uint32_t hash = text.heap->length ? UINT32_C(2166136261) : 0;
  for (size_t i = 0; i < text.heap->length; ++i) {
    uint32_t code = text.heap->text[i];
    if (code >= 0xd800 && code <= 0xdbff && i + 1 < text.heap->length) {
      uint32_t low = text.heap->text[i + 1];
      if (low >= 0xdc00 && low <= 0xdfff) {
        code = 0x10000 + ((code - 0xd800) << 10) + low - 0xdc00;
        ++i;
      }
    }
    hash = (hash ^ code) * UINT32_C(16777619);
  }
  return hash;
}

static int same_key(ZxValue a, ZxValue b) {
  return equal(a, b) || (a.type == ZX_NUMBER && b.type == ZX_NUMBER &&
                         isnan(a.number) && isnan(b.number));
}

static CollectionEntry *collection_find(Collection *c, ZxValue key) {
  if (!c->size) {
    return NULL;
  }
  /* A dense integer key often coincides with its insertion ordinal. Test
     the actual live key, since deletions and mixed keys break that relation. */
  if (key.type == ZX_NUMBER && key.number >= 0 && key.number < c->used &&
      (size_t)key.number == key.number) {
    CollectionEntry *e = c->entries + (size_t)key.number;
    if (e->live && e->key.type == ZX_NUMBER && e->key.number == key.number) {
      return e;
    }
  }
  if (!c->buckets) {
    return NULL;
  }
  size_t at = c->buckets[collection_hash(key) & (c->capacity - 1)];
  while (at) {
    CollectionEntry *e = &c->entries[at - 1];
    if (e->live && same_key(e->key, key)) {
      return e;
    }
    at = e->next;
  }
  return NULL;
}

/* Return presence separately. A missing key still has to raise the language's
   own exception and a present undefined value is a successful lookup. */
ZxValue *zx_map_slot(ZxValue receiver, ZxValue key) {
  if (zx_collection_kind(receiver) != ZX_BUILTIN_MAP) {
    return NULL;
  }
  CollectionEntry *entry = collection_find(receiver.heap->data, key);
  return entry ? &entry->value : NULL;
}

/* Compiled loops write through a slot. No reader can run between this call and
   their writes. */
void zx_map_written(const ZxHeap *h) {
  if (h->type == ZX_USERDATA) {
    ((Collection *)h->data)->changes++;
  }
}

int zx_map_read(ZxValue receiver, ZxValue key, ZxValue *out) {
  ZxValue *slot = zx_map_slot(receiver, key);
  if (!slot) {
    return 0;
  }
  *out = *slot;
  return 1;
}

static void collection_delete(Collection *c, CollectionEntry *e) {
  c->changes++;
  e->live = 0;
  e->key = e->value = e->token = zx_void();
  c->size--;
}

/* Weak collections have no iterators, so the slots of collected keys can go.
   Without this every collection would visit all keys the table ever had. */
static int collection_compact(Collection *c) {
  if (c->kind < ZX_BUILTIN_WEAK_MAP || c->size > c->used / 2) {
    return 0;
  }
  size_t used = 0;
  for (size_t i = 0; i < c->used; i++) {
    if (c->entries[i].live) {
      c->entries[used++] = c->entries[i];
    }
  }
  c->used = used;
  free(c->buckets);
  c->buckets = NULL;
  return 1;
}

static void collection_append(Collection *c, ZxValue key, ZxValue value,
                              ZxValue token) {
  c->changes++;
  int grow = c->used == c->capacity;
  if (grow && c->capacity && collection_compact(c)) {
    grow = 0;
  }
  if (grow) {
    if (c->capacity > SIZE_MAX / 2 / sizeof(CollectionEntry)) {
      zx_error("collection too large");
    }
    size_t capacity = c->capacity ? c->capacity * 2 : 8;
    CollectionEntry *entries = realloc(c->entries, capacity * sizeof *entries);
    if (!entries) {
      zx_error("out of memory");
    }
    c->entries = entries;
    c->capacity = capacity;
  }
  /* While every live key is its insertion ordinal, the insertion array is
     already a complete index. On the first mismatch, including reinsertion
     into a deleted position, index all live entries in one pass. */
  if (!c->buckets && key.type == ZX_NUMBER && key.number == c->used) {
    c->entries[c->used++] = (CollectionEntry){key, value, token, 0, 1};
    c->size++;
    return;
  }
  if (grow || !c->buckets) {
    size_t capacity = c->capacity;
    CollectionEntry *entries = c->entries;
    size_t *buckets = allocate(capacity * sizeof *buckets);
    for (size_t i = 0; i < c->used; i++) {
      if (!entries[i].live) {
        continue;
      }
      size_t slot = collection_hash(entries[i].key) & (capacity - 1);
      entries[i].next = buckets[slot];
      buckets[slot] = i + 1;
    }
    free(c->buckets);
    c->buckets = buckets;
  }
  size_t slot = collection_hash(key) & (c->capacity - 1);
  c->entries[c->used] = (CollectionEntry){key, value, token, c->buckets[slot], 1};
  c->buckets[slot] = ++c->used;
  c->size++;
}

/* The trace has checked the receiver class. A store may append within
   reserved space. Never move the entries or run user code during a batch. */
ZxValue *zx_map_number(const ZxHeap *h, double index, int *inserted) {
  Collection *c = h->data;
  ZxValue key = {ZX_NUMBER, .number = index == 0 ? 0 : index};
  CollectionEntry *e = collection_find(c, key);
  if (e) {
    return &e->value;
  }
  if (!inserted || c->used == c->capacity || (!c->buckets && index != c->used)) {
    return NULL;
  }
  collection_append(c, key, (ZxValue){ZX_NUMBER, .number = 0}, (ZxValue){0});
  *inserted = 1;
  return &c->entries[c->used - 1].value;
}

/* No other mutation can have occurred after the last complete store. Its
   insertion is still the bucket head and the final insertion-order entry. */
void zx_map_undo_insert(ZxHeap *h) {
  Collection *c = h->data;
  CollectionEntry *e = c->entries + --c->used;
  if (c->buckets) {
    c->buckets[collection_hash(e->key) & (c->capacity - 1)] = e->next;
  }
  --c->size;
}

static ZxValue table_changes(const ZxValue *args, size_t n) {
  if (n != 1 || !zx_collection_kind(args[0])) {
    zx_error("a change count requires a Map or Set");
  }
  return zx_number((double)((Collection *)args[0].heap->data)->changes);
}

static int weak_key(ZxValue key) {
  return key.type == ZX_OBJECT || key.type == ZX_ARRAY || key.type == ZX_FUNCTION ||
         (key.type == ZX_USERDATA && !big_data(key) &&
          (!symbol_data(key) || !symbol_data(key)->registered));
}

void zx_collection_insert(ZxValue receiver, ZxValue key, ZxValue value) {
  if (!zx_collection_kind(receiver)) {
    zx_error("invalid collection receiver");
  }
  Collection *c = receiver.heap->data;
  if (c->kind >= ZX_BUILTIN_WEAK_MAP && !weak_key(key)) {
    zx_error("a weak reference requires an object");
  }
  if (key.type == ZX_NUMBER && key.number == 0) {
    key = zx_number(0);
  }
  if (c->kind == ZX_BUILTIN_SET) {
    value = key;
  }
  if (c->kind == ZX_BUILTIN_WEAK_SET || c->kind == ZX_BUILTIN_WEAK_REF) {
    value = zx_void();
  }
  CollectionEntry *e = collection_find(c, key);
  if (e) {
    c->changes++;
    e->value = value;
  } else {
    collection_append(c, key, value, zx_void());
  }
}

int zx_collection_next(ZxValue receiver, size_t *cursor, ZxValue *key, ZxValue *value) {
  int kind = zx_collection_kind(receiver);
  if (kind != ZX_BUILTIN_MAP && kind != ZX_BUILTIN_SET) {
    return 0;
  }
  Collection *c = receiver.heap->data;
  while (*cursor < c->used) {
    CollectionEntry *e = &c->entries[(*cursor)++];
    if (!e->live) {
      continue;
    }
    *key = e->key;
    *value = e->value;
    return 1;
  }
  return 0;
}

static ZxValue collection_advance(ZxRuntime *r, ZxValue fn, const ZxValue *args,
                                  size_t count) {
  (void)args;
  (void)count;
  ZxValue *state = fn.heap->items;
  size_t cursor = (size_t)state[1].number;
  ZxValue key, value, item = zx_void();
  int more = zx_collection_next(state[0], &cursor, &key, &value);
  if (more) {
    state[1] = zx_number(cursor);
    ZxValue pair[] = {key, value};
    item = state[2].number == CORE_TABLE_KEYS     ? key
           : state[2].number == CORE_TABLE_VALUES ? value
                                                  : zx_array(r, pair, 2);
  } else {
    state[0] = zx_void();
  }
  return iterator_step(r, !more, item);
}

/* CORE is the operation that gives keys, values or pairs of both. */
static ZxValue collection_iterator(ZxRuntime *r, ZxValue source, unsigned core) {
  ZxValue captures[] = {source, zx_number(0), zx_number(core)};
  int kind = zx_collection_kind(source) == ZX_BUILTIN_MAP ? ITER_MAP : ITER_SET;
  return iterator_object(r, kind,
                         zx_native_closure(r, collection_advance, captures, 3));
}

static int iterator_read(ZxRuntime *, ZxValue, ZxValue *);
static void methods_publish(ZxRuntime *, int, ZxValue);

/* Whether something can have replaced the method ENTRY of this table. */
static int table_overrides(ZxRuntime *r, ZxValue table, const ZxMethodEntry *entry) {
  if (image_parents(r)) {
    return table.heap->items[2].type != ZX_VOID || table.heap->items[1].type != ZX_VOID;
  }
  return table.heap->items[2].type != ZX_VOID ||
         table.heap->items[1].type != ZX_OBJECT ||
         table.heap->items[1].heap != entry->fields;
}

/* Check the method without allocation, accessors or prototype walks. */
int zx_trace_map_method(ZxRuntime *r, ZxValue receiver, ZxValue key, int write) {
  if (r->depth >= ZX_CALL_DEPTH - 8 || zx_collection_kind(receiver) != ZX_BUILTIN_MAP) {
    return 0;
  }
  const ZxMethodEntry *entry = method_find(r, CORE_TABLE / CORE_KIND, key);
  return entry && entry->core == (write ? CORE_TABLE_SET : CORE_TABLE_GET) &&
         !table_overrides(r, receiver, entry) && method_in_place(r, entry);
}

static ZxValue table_put(ZxRuntime *r, ZxValue table, ZxValue key, ZxValue value) {
  if (((Collection *)table.heap->data)->kind >= ZX_BUILTIN_WEAK_MAP && !weak_key(key)) {
    property_error(r, "invalid weak collection key");
  }
  zx_collection_insert(table, key, value);
  return table;
}

static void table_watch(ZxRuntime *r, Collection *c, const ZxValue *args, size_t n) {
  ZxValue key = n ? args[0] : zx_void(), value = n > 1 ? args[1] : zx_void();
  ZxValue token = n > 2 ? args[2] : zx_void();
  if (!weak_key(key) || equal(key, value) ||
      (token.type != ZX_VOID && !weak_key(token))) {
    property_error(r, "invalid finalization registration");
  }
  collection_append(c, key, value, token);
}

static int table_unwatch(ZxRuntime *r, Collection *c, ZxValue token) {
  if (!weak_key(token)) {
    property_error(r, "invalid unregister token");
  }
  size_t before = c->size;
  for (size_t i = 0; i < c->used; i++) {
    CollectionEntry *e = &c->entries[i];
    if (e->live && equal(e->token, token)) {
      collection_delete(c, e);
    }
  }
  return before != c->size;
}

/* Calls a function with the value, the key and the table of each entry. */
static void table_each(ZxRuntime *r, ZxValue table, const ZxValue *args, size_t n) {
  if (!n || args[0].type != ZX_FUNCTION) {
    property_error(r, "expected a function to call");
  }
  size_t cursor = 0;
  ZxValue call[] = {zx_void(), zx_void(), table};
  while (zx_collection_next(table, &cursor, &call[1], &call[0])) {
    if (n > 1 && args[1].type != ZX_VOID) {
      invoke_with_receiver(r, args[0], args[1], call, 3);
    } else {
      array_callback(r, args[0], call, 3);
    }
  }
}

/* Every class shares one body. It checks the class of the receiver supplied at the
 * call site, also for borrowed methods. */
static ZxValue table_core(ZxRuntime *r, unsigned core, ZxValue table,
                          const ZxValue *args, size_t n) {
  if (value_kind(table) != (int)(core / CORE_KIND)) {
    property_error(r, "incompatible collection receiver");
  }
  Collection *c = table.heap->data;
  ZxValue key = n ? args[0] : zx_void();
  CollectionEntry *e;
  switch (core % CORE_KIND + CORE_TABLE) {
  case CORE_TABLE_GET:
    e = collection_find(c, key);
    return e ? e->value : zx_void();
  case CORE_TABLE_SET:
  case CORE_TABLE_ADD:
    return table_put(r, table, key, n > 1 ? args[1] : zx_void());
  case CORE_TABLE_HAS:
    return zx_boolean(collection_find(c, key) != NULL);
  case CORE_TABLE_DELETE:
    e = collection_find(c, key);
    if (e) {
      collection_delete(c, e);
    }
    return zx_boolean(e != NULL);
  case CORE_TABLE_CLEAR:
    for (size_t i = 0; i < c->used; i++) {
      if (c->entries[i].live) {
        collection_delete(c, &c->entries[i]);
      }
    }
    return zx_void();
  case CORE_TABLE_SIZE:
    return zx_number(c->size);
  case CORE_TABLE_EACH:
    table_each(r, table, args, n);
    return zx_void();
  case CORE_TABLE_KEYS:
  case CORE_TABLE_VALUES:
  case CORE_TABLE_ENTRIES:
    return collection_iterator(r, table, core % CORE_KIND + CORE_TABLE);
  case CORE_TABLE_DEREF:
    return c->size ? c->entries[0].key : zx_void();
  case CORE_TABLE_REGISTER:
    table_watch(r, c, args, n);
    return zx_void();
  default:
    return zx_boolean(table_unwatch(r, c, key));
  }
}

/* A map repeats its pairs and a set its values, also where no code names these. */
static void table_methods(ZxRuntime *r, ZxValue proto, int kind) {
  int owner = PARENT_TABLES + kind - ZX_BUILTIN_MAP;
  if (kind == ZX_BUILTIN_MAP || kind == ZX_BUILTIN_SET) {
    int set = kind == ZX_BUILTIN_SET;
    ZxValue key = zx_utf8(r, set ? "values" : "entries");
    ZxValue iterator = well_known_key(r, "iterator");
    int class = CORE_TABLE / CORE_KIND + set;
    if (!method_find(r, class, key)) {
      method_register(r, set ? CORE_TABLE_VALUES : CORE_TABLE_ENTRIES, key, 0,
                      zx_void());
    }
    methods_publish(r, owner, proto);
    ZxValue fn = raw_field(r, proto, key);
    put_field(r, proto, iterator, fn);
    save_state(r, proto, iterator, (PropertyState){.flags = PROP_WRITE | PROP_CONFIG});
    ZxValue keys = zx_utf8(r, "keys");
    if (set && own_field(r, proto, keys)) {
      put_field(r, proto, keys, fn);
    }
    return;
  }
  methods_publish(r, owner, proto);
}

/* Whether adding to the new table OUT does what its class does by itself. */
static int table_plain(ZxRuntime *r, ZxValue out, int kind, const ZxHeap *intrinsic) {
  int set = kind == ZX_BUILTIN_SET || kind == ZX_BUILTIN_WEAK_SET;
  ZxValue name = r->table_adders[set], proto = out.heap->items[1];
  if (image_parents(r)) {
    ZxValue known = known_prototype(r, PARENT_TABLES + kind - ZX_BUILTIN_MAP);
    intrinsic = known.heap;
    proto = proto.type == ZX_VOID ? known : proto;
    if (proto.type == ZX_VOID) {
      return 1; /* Nobody can have changed a parent that was never made. */
    }
  }
  if (proto.type != ZX_OBJECT || proto.heap != intrinsic) {
    return 0;
  }
  if (name.type != ZX_STRING) {
    return 1; /* No code can have named it. */
  }
  const ZxMethodEntry *entry =
      method_find(r, CORE_TABLE / CORE_KIND + kind - ZX_BUILTIN_MAP, name);
  return own_field(r, proto, name) &&
         method_intrinsic(r, raw_field(r, proto, name), entry);
}

/* Lets the source language continue. RECORD is an open iterator and ITEM what it gave,
 * or both are nothing and the language opens SOURCE itself. */
static ZxValue table_fill(ZxRuntime *r, ZxValue out, ZxValue source, ZxValue record,
                          ZxValue item) {
  if (r->table_fill.type != ZX_FUNCTION) {
    property_error(r, record.type == ZX_VOID
                          ? "this table's own way to add entries is not available here"
                          : "expected an array of a key and a value");
  }
  int kind = zx_collection_kind(out);
  ZxValue operands[] = {
      out, source, record, item,
      zx_boolean(kind == ZX_BUILTIN_MAP || kind == ZX_BUILTIN_WEAK_MAP)};
  return zx_call(r, r->table_fill, operands, 5);
}

/* Keep the record reachable across a protected call. iterator_read marks it
 * done on a failed step, so only errors processing a yielded item close it. */
static ZxValue table_collect(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  (void)fn;
  (void)n;
  ZxValue out = args[0], record = args[1], live[2] = {zx_void(), zx_void()};
  int kind = zx_collection_kind(out);
  int pairs = kind == ZX_BUILTIN_MAP || kind == ZX_BUILTIN_WEAK_MAP;
  ZxRoots roots = {r->roots, live, 2};
  r->roots = &roots;
  while (iterator_read(r, record, live)) {
    if (!pairs) {
      table_put(r, out, live[0], zx_void());
    } else if (live[0].type == ZX_ARRAY) {
      live[1] = zx_get(r, live[0], zx_number(0));
      table_put(r, out, live[1], zx_get(r, live[0], zx_number(1)));
    } else {
      table_fill(r, out, zx_void(), record, live[0]);
      break;
    }
  }
  r->roots = roots.parent;
  return out;
}

static void collection_input(ZxRuntime *r, int id, const ZxValue *args, size_t n) {
  ZxValue input = n ? args[0] : zx_void();
  if (id == ZX_BUILTIN_WEAK_REF && !weak_key(input)) {
    property_error(r, "a weak reference requires an object or unregistered symbol");
  }
  if (id == ZX_BUILTIN_FINALIZATION_REGISTRY && input.type != ZX_FUNCTION) {
    property_error(r, "expected a finalizer");
  }
}

static ZxValue collection_create(ZxRuntime *r, int id, ZxValue prototype,
                                 const ZxValue *args, size_t n) {
  collection_input(r, id, args, n);
  ZxValue input = n ? args[0] : zx_void();
  ZxValue out = zx_collection_new(r, id);
  const ZxHeap *intrinsic = out.heap->items[1].heap;
  if (proxy_object(prototype) &&
      !(image_parents(r) &&
        equal(prototype, known_prototype(r, PARENT_TABLES + id - ZX_BUILTIN_MAP)))) {
    out.heap->items[1] = prototype;
  }
  if (id == ZX_BUILTIN_FINALIZATION_REGISTRY) {
    ((Collection *)out.heap->data)->cleanup = input;
    return out;
  }
  if (id == ZX_BUILTIN_WEAK_REF) {
    zx_collection_insert(out, input, zx_void());
    return out;
  }
  if (input.type == ZX_NULL || input.type == ZX_VOID) {
    return out;
  }
  ZxValue live[] = {out, zx_void()}, result;
  ZxRoots roots = {r->roots, live, 2};
  r->roots = &roots;
  if (!table_plain(r, out, id, intrinsic)) {
    table_fill(r, out, input, zx_void(), zx_void());
  } else {
    live[1] = iterator_open(r, input, 1);
    ZxValue collect = zx_native_closure(r, table_collect, NULL, 0);
    if (!zx_protected_call(r, collect, live, 2, &result)) {
      close_and_throw(r, live[1], result);
    }
  }
  r->roots = roots.parent;
  return out;
}

/* Iterate ephemerons to a fixed point: a weak map's value is reachable only
 * while its key is independently reachable. Finalizer targets and tokens are
 * weak, but the held value remains strong until cleanup runs. */
static void collection_mark_values(Collection *list, void (*mark)(ZxValue)) {
  for (Collection *c = list; c; c = c->weak_next) {
    if (c->kind != ZX_BUILTIN_WEAK_MAP) {
      continue;
    }
    for (size_t i = 0; i < c->used; i++) {
      CollectionEntry *e = &c->entries[i];
      if (e->live && e->key.heap->mark) {
        mark(e->value);
      }
    }
  }
}

static void collection_clear_weak(ZxRuntime *r, Collection *list, ZxValue *queue) {
  for (Collection *c = list; c; c = c->weak_next) {
    for (size_t i = 0; i < c->used; i++) {
      CollectionEntry *e = &c->entries[i];
      if (!e->live) {
        continue;
      }
      if (e->token.heap && !e->token.heap->mark) {
        e->token = zx_void();
      }
      if (e->key.heap->mark) {
        continue;
      }
      if (c->kind == ZX_BUILTIN_FINALIZATION_REGISTRY) {
        if (queue->type == ZX_VOID) {
          *queue = zx_array(r, NULL, 0);
        }
        zx_set(r, *queue, zx_number(queue->heap->length), c->cleanup);
        zx_set(r, *queue, zx_number(queue->heap->length), e->value);
      }
      collection_delete(c, e);
    }
  }
}

static void collection_cleanup(ZxRuntime *r, ZxValue queue) {
  if (queue.type == ZX_VOID) {
    return;
  }
  ZxRoots roots = {r->roots, &queue, 1};
  r->roots = &roots;
  for (size_t i = 0; i < queue.heap->length; i += 2) {
    ZxValue *pair = queue.heap->items + i;
#ifndef ZX_NO_ASYNC
    zx_async_call(r, pair[0], pair + 1, 1);
#else
    ZxValue result;
    zx_protected_call(r, pair[0], pair + 1, 1, &result);
#endif
  }
  r->roots = roots.parent;
}
