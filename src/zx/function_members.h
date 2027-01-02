#include <float.h>
#include "guard_ids.h"

static void create_array_element(ZxRuntime *, ZxValue, uint64_t, ZxValue);

/* A compiled body with an explicit receiver or an arguments binding has
 * private parameters. Keep those out of the callable's public signature. */
static int native_function_is(ZxRuntime *r, ZxValue fn, ZxNative entry) {
  return fn.type == ZX_FUNCTION && fn.heap->builtin == ZX_HEAP_NATIVE &&
         fn.heap->function < r->native_count &&
         r->natives[fn.heap->function].function == entry;
}

static void builtin_field(ZxRuntime *r, ZxValue obj, const char *name, ZxValue value,
                          int flags) {
  ZxValue key = zx_utf8(r, name);
  put_field(r, obj, key, value);
  save_state(r, obj, key, (PropertyState){.flags = flags});
}

static void error_field(ZxRuntime *r, ZxValue obj, const char *key, ZxValue value) {
  builtin_field(r, obj, key, value, PROP_CONFIG | PROP_WRITE);
}

typedef struct {
  const char *name;
  int id;
} StaticMethod;

static const StaticMethod array_statics[] = {
    {"from", ZX_BUILTIN_ARRAY_FROM}, {"isArray", 20}, {"of", ZX_BUILTIN_ARRAY_OF}};

static const StaticMethod number_statics[] = {
    {"isFinite", ZX_BUILTIN_IS_FINITE},
    {"isInteger", ZX_BUILTIN_IS_INTEGER},
    {"isNaN", ZX_BUILTIN_IS_NAN},
    {"isSafeInteger", ZX_BUILTIN_IS_SAFE_INTEGER},
    {"parseFloat", ZX_BUILTIN_PARSE_FLOAT},
    {"parseInt", ZX_BUILTIN_PARSE_INT}};

static const StaticMethod string_statics[] = {
    {"fromCharCode", 22},
    {"fromCodePoint", ZX_BUILTIN_FROM_CODE_POINT},
    {"raw", ZX_BUILTIN_STRING_RAW}};

static const StaticMethod global_functions[] = {
    {"encodeURI", ZX_BUILTIN_ENCODE_URI},
    {"encodeURIComponent", ZX_BUILTIN_ENCODE_COMPONENT},
    {"decodeURI", ZX_BUILTIN_DECODE_URI},
    {"decodeURIComponent", ZX_BUILTIN_DECODE_COMPONENT}};

/* The species accessor is inherited by derived constructors. Its value is
 * the receiver, including when the getter is invoked explicitly. */
static ZxValue species_getter(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  (void)r;
  (void)fn;
  (void)args;
  (void)n;
  return zx_void();
}

static void define_species(ZxRuntime *r, ZxValue fields) {
  ZxValue key = well_known_key(r, "species");
  put_field(r, fields, key, zx_void());
  save_state(r, fields, key,
             (PropertyState){.flags = PROP_ACCESSOR | PROP_CONFIG,
                             .get = zx_native_closure(r, species_getter, NULL, 0)});
}

static ZxValue call_wrapped_function(ZxRuntime *, ZxValue, const ZxValue *, size_t);

static const struct {
  short id, kind;
} constructors[] = {{ZX_BUILTIN_OBJECT, PARENT_RECORD},
                    {ZX_BUILTIN_BOOLEAN, PARENT_BOOLEAN},
                    {ZX_BUILTIN_NUMBER, PARENT_NUMBER},
                    {ZX_BUILTIN_STRING, PARENT_TEXT},
                    {ZX_BUILTIN_ARRAY, PARENT_LIST},
                    {ZX_BUILTIN_MAP, PARENT_TABLES},
                    {ZX_BUILTIN_SET, PARENT_TABLES + 1},
                    {ZX_BUILTIN_WEAK_MAP, PARENT_TABLES + 2},
                    {ZX_BUILTIN_WEAK_SET, PARENT_TABLES + 3},
                    {ZX_BUILTIN_WEAK_REF, PARENT_TABLES + 4},
                    {ZX_BUILTIN_FINALIZATION_REGISTRY, PARENT_TABLES + 5},

#define ERROR_CTOR(id, name) {id, PARENT_ERRORS + id - ZX_BUILTIN_ERROR},
                    ZX_ERROR_CLASSES(ERROR_CTOR)
#undef ERROR_CTOR
};

