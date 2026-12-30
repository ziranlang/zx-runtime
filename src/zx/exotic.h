/* Delegating objects (ZX_BUILTIN_EXOTIC_NEW). Every object operation calls
 * the method at its ZX_OPERATION slot of the object's table as
 * method(state, operands...). The engine keeps only the table, the state and
 * whether the object can be called or constructed; the methods own every
 * other rule of the object. */
typedef struct {
  ZxValue methods, state, hidden; /* HIDDEN is the [key, name, value] of STATE_SET. */
  int kind, revoked;
} ExoticData;

enum { EXOTIC_CALLABLE = 1, EXOTIC_CONSTRUCTIBLE = 2 };

static void exotic_trace(void *data, void (*mark)(ZxValue)) {
  ExoticData *exotic = data;
  mark(exotic->methods);
  mark(exotic->state);
  mark(exotic->hidden);
}

static const ZxClass exotic_class = {"Exotic", free, exotic_trace, NULL};

static ExoticData *exotic_data(ZxValue value) {
  if (value.type == ZX_FUNCTION && value.heap->builtin == ZX_HEAP_NATIVE &&
      value.heap->function_properties) {
    value = *value.heap->function_properties;
  }
  return ZX_EXISTS(ZX_PART_EXOTIC) ? zx_userdata_data(value, &exotic_class) : NULL;
}

static int is_exotic(ZxValue value) {
  return exotic_data(value) != NULL;
}

static const char *const operation_names[] = {"get",
                                              "set",
                                              "has",
                                              "own property",
                                              "own keys",
                                              "define",
                                              "delete",
                                              "parent",
                                              "set parent",
                                              "extensible",
                                              "prevent extensions",
                                              "call",
                                              "construct",
                                              "value type"};

/* Operand counts after the object; a read or write defaults its receiver,
 * and construction its new target, to the object itself. */
static const unsigned char operation_operands[] = {2, 3, 1, 1, 0, 2, 1,
                                                   0, 1, 0, 0, 2, 2, 0};

/* args[0] is the object; the rest are the operation's operands. Keyed
 * operations receive property keys. */
static ZxValue exotic_operation(ZxRuntime *r, int operation, const ZxValue *args,
                                size_t n) {
  ExoticData *exotic = exotic_data(args[0]);
  if (exotic->revoked) {
    property_error(r, "cannot perform an operation on a revoked object");
  }
  ZxValue methods = exotic->methods;
  ZxValue method = (size_t)operation < methods.heap->length
                       ? array_item(methods.heap, (size_t)operation)
                       : zx_void();
  if (method.type != ZX_FUNCTION) {
    zx_error("exotic object has no %s method", operation_names[operation]);
  }
  size_t count = 1 + operation_operands[operation];
  ZxScratch scratch;
  ZxValue *call = zx_scratch_begin(r, &scratch, count);
  call[0] = exotic->state;
  for (size_t i = 1; i < count; i++) {
    call[i] = i < n ? args[i] : args[0];
  }
  if (operation <= ZX_OPERATION_DELETE && operation != ZX_OPERATION_OWN_KEYS) {
    call[1] = property_key(r, call[1]);
  }
  ZxValue result = zx_call(r, method, call, count);
  zx_scratch_end(r, &scratch);
  return result;
}

static ZxValue exotic_access(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  (void)fn;
  ZxValue result =
      exotic_operation(r, n == 3 ? ZX_OPERATION_SET : ZX_OPERATION_GET, args, n);
  if (n == 3 && !zx_truth(result)) {
    property_error(r, "the object refused the assignment");
  }
  return result;
}

static ZxValue exotic_invoke(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  ZxValue params[] = {fn, zx_void(), zx_array(r, args, n)};
  return exotic_operation(r, ZX_OPERATION_CALL, params, 3);
}

/* EXOTIC_NEW (methods, state, kind, backing). The backing object serves
 * hosts that check results against one; this engine does not. */
