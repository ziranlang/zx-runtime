/* Object operations enumerate canonical array indices first, string keys in
 * insertion order next, and symbols last. Only assignment includes symbols. */
static void *memory(size_t n) {
  void *p = malloc(n ? n : 1);
  if (!p) {
    zx_error("out of memory");
  }
  return p;
}

static uint32_t numeric_key(ZxValue key) {
  if (key.type != ZX_STRING || !key.heap->length || key.heap->length > 10 ||
      (key.heap->length > 1 && key.heap->text[0] == '0')) {
    return UINT32_MAX;
  }
  uint64_t number = 0;
  for (size_t i = 0; i < key.heap->length; i++) {
    unsigned c = key.heap->text[i];
    if (c < '0' || c > '9') {
      return UINT32_MAX;
    }
    number = number * 10 + c - '0';
  }
  return number < UINT32_MAX ? (uint32_t)number : UINT32_MAX;
}

typedef struct {
  size_t index;
  uint32_t number;
} Property;

static int order(const void *left, const void *right) {
  const Property *a = left, *b = right;
  if (a->number != b->number) {
    return a->number < b->number ? -1 : 1;
  }
  return a->index < b->index ? -1 : a->index > b->index;
}

static Property *properties(ZxValue value) {
  size_t n = value.heap->length;
  size_t first = 0;
  while (first < n && numeric_key(value.heap->keys[first]) == UINT32_MAX) {
    first++;
  }
  if (first == n) {
    return NULL;
  }
  Property *p = memory(n * sizeof *p);
  for (size_t i = 0; i < n; i++) {
    p[i] = (Property){i, i < first ? UINT32_MAX : numeric_key(value.heap->keys[i])};
  }
  qsort(p, n, sizeof *p, order);
  return p;
}

ZxValue zx_object_keys(ZxRuntime *r, ZxValue value) {
  return zx_object_names(r, value, 0);
}

ZxValue zx_object_names(ZxRuntime *r, ZxValue value, int include_hidden) {
  if (value.type == ZX_ARRAY) {
    ZxValue result = zx_array(r, NULL, 0);
    for (size_t i = 0; i < value.heap->length; i++) {
      ZxValue index = zx_number((double)i);
      if (zx_has(r, value, index)) {
        ZxValue key = zx_text(r, index);
        zx_reserve_values(r, result.heap, result.heap->length + 1);
        result.heap->items[result.heap->length++] = key;
      }
    }
    return result;
  }
  if (value.type != ZX_OBJECT) {
    zx_error("Object.keys requires a record object or array");
  }
  Property *p = properties(value);
  ZxValue result = zx_array(r, NULL, 0);
  for (size_t i = 0; i < value.heap->length; i++) {
    ZxValue key = value.heap->keys[p ? p[i].index : i];
    if (key.type == ZX_STRING && (include_hidden || zx_enumerable(r, value, key))) {
      zx_reserve_values(r, result.heap, result.heap->length + 1);
      result.heap->items[result.heap->length++] = key;
    }
  }
  free(p);
  return result;
}

static ZxValue property_key(ZxRuntime *r, ZxValue key) {
  if (key.type == ZX_STRING) {
    return key;
  }
  key = ordinary_primitive(r, key, 1);
  return zx_is_symbol(key) ? key : zx_text(r, key);
}

static int same_value(ZxValue a, ZxValue b) {
  if (a.type == ZX_NUMBER && b.type == ZX_NUMBER) {
    if (isnan(a.number) && isnan(b.number)) {
      return 1;
    }
    if (a.number == 0 && b.number == 0) {
      return signbit(a.number) == signbit(b.number);
    }
  }
  return equal(a, b);
}

static ZxValue get_descriptor(ZxRuntime *, ZxValue, ZxValue);
static ZxValue all_keys(ZxRuntime *, ZxValue);
static ZxValue read_field(ZxRuntime *, ZxValue, const char *);