/* The kind of value that this builtin constructs, or 0. */
static int constructor_kind(int id) {
  for (size_t i = 0; i < sizeof constructors / sizeof *constructors; i++) {
    if (constructors[i].id == id) {
      return constructors[i].kind;
    }
  }
  return 0;
}

static ZxValue function_fields(ZxRuntime *r, ZxValue fn, int create) {
  ZxHeap *h = fn.heap;
  if (h->builtin == ZX_HEAP_NATIVE && h->function_properties) {
    return *h->function_properties;
  }
  int species = h->builtin == ZX_BUILTIN_ARRAY || h->builtin == ZX_BUILTIN_MAP ||
                h->builtin == ZX_BUILTIN_SET;
  if (h->data && (h->builtin < 0 || !h->pending_statics)) {
    return (ZxValue){ZX_OBJECT, .heap = h->data};
  }
  int kind = constructor_kind(h->builtin);
  if (!h->data && (create || kind)) {
    ZxValue fields = zx_object(r, NULL, NULL, 0);
    /* Materialize the lazy signature once, in property creation order.
     * From here on the record is authoritative, including after deletion. */
    const char *const signature[] = {"length", "name"};
    for (size_t i = 0; i < sizeof signature / sizeof *signature; i++) {
      ZxValue key = zx_utf8(r, signature[i]);
      ZxValue value = function_member(r, fn, key);
      if (value.type != ZX_VOID) {
        put_field(r, fields, key, value);
        save_state(r, fields, key, (PropertyState){.flags = PROP_CONFIG});
      }
    }
    h->data = fields.heap;
    if (h->builtin == ZX_HEAP_CLOSURE ||
        native_function_is(r, fn, call_wrapped_function)) {
      ZxValue proto = function_member(r, fn, zx_utf8(r, "prototype"));
      if (proto.type != ZX_VOID) {
        builtin_field(r, fields, "prototype", proto, PROP_WRITE);
      }
    }
    if (kind) {
      h->pending_statics = 1;
    }
  }
  if (kind && h->pending_statics) {
    /* The image installs its own fields first, even when its initializer
     * was entered before the first access to this function. */
    ZxImageParent *parent = image_parent(r, kind);
    ZxValue fields = {ZX_OBJECT, .heap = h->data};
    if (parent && parent->making) {
      return fields;
    }
    if (parent) {
      parent_make(r, kind);
    }
    h->pending_statics = 0;
    if (species && ZX_EXISTS(ZX_PART_SYMBOL)) {
      define_species(r, fields);
    }
    const StaticMethod *methods = NULL;
    size_t count = 0;
    if (h->builtin == ZX_BUILTIN_STRING) {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_STRING);
      ZX_MAKES_BUILTIN(ZX_BUILTIN_FROM_CHAR_CODE);
      ZX_MAKES_BUILTIN(ZX_BUILTIN_FROM_CODE_POINT);
      ZX_MAKES_BUILTIN(ZX_BUILTIN_STRING_RAW);
      methods = string_statics;
      count = sizeof string_statics / sizeof *string_statics;
    } else if (h->builtin == ZX_BUILTIN_OBJECT) {
      /* ziran/javascript/primitive defines the static methods. */
      ZX_ONLY_BUILTIN(ZX_BUILTIN_OBJECT);
    } else if (h->builtin == ZX_BUILTIN_NUMBER) {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_NUMBER);
      ZX_MAKES_BUILTINS(ZX_BUILTIN_IS_FINITE, ZX_BUILTIN_IS_SAFE_INTEGER);
      ZX_MAKES_BUILTIN(ZX_BUILTIN_PARSE_FLOAT);
      ZX_MAKES_BUILTIN(ZX_BUILTIN_PARSE_INT);
      builtin_field(r, fields, "EPSILON", zx_number(DBL_EPSILON), 0);
      builtin_field(r, fields, "MAX_SAFE_INTEGER", zx_number(9007199254740991.), 0);
      builtin_field(r, fields, "MAX_VALUE", zx_number(DBL_MAX), 0);
      builtin_field(r, fields, "MIN_SAFE_INTEGER", zx_number(-9007199254740991.), 0);
      builtin_field(r, fields, "MIN_VALUE", zx_number(0x1p-1074), 0);
      builtin_field(r, fields, "NaN", zx_number(NAN), 0);
      builtin_field(r, fields, "NEGATIVE_INFINITY", zx_number(-INFINITY), 0);
      builtin_field(r, fields, "POSITIVE_INFINITY", zx_number(INFINITY), 0);
      methods = number_statics;
      count = sizeof number_statics / sizeof *number_statics;
    } else if (h->builtin == ZX_BUILTIN_ARRAY) {
      ZX_ONLY_BUILTIN(ZX_BUILTIN_ARRAY);
      ZX_MAKES_BUILTIN(ZX_BUILTIN_ARRAY_FROM);
      ZX_MAKES_BUILTIN(ZX_BUILTIN_IS_ARRAY);
      ZX_MAKES_BUILTIN(ZX_BUILTIN_ARRAY_OF);
      methods = array_statics;
      count = sizeof array_statics / sizeof *array_statics;
    }
    for (size_t i = 0; i < count; i++) {
      ZxValue method = (zx_builtin)(r, methods[i].id);
      builtin_field(r, fields, methods[i].name, method, PROP_CONFIG | PROP_WRITE);
    }
  }
  return h->data ? (ZxValue){ZX_OBJECT, .heap = h->data} : zx_void();
}

