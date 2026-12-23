/* A record holds the iterator and the next method read when it was opened.
 * Its return method is looked up only when the consumer closes it. */
static ZxValue read_field(ZxRuntime *, ZxValue, const char *);

static ZxValue iterator_step(ZxRuntime *r, int done, ZxValue item) {
  ZxValue keys[] = {zx_utf8(r, "value"), zx_utf8(r, "done")};
  ZxValue values[] = {item, zx_boolean(done)};
  return zx_object(r, keys, values, 2);
}

static ZxValue iterator_invoke(ZxRuntime *r, ZxValue source, ZxValue method) {
  if (method.type != ZX_FUNCTION) {
    property_error(r, "iterator method is not callable");
  }
  ZxValue live[] = {source, method};
  ZxRoots roots = {r->roots, live, 2};
  r->roots = &roots;
  ZxValue result = invoke_with_receiver(r, method, source, NULL, 0);
  r->roots = roots.parent;
  return result;
}

static ZxValue iterator_direct(ZxRuntime *r, ZxValue source) {
  if (!proxy_object(source)) {
    property_error(r, "expected an iterator object");
  }
  ZxRoots roots = {r->roots, &source, 1};
  r->roots = &roots;
  ZxValue record[] = {source, read_field(r, source, "next")};
  const ObjectIndex *info = source.type == ZX_OBJECT ? source.heap->data : NULL;
  if (record[1].type == ZX_VOID && info && info->iterator_state && image_parents(r) &&
      !image_parent(r, PARENT_ITERATORS + info->iterator_kind)) {
    ZxValue kind = zx_number(info->iterator_kind);
    record[1] = zx_native_closure(r, iterator_call, &kind, 1);
  }
  r->roots = roots.parent;
  return zx_array(r, record, 2);
}

/* Replaces a list, text or table by an iterator over what it holds. */
static int own_items(ZxRuntime *r, ZxValue *value) {
  int table = zx_collection_kind(*value);
  if (value->type == ZX_ARRAY) {
    *value = array_iterator(r, CORE_ARRAY_VALUES, *value);
  } else if (value->type == ZX_STRING) {
    *value = iterator_dispatch(r, *value, zx_utf8(r, "String"));
  } else if (table == ZX_BUILTIN_MAP || table == ZX_BUILTIN_SET) {
    *value = collection_iterator(
        r, *value, table == ZX_BUILTIN_MAP ? CORE_TABLE_ENTRIES : CORE_TABLE_VALUES);
  } else {
    return 0;
  }
  return 1;
}

static ZxValue iterator_open(ZxRuntime *r, ZxValue value, int require_iterable) {
  if (!proxy_object(value) && value.type != ZX_STRING) {
    property_error(r, "expected an iterable or iterator");
  }
  ZxRoots roots = {r->roots, &value, 1};
  r->roots = &roots;
  ZxValue open = zx_get(r, value, well_known_key(r, "iterator"));
  if (open.type == ZX_VOID && image_parents(r) && !image_parent(r, kind_of(r, value)) &&
      own_items(r, &value)) {
    /* Without a parent no name says how to walk the value, so it gives its items. */
  } else if (require_iterable || (open.type != ZX_VOID && open.type != ZX_NULL)) {
    value = iterator_invoke(r, value, open);
  }
  ZxValue result = iterator_direct(r, value);
  r->roots = roots.parent;
  return result;
}

static ZxValue iterator_return(ZxRuntime *r, ZxValue source) {
  ZxValue finish = read_field(r, source, "return");
  if (finish.type == ZX_VOID || finish.type == ZX_NULL) {
    return iterator_step(r, 1, zx_void());
  }
  return iterator_invoke(r, source, finish);
}

static ZxValue iterator_close(ZxRuntime *r, ZxValue record) {
  ZxValue source = record.heap->items[0];
  if (source.type == ZX_VOID) {
    return zx_void();
  }
  record.heap->items[0] = zx_void();
  ZxRoots roots = {r->roots, &source, 1};
  r->roots = &roots;
  ZxValue result = iterator_return(r, source);
  r->roots = roots.parent;
  if (!proxy_object(result)) {
    property_error(r, "iterator return must return an object");
  }
  return result;
}

/* Mark the record done before calling guest code. If next, done or value
 * throws, IteratorClose must skip this record while unwinding the others. */
static int iterator_read(ZxRuntime *r, ZxValue record, ZxValue *value) {
  ZxValue live[] = {record.heap->items[0], zx_void()};
  if (live[0].type == ZX_VOID) {
    return 0;
  }
  ZxRoots roots = {r->roots, live, 2};
  r->roots = &roots;
  record.heap->items[0] = zx_void();
  live[1] = iterator_invoke(r, live[0], record.heap->items[1]);
  if (!proxy_object(live[1])) {
    property_error(r, "iterator next must return an object");
  }
  int more = !zx_truth(read_field(r, live[1], "done"));
  if (more) {
    if (value) {
      *value = read_field(r, live[1], "value");
    }
    record.heap->items[0] = live[0];
  }
  r->roots = roots.parent;
  return more;
}