static ZxValue own_string_keys(ZxRuntime *r, ZxValue source) {
  if (source.type == ZX_NULL || source.type == ZX_VOID) {
    property_error(r, "cannot enumerate null or undefined");
  }
  if (is_exotic(source)) {
    return exotic_own_keys(r, source, 0, 1);
  }
  ZxValue fields = property_storage(r, source, 0);
  if (fields.type == ZX_OBJECT && !as_view(source)) {
    return zx_object_names(r, fields, 1);
  }
  ZxValue keys = zx_array(r, NULL, 0);
  if (source.type != ZX_ARRAY && source.type != ZX_STRING && !as_view(source)) {
    return keys;
  }
  size_t length =
      source.type == ZX_STRING ? source.heap->length : sequence_length(source);
  for (size_t i = 0; i < length; i++) {
    if (source.type != ZX_ARRAY || !is_hole(source.heap->items[i])) {
      put_array_index(r, keys, keys.heap->length, zx_text(r, zx_number(i)));
    }
  }
  /* The sparse indices follow the dense prefix, before length and the other
   * string properties. The side record may also track the logical length. */
  ZxValue extra = zx_void();
  size_t next = 0;
  if (source.type == ZX_ARRAY && source.heap->data) {
    extra = zx_object_names(r, array_fields(r, source, 0), 1);
    size_t index;
    while (next < extra.heap->length && array_key(extra.heap->items[next], &index)) {
      put_array_index(r, keys, keys.heap->length, extra.heap->items[next++]);
    }
  } else if (as_view(source) && fields.type == ZX_OBJECT) {
    extra = zx_object_names(r, fields, 1);
  }
  if (source.type == ZX_STRING || source.type == ZX_ARRAY) {
    put_array_index(r, keys, keys.heap->length, zx_utf8(r, "length"));
  }
  while (extra.type == ZX_ARRAY && next < extra.heap->length) {
    ZxValue key = extra.heap->items[next++];
    if (!named(key, "length") || as_view(source)) {
      put_array_index(r, keys, keys.heap->length, key);
    }
  }
  return keys;
}

static int enumerable_own(ZxRuntime *r, ZxValue source, ZxValue key) {
  if (source.type == ZX_OBJECT) {
    return own_field(r, source, key) && zx_enumerable(r, source, key);
  }
  ZxValue desc = get_descriptor(r, source, key);
  return desc.type != ZX_VOID && zx_truth(read_field(r, desc, "enumerable"));
}

static ZxValue object_list(ZxRuntime *r, ZxValue source, int id) {
  ZxValue keys = own_string_keys(r, source);
  if (id == ZX_BUILTIN_OBJECT_NAMES) {
    return keys;
  }
  ZxValue live[] = {keys, zx_array(r, NULL, 0), zx_void()};
  ZxRoots roots = {r->roots, live, 3};
  r->roots = &roots;
  for (size_t i = 0; i < keys.heap->length; i++) {
    ZxValue key = keys.heap->items[i];
    if (!enumerable_own(r, source, key)) {
      continue;
    }
    live[2] = key;
    if (id != ZX_BUILTIN_OBJECT_KEYS) {
      size_t index;
      ZxValue value =
          zx_get(r, source,
                 as_view(source) && array_key(key, &index) ? zx_number(index) : key);
      ZxValue pair[] = {key, value};
      live[2] = id == ZX_BUILTIN_OBJECT_ENTRIES ? zx_array(r, pair, 2) : value;
    }
    put_array_index(r, live[1], live[1].heap->length, live[2]);
  }
  r->roots = roots.parent;
  return live[1];
}

static ZxValue object_group(ZxRuntime *r, ZxValue source, ZxValue callback) {
  if (callback.type != ZX_FUNCTION) {
    property_error(r, "Object.groupBy requires a callback");
  }
  ZxValue live[] = {zx_object(r, NULL, NULL, 0), iterator_open(r, source, 1),
                    zx_void()};
  live[0].heap->builtin = ZX_NULL_PROTOTYPE;
  ZxRoots roots = {r->roots, live, 3};
  r->roots = &roots;
  size_t index = 0;
  while (iterator_read(r, live[1], &live[2])) {
    ZxValue args[] = {live[2], zx_number(index++)};
    ZxValue key = property_key(r, array_callback(r, callback, args, 2));
    ZxValue group = zx_get(r, live[0], key);
    if (group.type == ZX_VOID) {
      group = zx_array(r, NULL, 0);
      zx_set(r, live[0], key, group);
    }
    zx_set(r, group, zx_number(group.heap->length), live[2]);
  }
  r->roots = roots.parent;
  return live[0];
}

/* Unlike Object.keys, for-in skips nullish sources, walks the prototype
 * chain and suppresses inherited keys shadowed by non-enumerable fields. */