const ZxValue *zx_wrapped_function(ZxRuntime *r, ZxValue fn) {
  if (!native_function_is(r, fn, call_wrapped_function)) {
    return NULL;
  }
  const ZxValue *saved = fn.heap->items;
  return saved[0].type == ZX_FUNCTION && saved[0].heap->builtin == ZX_HEAP_CLOSURE
             ? saved
             : NULL;
}

/* A global may have been rebound since compilation, even to another wrapper
   of identical arity. Verify the private body and calling convention before
   running its inlined arithmetic. No call or allocation may occur in a batch. */
int zx_call_binding(ZxRuntime *r, ZxValue fn, unsigned target, unsigned receiver,
                    unsigned arity) {
  if (r->depth >= ZX_CALL_DEPTH - 8 || target >= r->program.function_count ||
      !native_function_is(r, fn, call_wrapped_function) || fn.heap->length != 4) {
    return 0;
  }
  const ZxValue *saved = fn.heap->items;
  if (saved[0].type != ZX_FUNCTION || saved[0].heap->builtin != ZX_HEAP_CLOSURE ||
      saved[1].type != ZX_NUMBER || saved[2].type != ZX_NUMBER) {
    return 0;
  }
  const ZxFunction *body = r->program.functions + target;
  return saved[0].heap->function == target && saved[1].number == receiver &&
         saved[2].number == 0 && body->arity == arity && !body->captures &&
         zx_numeric_closure(r);
}

/* A known public wrapper already identifies its calling convention. Do not
   test it against every builtin method and constructor on each direct call. */
static ZxValue invoke_wrapped(ZxRuntime *r, ZxValue fn, ZxValue receiver,
                              const ZxValue *args, size_t n, ZxValue new_target) {
  int ends = zx_was_last(r);
  ZxValue *saved = fn.heap->items;
  ZxFunction *body = &r->program.functions[saved[0].heap->function];
  size_t first = zx_truth(saved[1]), last = body->arity - zx_truth(saved[2]);
  size_t arity = body->arity, fixed = last - first;
  if (!first && last == arity && n == arity) {
    /* All arguments are already in the ABI order expected by the body.
       A native caller may pass a view into an array that the body resizes,
       so keep a stable, rooted snapshot even for exact calls. */
    if (arity <= 4) {
      ZxValue values[4];
      if (arity) {
        memcpy(values, args, arity * sizeof *values);
      }
      ZxRoots roots = {r->roots, values, arity};
      r->roots = &roots;
      ZxValue result = zx_call(zx_pass_last(r, ends), saved[0], values, arity);
      r->roots = roots.parent;
      return result;
    }
  }
  ZxScratch scratch;
  ZxValue *frame = zx_scratch_begin(r, &scratch, arity);
  if (first) {
    if (saved[1].type == ZX_NUMBER && saved[1].number == 4) {
      ZxValue both[] = {receiver, new_target};
      frame[0] = zx_array(r, both, 2);
    } else {
      frame[0] = saved[1].number >= 2 ? new_target : receiver;
    }
  }
  size_t provided = fixed < n ? fixed : n;
  if (provided) {
    memcpy(frame + first, args, provided * sizeof *args);
  }
  if (last < arity) {
    /* All arguments, or only those after the named ones. */
    size_t skip =
        saved[2].type == ZX_NUMBER && saved[2].number == ZX_WRAP_REST ? provided : 0;
    frame[last] = zx_array(r, n > skip ? args + skip : NULL, n - skip);
  }
  ZxValue result = zx_call(zx_pass_last(r, ends), saved[0], frame, arity);
  zx_scratch_end(r, &scratch);
  return result;
}