static const char *const iterator_tags[] = {[ITER_ARRAY] = "Array Iterator",
                                            [ITER_STRING] = "String Iterator",
                                            [ITER_MAP] = "Map Iterator",
                                            [ITER_SET] = "Set Iterator"};

/* Internal state is traced with the object. */
static ZxValue iterator_object(ZxRuntime *r, enum IteratorKind kind, ZxValue state) {
  ZxValue object = zx_object(r, NULL, NULL, 0);
  ObjectIndex *info = object_info(r, object);
  info->prototype = stored_parent(r, PARENT_ITERATORS + kind);
  info->iterator_kind = kind;
  info->iterator_state = state.heap;
  return object;
}

static ZxValue string_iterator_next(ZxRuntime *r, ZxValue fn, const ZxValue *args,
                                    size_t n) {
  (void)args;
  (void)n;
  ZxValue text = fn.heap->items[0];
  size_t index = (size_t)fn.heap->items[1].number;
  if (text.type == ZX_VOID || index >= text.heap->length) {
    fn.heap->items[0] = zx_void();
    return iterator_step(r, 1, zx_void());
  }
  size_t width = zx_text_pair_at(text.heap->text, text.heap->length, index) ? 2 : 1;
  fn.heap->items[1].number += width;
  return iterator_step(r, 0, zx_string(r, text.heap->text + index, width));
}

static ZxValue close_record(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  (void)fn;
  (void)n;
  return iterator_close(r, args[0]);
}

/* Closes the iterator and throws the error, whatever closing it does. */
static void close_and_throw(ZxRuntime *r, ZxValue record, ZxValue error) {
  if (record.type == ZX_ARRAY && record.heap->items[0].type != ZX_VOID) {
    ZxValue live[] = {record, error, zx_native_closure(r, close_record, NULL, 0)},
            result;
    ZxRoots roots = {r->roots, live, 3};
    r->roots = &roots;
    zx_protected_call(r, live[2], live, 1, &result);
    r->roots = roots.parent;
  }
  zx_throw(r, error);
}

static ZxValue iterator_dispatch(ZxRuntime *r, ZxValue source, ZxValue name) {
  if (name.type == ZX_NUMBER && name.number < 0) {
    if (!own_items(r, &source) ||
        ((ObjectIndex *)source.heap->data)->iterator_kind != -name.number) {
      property_error(r, "incompatible iterator receiver");
    }
    return source;
  }
  if (named(name, "iterator") || named(name, "asyncIterator")) {
    return source;
  }
  if (named(name, "String")) {
    if (source.type == ZX_VOID || source.type == ZX_NULL) {
      property_error(r, "missing string iterator receiver");
    }
    ZxValue state[] = {zx_text(r, source), zx_number(0)};
    return iterator_object(r, ITER_STRING,
                           zx_native_closure(r, string_iterator_next, state, 2));
  }
  if (named(name, "Map") || named(name, "Set")) {
    int map = named(name, "Map");
    if (zx_collection_kind(source) != (map ? ZX_BUILTIN_MAP : ZX_BUILTIN_SET)) {
      property_error(r, "incompatible collection iterator receiver");
    }
    return collection_iterator(r, source, map ? CORE_TABLE_ENTRIES : CORE_TABLE_VALUES);
  }
  /* The number is the kind of the iterator whose next is called, even if guest
   * code has since changed the prototype. */
  ObjectIndex *info = source.type == ZX_OBJECT ? source.heap->data : NULL;
  if (!info || info->iterator_kind != (int)name.number || !info->iterator_state) {
    property_error(r, "invalid iterator receiver");
  }
  return zx_call(r, (ZxValue){ZX_FUNCTION, .heap = info->iterator_state}, NULL, 0);
}

static ZxValue iterator_call(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  (void)args;
  (void)n;
  return iterator_dispatch(r, zx_void(), fn.heap->items[0]);
}

static ZxValue *array_values_state(ZxRuntime *r, ZxValue next, ZxValue iterator) {
  ObjectIndex *info = iterator.type == ZX_OBJECT ? iterator.heap->data : NULL;
  if (!info || info->iterator_kind != ITER_ARRAY || !info->iterator_state ||
      !native_function_is(r, next, iterator_call) || next.heap->length != 1 ||
      next.heap->items[0].type != ZX_NUMBER ||
      next.heap->items[0].number != ITER_ARRAY || r->depth >= ZX_CALL_DEPTH - 4) {
    return NULL;
  }
  ZxValue *state = info->iterator_state->items;
  if (state[0].type != ZX_ARRAY || state[2].number != CORE_ARRAY_VALUES) {
    return NULL;
  }
  return state;
}