static ZxValue for_in_keys(ZxRuntime *r, ZxValue source) {
  ZxValue live[] = {source, zx_object(r, NULL, NULL, 0), zx_array(r, NULL, 0),
                    zx_void()};
  ZxRoots roots = {r->roots, live, 4};
  r->roots = &roots;
  live[1].heap->builtin = ZX_NULL_PROTOTYPE;
  while (live[0].type != ZX_VOID && live[0].type != ZX_NULL) {
    live[3] = own_string_keys(r, live[0]);
    for (size_t i = 0; i < live[3].heap->length; i++) {
      ZxValue key = live[3].heap->items[i];
      if (own_field(r, live[1], key)) {
        continue;
      }
      ZxValue descriptor = get_descriptor(r, live[0], key);
      if (descriptor.type == ZX_VOID) {
        continue;
      }
      put_field(r, live[1], key, zx_boolean(1));
      if (zx_truth(read_field(r, descriptor, "enumerable"))) {
        put_array_index(r, live[2], live[2].heap->length, key);
      }
    }
    live[0] = builtin_call(r, ZX_BUILTIN_GET_PROTOTYPE_OF, live, 1);
  }
  r->roots = roots.parent;
  return live[2];
}

/* Keep the current key list, but check each descriptor immediately before
 * yielding it. Deletions during the body therefore affect the next step. */
static ZxValue for_in_next(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  (void)args;
  (void)n;
  ZxValue live[] = {fn, zx_void()};
  ZxRoots roots = {r->roots, live, 2};
  r->roots = &roots;
  ZxValue *state = fn.heap->items;
  while (state[0].type != ZX_VOID && state[0].type != ZX_NULL) {
    if (state[2].type == ZX_VOID) {
      state[2] = own_string_keys(r, state[0]);
      state[3] = zx_number(0);
    }
    while (state[3].number < state[2].heap->length) {
      ZxValue key = state[2].heap->items[(size_t)state[3].number++];
      if (own_field(r, state[1], key)) {
        continue;
      }
      live[1] = get_descriptor(r, state[0], key);
      if (live[1].type == ZX_VOID) {
        continue;
      }
      put_field(r, state[1], key, zx_boolean(1));
      if (zx_truth(read_field(r, live[1], "enumerable"))) {
        ZxValue result = iterator_step(r, 0, key);
        r->roots = roots.parent;
        return result;
      }
    }
    state[0] = builtin_call(r, ZX_BUILTIN_GET_PROTOTYPE_OF, state, 1);
    state[2] = zx_void();
  }
  r->roots = roots.parent;
  return iterator_step(r, 1, zx_void());
}

static ZxValue for_in_iterator(ZxRuntime *r, ZxValue source) {
  ZxValue state[] = {source, zx_object(r, NULL, NULL, 0), zx_void(), zx_number(0)};
  state[1].heap->builtin = ZX_NULL_PROTOTYPE;
  ZxValue next = zx_native_closure(r, for_in_next, state, 4);
  ZxRoots roots = {r->roots, &next, 1};
  r->roots = &roots;
  ZxValue key = zx_utf8(r, "next");
  ZxValue result = zx_object(r, &key, &next, 1);
  r->roots = roots.parent;
  return result;
}

static ZxValue object_builtin(ZxRuntime *r, int id, const ZxValue *args, size_t n) {
  ZxValue source = n ? args[0] : zx_void(), second = n > 1 ? args[1] : zx_void();
  switch (id) {
  case ZX_BUILTIN_FOR_IN_KEYS:
    return n > 1 && zx_truth(args[1]) ? for_in_iterator(r, source)
                                      : for_in_keys(r, source);
  case ZX_BUILTIN_OBJECT_KEYS:
  case ZX_BUILTIN_OBJECT_VALUES:
  case ZX_BUILTIN_OBJECT_NAMES:
  case ZX_BUILTIN_OBJECT_ENTRIES:
    return object_list(r, source, id);
  case ZX_BUILTIN_OBJECT_GROUP_BY:
    return object_group(r, source, second);
  case ZX_BUILTIN_OBJECT_ASSIGN:
    if (source.type == ZX_VOID || source.type == ZX_NULL) {
      property_error(r, "cannot assign to null or undefined");
    }
    if (!proxy_object(source)) {
      source = reflection_builtin(r, ZX_BUILTIN_OBJECT, args, 1);
    }
    ZxRoots target = {r->roots, &source, 1};
    r->roots = &target;
    for (size_t i = 1; i < n; i++) {
      if (args[i].type == ZX_NULL || args[i].type == ZX_VOID) {
        continue;
      }
      ZxValue keys = all_keys(r, args[i]);
      ZxRoots roots = {r->roots, &keys, 1};
      r->roots = &roots;
      for (size_t j = 0; j < keys.heap->length; j++) {
        ZxValue key = keys.heap->items[j];
        if (enumerable_own(r, args[i], key)) {
          zx_set(r, source, key, zx_get(r, args[i], key));
        }
      }
      r->roots = roots.parent;
    }
    r->roots = target.parent;
    return source;
  default:
    zx_error("invalid object operation");
  }
}