static ZxValue call_wrapped_function(ZxRuntime *r, ZxValue fn, const ZxValue *args,
                                     size_t n) {
  return invoke_wrapped(r, fn, zx_void(), args, n, zx_void());
}

static ZxValue call_bound_function(ZxRuntime *r, ZxValue fn, const ZxValue *args,
                                   size_t n) {
  int last = zx_was_last(r);
  ZxValue *saved = fn.heap->items;
  size_t count = saved[2].heap->length;
  if (!count) {
    return invoke_with_receiver(zx_pass_last(r, last), saved[0], saved[1], args, n);
  }
  if (n > SIZE_MAX - count) {
    property_error(r, "too many bound arguments");
  }
  ZxValue combined = heap(r, ZX_ARRAY, count + n);
  memcpy(combined.heap->items, saved[2].heap->items, count * sizeof *args);
  if (n) {
    memcpy(combined.heap->items + count, args, n * sizeof *args);
  }
  ZxRoots roots = {r->roots, &combined, 1};
  r->roots = &roots;
  ZxValue result = invoke_with_receiver(zx_pass_last(r, last), saved[0], saved[1],
                                        combined.heap->items, count + n);
  r->roots = roots.parent;
  return result;
}

static ZxValue numeric_member(ZxRuntime *, ZxValue, const ZxValue *, size_t);
static ZxValue numeric_dispatch(ZxRuntime *, ZxValue, ZxValue, const ZxValue *, size_t);
static ZxValue typed_static(ZxRuntime *, ZxValue, const ZxValue *, size_t);
static ZxValue typed_create(ZxRuntime *, int, int, ZxValue, const ZxValue *, size_t);

static int async_function(ZxRuntime *r, ZxValue fn) {
  ZxValue raw =
      native_function_is(r, fn, call_wrapped_function) ? fn.heap->items[0] : fn;
  return raw.type == ZX_FUNCTION && raw.heap->builtin == ZX_HEAP_CLOSURE &&
         r->program.functions[raw.heap->function].result == ZX_RESULT_ASYNC;
}

/* The image can ask about any parent-bearing value. The function operation
 * admits only objects and compares them with its validated object parent. */
static int parent_candidate(ZxValue v, int objects_only) {
  if (objects_only) {
    return proxy_object(v);
  }
  return v.type == ZX_OBJECT || v.type == ZX_ARRAY || v.type == ZX_FUNCTION ||
         v.type == ZX_USERDATA || v.type == ZX_PROMISE;
}

static int has_parent(ZxRuntime *r, ZxValue value, ZxValue prototype,
                      int objects_only) {
  /* A trap can run user code and return a fresh link in the chain. */
  ZxValue live[] = {value, prototype};
  ZxRoots roots = {r->roots, live, 2};
  r->roots = &roots;
  int found = 0;
  if (parent_candidate(value, objects_only)) {
    for (;;) {
      live[0] = is_exotic(live[0]) ? exotic_operation(r, ZX_OPERATION_PARENT, live, 1)
                                   : object_prototype(r, live[0]);
      if (!parent_candidate(live[0], objects_only)) {
        break;
      }
      if (live[0].heap == prototype.heap) {
        found = 1;
        break;
      }
    }
  }
  r->roots = roots.parent;
  return found;
}