/* The batch keeps this cursor rooted through its iterator register. Only
   dense items are read, without allocation or guest calls. */
ZxValue *zx_iterator_values(ZxRuntime *r, ZxValue next, ZxValue iterator) {
  ZxValue *state = array_values_state(r, next, iterator);
  if (!state || state[0].heap->data || state[0].heap->array_prototype ||
      state[1].number >= state[0].heap->length) {
    return NULL;
  }
  return state;
}

/* Array.from has already opened the iterator and saved next. A plain dense
   suffix cannot call user code. Validate it in full before consuming even
   one item, and leave an externally held iterator permanently exhausted. */
static int copy_array_values(ZxRuntime *r, ZxValue record, ZxValue result) {
  ZxValue *pair = record.heap->items;
  ZxValue *state = array_values_state(r, pair[1], pair[0]);
  if (!state) {
    return 0;
  }
  const ZxHeap *source = state[0].heap;
  if (source->data || source->array_prototype || state[1].number > source->length) {
    return 0;
  }
  size_t first = (size_t)state[1].number;
  for (size_t i = first; i < source->length; ++i) {
    if (source->items[i].type == ZX_VOID) {
      return 0;
    }
  }
  size_t count = source->length - first;
  if (count) {
    zx_reserve_values(r, result.heap, count);
    memcpy(result.heap->items, source->items + first, count * sizeof(ZxValue));
    result.heap->length = count;
  }
  state[0] = pair[0] = zx_void();
  return 1;
}

/* Only a built-in array values iterator can consume the element here. A miss
   leaves its cursor untouched, including when the value itself is undefined.
   The full IteratorStep path owns exhaustion, accessors and custom methods. */
ZxValue zx_iterator_value(ZxRuntime *r, ZxValue next, ZxValue iterator) {
  ZxValue *state = array_values_state(r, next, iterator);
  if (!state) {
    return zx_void();
  }
  const ZxValue *item = zx_guard_element(state[0].heap, state[1].number);
  if (!item) {
    return zx_void();
  }
  state[1].number += 1;
  return *item;
}

static ZxValue iterator_function(ZxRuntime *r, ZxNative method, ZxValue operation,
                                 const char *name, int length) {
  ZxValue fn = zx_native_closure(r, method, &operation, 1);
  ZxValue fields = function_fields(r, fn, 1);
  builtin_field(r, fields, "name", zx_utf8(r, name), PROP_CONFIG);
  builtin_field(r, fields, "length", zx_number(length), PROP_CONFIG);
  return fn;
}

/* The function that advances an iterator of KIND, or that makes one over its receiver.
 */
static ZxValue iterator_function_of(ZxRuntime *r, int kind, int open) {
  ZxValue operation =
      zx_number(open ? PARENT_ITERATORS - kind : kind - PARENT_ITERATORS);
  return iterator_function(r, iterator_call, operation, open ? "open" : "next", 0);
}

static void iterator_symbol(ZxRuntime *r, ZxValue proto, const char *key,
                            const char *operation) {
  char label[48];
  snprintf(label, sizeof label, "[Symbol.%s]", key);
  ZxValue property = well_known_key(r, key);
  put_field(r, proto, property,
            iterator_function(r, iterator_call, zx_utf8(r, operation), label, 0));
  save_state(r, proto, property, (PropertyState){.flags = PROP_WRITE | PROP_CONFIG});
}

static int initialize_iterator_prototype(ZxRuntime *r, int kind, ZxValue proto) {
  if (kind == PARENT_ITERATOR || kind == PARENT_ASYNC_ITERATOR) {
    const char *key = kind == PARENT_ITERATOR ? "iterator" : "asyncIterator";
    iterator_symbol(r, proto, key, key);
    return 1;
  }
  if (kind == PARENT_TEXT || kind == PARENT_TABLES || kind == PARENT_TABLES + 1) {
    iterator_symbol(r, proto, "iterator", parent_name(kind));
    return 0;
  }
  int iterator = kind - PARENT_ITERATORS;
  if (iterator >= ITER_ARRAY && iterator <= ITER_SET) {
    object_info(r, proto)->prototype = intrinsic_prototype(r, PARENT_ITERATOR);
    ZxValue key = well_known_key(r, "toStringTag");
    put_field(r, proto, key, zx_utf8(r, iterator_tags[iterator]));
    save_state(r, proto, key, (PropertyState){.flags = PROP_CONFIG});
    builtin_field(r, proto, "next",
                  iterator_function(r, iterator_call, zx_number(iterator), "next", 0),
                  PROP_WRITE | PROP_CONFIG);
    return 1;
  }
  return 0;
}