static ZxValue exotic_new(ZxRuntime *r, const ZxValue *args, size_t n) {
  if (n != 4 || args[0].type != ZX_ARRAY || args[2].type != ZX_NUMBER) {
    zx_error("a delegating object requires a method table, a state and a kind");
  }
  ExoticData *exotic = allocate(sizeof *exotic);
  exotic->methods = args[0];
  exotic->state = args[1];
  exotic->hidden = zx_void();
  exotic->kind = (int)args[2].number;
  exotic->revoked = 0;
  ZX_MAKES(ZX_PART_EXOTIC);
  /* Its handler sees the symbols that the engine asks for. */
  ZX_MAKES(ZX_PART_SYMBOL);
  ZxValue object = zx_userdata(r, &exotic_class, exotic,
                               zx_native_closure(r, exotic_access, NULL, 0));
  if (exotic->kind & EXOTIC_CALLABLE) {
    object = zx_native_closure(r, exotic_invoke, &object, 1);
    object.heap->function_properties = object.heap->items;
  }
  return object;
}

static ZxValue *exotic_hidden(ZxValue value) {
  ExoticData *exotic = value.type == ZX_USERDATA ? exotic_data(value) : NULL;
  return exotic ? &exotic->hidden : NULL;
}

static ZxValue exotic_state(ZxValue value) {
  ExoticData *exotic = exotic_data(value);
  return exotic ? exotic->state : zx_void();
}

/* EXOTIC_REVOKE (object): no later object operation calls a method. */
static void exotic_revoke(ZxValue value) {
  ExoticData *exotic = exotic_data(value);
  if (!exotic) {
    zx_error("revocation requires a delegating object");
  }
  exotic->revoked = 1;
}

/* OrdinarySetWithOwnDescriptor uses the receiver's own operations, even
 * when the object supplying the receiver has no write method of its own. */
static int write_exotic_receiver(ZxRuntime *r, ZxValue receiver, ZxValue key,
                                 ZxValue value) {
  ZxValue current = get_descriptor(r, receiver, key);
  if (current.type != ZX_VOID && !zx_truth(read_field(r, current, "writable"))) {
    return 0;
  }
  ZxValue spec = zx_object(r, NULL, NULL, 0);
  spec.heap->builtin = ZX_NULL_PROTOTYPE;
  put_field(r, spec, zx_utf8(r, "value"), value);
  if (current.type == ZX_VOID) {
    put_field(r, spec, zx_utf8(r, "writable"), zx_boolean(1));
    put_field(r, spec, zx_utf8(r, "enumerable"), zx_boolean(1));
    put_field(r, spec, zx_utf8(r, "configurable"), zx_boolean(1));
  }
  return apply_descriptor(r, receiver, key, spec);
}

static ZxValue exotic_own_keys(ZxRuntime *r, ZxValue obj, int symbols, int hidden) {
  ZxValue live[] = {exotic_operation(r, ZX_OPERATION_OWN_KEYS, &obj, 1),
                    zx_array(r, NULL, 0)};
  ZxRoots roots = {r->roots, live, 2};
  r->roots = &roots;
  if (live[0].type != ZX_ARRAY) {
    zx_error("an own-keys method must give an array");
  }
  for (size_t i = 0; i < live[0].heap->length; i++) {
    ZxValue key = live[0].heap->items[i];
    if (zx_is_symbol(key) != symbols) {
      continue;
    }
    if (!hidden) {
      ZxValue args[] = {obj, key};
      ZxValue desc = exotic_operation(r, ZX_OPERATION_OWN_PROPERTY, args, 2);
      if (desc.type == ZX_VOID || !zx_truth(read_field(r, desc, "enumerable"))) {
        continue;
      }
    }
    zx_set(r, live[1], zx_number(live[1].heap->length), key);
  }
  r->roots = roots.parent;
  return live[1];
}