static ZxValue function_has_instance(ZxRuntime *r, ZxValue receiver,
                                     const ZxValue *args, size_t n) {
  if (receiver.type != ZX_FUNCTION ||
      native_function_is(r, receiver, function_has_instance)) {
    return zx_boolean(0);
  }
  ZxValue value = n ? args[0] : zx_void();
  if (native_function_is(r, receiver, call_bound_function)) {
    ZxValue target = receiver.heap->items[0];
    ZxValue hook = well_known_get(r, target, "hasInstance");
    if (hook.type != ZX_VOID && hook.type != ZX_NULL) {
      return zx_boolean(zx_truth(invoke_with_receiver(r, hook, target, &value, 1)));
    }
    return function_has_instance(r, target, &value, 1);
  }
  if (!proxy_object(value)) {
    return zx_boolean(0);
  }
  ZxValue prototype = zx_get(r, receiver, zx_utf8(r, "prototype"));
  if (!proxy_object(prototype)) {
    property_error(r, "function prototype is not an object");
  }
  return zx_boolean(has_parent(r, value, prototype, 1));
}

static ZxValue get_descriptor(ZxRuntime *, ZxValue, ZxValue);

static ZxValue collection_create(ZxRuntime *, int, ZxValue, const ZxValue *, size_t);
static int is_constructor(ZxRuntime *, ZxValue);

/* RECEIVER_FUNCTION: a function that cannot be constructed and passes its
 * call's receiver to callback(context, [receiver, ...arguments]). Its name and
 * length become properties once something looks at them.
 *
 * Without a length it is a method that all objects of a class share, and runs
 * callback([receiver, ...context], arguments), or callback(receiver, arguments) when
 * it has no context. */
static int shared_function(ZxValue fn) {
  return fn.heap->items[3].type == ZX_VOID;
}

/* What the callback of the shared method FN gets first for RECEIVER. */
static ZxValue shared_binding(ZxRuntime *, ZxValue fn, const ZxValue *receiver);

/* A new list of FIRST and the N items after it. */
static ZxValue list_after(ZxRuntime *r, const ZxValue *first, const ZxValue *items,
                          size_t n) {
  ZxValue list = heap(r, ZX_ARRAY, n + 1);
  list.heap->items[0] = *first;
  for (size_t i = 0; i < n; i++) {
    list.heap->items[i + 1] = items[i];
  }
  return list;
}

static ZxValue shared_binding(ZxRuntime *r, ZxValue fn, const ZxValue *receiver) {
  ZxValue context = fn.heap->items[1];
  return context.type == ZX_VOID
             ? *receiver
             : list_after(r, receiver, context.heap->items, context.heap->length);
}

static ZxValue receiver_invoke(ZxRuntime *r, ZxValue fn, ZxValue receiver,
                               const ZxValue *args, size_t n) {
  int last = zx_was_last(r);
  ZxValue live[] = {fn, receiver, zx_void(), zx_void()};
  ZxRoots roots = {r->roots, live, 4};
  r->roots = &roots;
  const ZxValue *saved = fn.heap->items;
  if (shared_function(fn)) {
    live[3] = zx_array(r, args, n);
    live[2] = shared_binding(r, fn, &live[1]);
  } else {
    live[3] = list_after(r, &live[1], args, n);
    live[2] = saved[1];
  }
  ZxValue result = zx_call(zx_pass_last(r, last), saved[0], live + 2, 2);
  r->roots = roots.parent;
  return result;
}

static ZxValue receiver_call(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  return receiver_invoke(r, fn, zx_void(), args, n);
}

static ZxValue own_method_call(ZxRuntime *r, ZxValue fn, const ZxValue *args,
                               size_t n) {
  int last = zx_was_last(r);
  ZxValue live[] = {fn.heap->items[1], zx_void()};
  ZxRoots roots = {r->roots, live, 2};
  r->roots = &roots;
  live[1] = zx_array(r, args, n);
  ZxValue result = zx_call(zx_pass_last(r, last), fn.heap->items[0], live, 2);
  r->roots = roots.parent;
  return result;
}

/* What a program gets when it reads the function FN of a parent from OBJECT. A shared
 * method then belongs to the object, so that it can be called without a receiver, as
 * Lua and callbacks do. */
static ZxValue own_method(ZxRuntime *r, ZxValue fn, ZxValue object) {
  if (!native_function_is(r, fn, receiver_call) || !shared_function(fn)) {
    return fn;
  }
  const ZxValue *saved = fn.heap->items;
  ZxValue captures[] = {saved[0], zx_void(), saved[2], zx_number(0)};
  ZxValue live[] = {fn, object, zx_void()};
  ZxRoots roots = {r->roots, live, 3};
  r->roots = &roots;
  live[2] = captures[1] = shared_binding(r, fn, &live[1]);
  ZxValue result = zx_native_closure(r, own_method_call, captures, 4);
  r->roots = roots.parent;
  return result;
}

static ZxValue receiver_function(ZxRuntime *r, const ZxValue *args, size_t n) {
  int shared = n == 4 && args[3].type == ZX_VOID &&
               (args[1].type == ZX_ARRAY || args[1].type == ZX_VOID);
  if (n != 4 || args[0].type != ZX_FUNCTION || args[2].type != ZX_STRING ||
      (!shared && (args[3].type != ZX_NUMBER || !(args[3].number >= 0) ||
                   trunc(args[3].number) != args[3].number))) {
    zx_error("a receiver function requires a function, a context, a name and a length");
  }
  return zx_native_closure(r, receiver_call, args, 4);
}

static ZxValue invoke_with_context(ZxRuntime *r, ZxValue fn, ZxValue receiver,
                                   const ZxValue *args, size_t n, ZxValue new_target,
                                   int positional_receiver) {
  int last = zx_was_last(r);
  if (native_function_is(r, fn, receiver_call)) {
    return receiver_invoke(r, fn, receiver, args, n);
  }
  if (native_function_is(r, fn, numeric_member)) {
    return numeric_dispatch(r, fn, receiver, args, n);
  }
  if (new_target.type != ZX_VOID && fn.heap->builtin >= ZX_BUILTIN_MAP &&
      fn.heap->builtin <= ZX_BUILTIN_FINALIZATION_REGISTRY) {
    ZX_ONLY_BUILTINS(ZX_BUILTIN_MAP, ZX_BUILTIN_FINALIZATION_REGISTRY);
    return collection_create(r, fn.heap->builtin, parent_record(r, receiver), args, n);
  }
  if (native_function_is(r, fn, shadow_constructor) && new_target.type != ZX_VOID) {
    return shadow_construct(r, receiver);
  }
  if (native_function_is(r, fn, shadow_method)) {
    return shadow_dispatch(r, fn, receiver, args, n);
  }
  if (native_function_is(r, fn, shadow_call)) {
    if (new_target.type != ZX_VOID) {
      property_error(r, "wrapped functions are not constructors");
    }
    return shadow_invoke(r, fn, receiver, args, n);
  }
  if (native_function_is(r, fn, function_has_instance)) {
    return function_has_instance(r, receiver, args, n);
  }
  if (fn.type == ZX_FUNCTION && fn.heap->builtin == ZX_BUILTIN_ARRAY_FROM) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_ARRAY_FROM);
    return array_from_constructor(r, receiver, args, n);
  }
  if (fn.type == ZX_FUNCTION && fn.heap->builtin == ZX_BUILTIN_ARRAY_OF &&
      is_constructor(r, receiver) && receiver.heap->builtin != ZX_BUILTIN_ARRAY) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_ARRAY_OF);
    /* Array.of uses its constructor receiver and defines each element on the
     * resulting object, which may be an ordinary object from another realm. */
    ZxValue length = zx_number(n);
    ZxValue params[] = {receiver, zx_array(r, &length, 1)};
    ZxValue result = construct_value(r, params[0], params[1], params[0]);
    ZxRoots roots = {r->roots, &result, 1};
    r->roots = &roots;
    for (size_t i = 0; i < n; i++) {
      create_array_element(r, result, i, args[i]);
    }
    zx_set(r, result, zx_utf8(r, "length"), length);
    r->roots = roots.parent;
    return result;
  }
  if (is_exotic(fn)) {
    ZxValue params[] = {fn, receiver, zx_array(r, args, n)};
    return exotic_operation(r, ZX_OPERATION_CALL, params, 3);
  }
  if (native_function_is(r, fn, typed_static)) {
    return typed_create(r, 0, (int)fn.heap->items[0].number, receiver, args, n);
  }
  if (native_function_is(r, fn, species_getter)) {
    return receiver;
  }
  if (native_function_is(r, fn, iterator_call)) {
    return iterator_dispatch(r, receiver, fn.heap->items[0]);
  }
  if (native_function_is(r, fn, bound_sequence_call)) {
    if (new_target.type != ZX_VOID) {
      property_error(r, "sequence methods are not constructors");
    }
    return call_sequence_method(r, fn, receiver, args, n);
  }
  if (native_function_is(r, fn, call_wrapped_function)) {
    return invoke_wrapped(zx_pass_last(r, last), fn, receiver, args, n, new_target);
  }
  if (positional_receiver && fn.type == ZX_FUNCTION &&
      fn.heap->builtin == ZX_HEAP_NATIVE &&
      !native_function_is(r, fn, call_bound_function) &&
      !native_function_is(r, fn, own_method_call)) {
    /* Provider callbacks receive self in the first positional slot. Resolve
     * wrappers and separate-receiver methods above before selecting this ABI. */
    ZxScratch scratch;
    ZxValue *merged = zx_scratch_begin(r, &scratch, n + 1);
    merged[0] = receiver;
    if (n) {
      memcpy(merged + 1, args, n * sizeof *merged);
    }
    ZxValue result = zx_native_method_call(r, fn, merged, n + 1);
    zx_scratch_end(r, &scratch);
    return result;
  }
  return zx_call(zx_pass_last(r, last), fn, args, n);
}

static ZxValue invoke_with_receiver(ZxRuntime *r, ZxValue fn, ZxValue receiver,
                                    const ZxValue *args, size_t n) {
  return invoke_with_context(r, fn, receiver, args, n, zx_void(), 0);
}

/* Public method lengths are independent of the runtime's callback ABI. */
static unsigned static_method_length(int id) {
  switch (id) {
  case ZX_BUILTIN_OBJECT_DEFINE:
    return 3;
  case ZX_BUILTIN_OBJECT_ASSIGN:
  case ZX_BUILTIN_OBJECT_CREATE:
  case ZX_BUILTIN_OBJECT_DESCRIPTOR:
  case ZX_BUILTIN_OBJECT_SET_PROTOTYPE:
    return 2;
  default:
    return zx_builtin_arity(id);
  }
}

/* Returns the length of PREFIX when NAME starts with it, otherwise zero. */
static size_t name_prefix(ZxValue name, const char *prefix) {
  size_t length = strlen(prefix);
  if (name.type != ZX_STRING || name.heap->length < length) {
    return 0;
  }
  for (size_t i = 0; i < length; i++) {
    if (name.heap->text[i] != (unsigned char)prefix[i]) {
      return 0;
    }
  }
  return length;
}

/* Arrows and methods have no prototype. Their record name starts with
   "<lambda>", followed by the name inferred from the binding they initialize. */
static size_t lambda_marker(ZxValue name) {
  return name_prefix(name, "<lambda>");
}

/* Only the immediate caller of the innermost active invocation is visible.
 * An unmarked frame (in particular strict code) is a privacy boundary. */
static ZxValue sloppy_caller(ZxRuntime *r, ZxValue fn) {
  ZxValue table = *parent_slot(r, PARENT_OTHERS);
  if (table.type != ZX_OBJECT) {
    return zx_void();
  }
  ZxValue key = raw_field(r, table, zx_utf8(r, "SloppyFunctions"));
  if (key.type != ZX_OBJECT || !zx_truth(state_get(r, fn, key))) {
    return zx_void();
  }
  ZxValue body =
      native_function_is(r, fn, call_wrapped_function) ? fn.heap->items[0] : fn;
  for (ZxFrame *frame = r->frame; frame; frame = frame->parent) {
    if (frame->closure.heap == body.heap && frame->parent) {
      ZxValue caller = frame->parent->closure;
      if (caller.type == ZX_FUNCTION) {
        ZxValue marker = state_get(r, caller, key);
        if (zx_truth(marker)) {
          return marker.type == ZX_FUNCTION ? marker : caller;
        }
      }
      break;
    }
  }
  return zx_null();
}

static ZxValue function_member(ZxRuntime *r, ZxValue fn, ZxValue key) {
  if (named(key, "caller")) {
    return sloppy_caller(r, fn);
  }
  if (named(key, "constructor")) {
    return zx_void();
  }
  if (named(key, "name") || named(key, "length")) {
    if (fn.heap->data) {
      return zx_void();
    }
    if (native_function_is(r, fn, receiver_call) ||
        native_function_is(r, fn, own_method_call)) {
      return named(key, "name")    ? fn.heap->items[2]
             : shared_function(fn) ? zx_number(0)
                                   : fn.heap->items[3];
    }
    if (native_function_is(r, fn, species_getter)) {
      return named(key, "name") ? zx_utf8(r, "get [Symbol.species]") : zx_number(0);
    }
    if (fn.heap->builtin == ZX_BUILTIN_IS_ERROR) {
      return named(key, "name") ? zx_utf8(r, "isError") : zx_number(1);
    }
    const StaticMethod *tables[] = {string_statics, array_statics, number_statics,
                                    global_functions};
    size_t counts[] = {sizeof string_statics / sizeof *string_statics,
                       sizeof array_statics / sizeof *array_statics,
                       sizeof number_statics / sizeof *number_statics,
                       sizeof global_functions / sizeof *global_functions};
    for (size_t t = 0; t < sizeof tables / sizeof *tables; t++) {
      for (size_t i = 0; i < counts[t]; i++) {
        if (fn.heap->builtin == tables[t][i].id) {
          return named(key, "name") ? zx_utf8(r, tables[t][i].name)
                                    : zx_number(static_method_length(fn.heap->builtin));
        }
      }
    }
  }
  if (named(key, "name") || named(key, "length")) {
    int id = fn.heap->builtin, kind = constructor_kind(id);
    if (kind && named(key, "length")) {
      return zx_number(id >= ZX_BUILTIN_MAP && id <= ZX_BUILTIN_WEAK_SET ? 0
                       : id == ZX_BUILTIN_SUPPRESSED_ERROR               ? 3
                       : id == ZX_BUILTIN_AGGREGATE_ERROR                ? 2
                                                                         : 1);
    }
    if (kind) {
      return zx_utf8(r, parent_name(kind));
    }
  }
  if (native_function_is(r, fn, bound_sequence_call)) {
    ZxValue method = fn.heap->items[1];
    if (named(key, "name")) {
      return method;
    }
    int kind = (int)fn.heap->items[2].number;
    if (named(key, "length")) {
      const ZxMethodEntry *entry = method_find(r, kind, method);
      return zx_number(entry ? entry->length : 0);
    }
  }
  int wrapped = native_function_is(r, fn, call_wrapped_function);
  ZxValue raw = wrapped ? fn.heap->items[0] : fn;
  if (raw.heap->builtin != ZX_HEAP_CLOSURE) {
    return zx_void();
  }
  ZxFunction *body = &r->program.functions[raw.heap->function];
  if (named(key, "name")) {
    ZxValue name = r->program.strings[body->name];
    size_t marker = lambda_marker(name);
    if (marker) {
      return zx_string(r, name.heap->text + marker, name.heap->length - marker);
    }
    /* An anonymous class keeps only the private key the compiler gave it. */
    return name_prefix(name, "[[Class") ? zx_utf8(r, "") : name;
  }
  if (named(key, "length")) {
    return wrapped ? fn.heap->items[3] : zx_number(body->arity);
  }
  if (named(key, "prototype")) {
    if (lambda_marker(r->program.strings[body->name]) ||
        body->result == ZX_RESULT_ASYNC) {
      return zx_void();
    }
    if (!raw.heap->closure_prototype) {
      ZxValue constructor = zx_utf8(r, "constructor");
      ZxValue prototype = zx_object(r, &constructor, &fn, 1);
      save_state(r, prototype, constructor,
                 (PropertyState){.flags = PROP_WRITE | PROP_CONFIG});
      raw.heap->closure_prototype = prototype.heap;
    }
    return (ZxValue){ZX_OBJECT, .heap = raw.heap->closure_prototype};
  }
  return zx_void();
}
