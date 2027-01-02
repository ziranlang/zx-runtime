/* Descriptor conversion and ordinary internal operations. The descriptors
 * exposed to user code are snapshots, never references to the side table. */
static ZxValue empty_function(ZxRuntime *, ZxValue, const ZxValue *, size_t);
static ZxValue standalone_function(ZxRuntime *, ZxValue, const ZxValue *, size_t);

/* The function of a buffer's or numeric array's class. Constructing one takes
 * new_numeric. */
static ZxValue construct_numeric(ZxRuntime *r, ZxValue fn, const ZxValue *args,
                                 size_t n) {
  (void)args;
  (void)n;
  char text[64];
  snprintf(text, sizeof text, "Constructor %s requires 'new'",
           zx_view_names[(int)fn.heap->items[0].number]);
  property_error(r, text);
}

static ZxValue new_numeric(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  ZxValue values[5] = {fn.heap->items[0], zx_number(ZX_TA_NEW)};
  size_t count = n > 3 ? 3 : n;
  for (size_t i = 0; i < count; i++) {
    values[i + 2] = args[i];
  }
  return numeric_constructor(r, values, count + 2);
}

static int has_field(ZxRuntime *r, ZxValue obj, const char *name) {
  return zx_has(r, obj, zx_utf8(r, name));
}

static ZxValue read_field(ZxRuntime *r, ZxValue obj, const char *name) {
  return zx_get(r, obj, zx_utf8(r, name));
}

static ZxValue constructor_prototype(ZxRuntime *r, ZxValue constructor) {
  ZxValue prototype = read_field(r, constructor, "prototype");
  if (prototype.type == ZX_VOID && constructor.heap->builtin == ZX_HEAP_CLOSURE &&
      !own_field(r, function_fields(r, constructor, 0), zx_utf8(r, "prototype"))) {
    prototype = zx_object(r, NULL, NULL, 0);
    builtin_field(r, prototype, "constructor", constructor, PROP_WRITE | PROP_CONFIG);
    builtin_field(r, function_fields(r, constructor, 1), "prototype", prototype,
                  PROP_WRITE);
  }
  return prototype;
}

static ZxValue constructor_realm_target(ZxRuntime *, ZxValue);

static ZxValue numeric_prototype(ZxRuntime *r, ZxValue constructor, int kind) {
  if (constructor.type == ZX_VOID) {
    return zx_void();
  }
  ZxValue proto = constructor_prototype(r, constructor);
  if (proxy_object(proto)) {
    return proto;
  }
  ZxValue realm = constructor_realm_target(r, constructor);
  if (native_function_is(r, realm, empty_function)) {
    return realm.heap->items[1].heap->items[PARENT_VIEWS + kind];
  }
  return zx_void();
}

static int extensible(ZxRuntime *r, ZxValue obj) {
  if (!proxy_object(obj) || template_array(obj)) {
    return 0;
  }
  if (is_exotic(obj)) {
    return zx_truth(exotic_operation(r, ZX_OPERATION_EXTENSIBLE, &obj, 1));
  }
  ZxValue fields =
      obj.type == ZX_ARRAY ? array_fields(r, obj, 0) : property_storage(r, obj, 0);
  ObjectIndex *info = fields.type == ZX_OBJECT ? fields.heap->data : NULL;
  return !info || !info->fixed;
}

static int prevent_extensions(ZxRuntime *r, ZxValue target) {
  if (!proxy_object(target) || template_array(target)) {
    return 1;
  }
  if (is_exotic(target)) {
    return zx_truth(exotic_operation(r, ZX_OPERATION_PREVENT_EXTENSIONS, &target, 1));
  }
  NumericView *view = as_view(target);
  NumericBuffer *buffer = view ? as_buffer(view->buffer) : NULL;
  if (view && (view->tracking || (buffer && buffer->resizable && !buffer->shareable))) {
    return 0;
  }
  ZxValue fields = target.type == ZX_ARRAY ? array_fields(r, target, 1)
                                           : property_storage(r, target, 1);
  if (fields.type != ZX_OBJECT) {
    return 0;
  }
  object_info(r, fields)->fixed = 1;
  return 1;
}

static int set_parent(ZxRuntime *r, ZxValue obj, ZxValue parent) {
  if (parent.type != ZX_NULL && !proxy_object(parent)) {
    property_error(r, "invalid prototype");
  }
  if (equal(object_prototype(r, obj), parent)) {
    return 1;
  }
  if (!proxy_object(obj) || !extensible(r, obj) || parent_is_root(r, obj)) {
    return 0;
  }
  for (ZxValue v = parent; proxy_object(v) && !is_exotic(v);
       v = object_prototype(r, v)) {
    if (equal(obj, v)) {
      return 0;
    }
  }
  if (obj.type == ZX_OBJECT) {
    note_parent_change(r, obj.heap);
  }
  if (obj.type == ZX_USERDATA) {
    obj.heap->items[1] = parent;
    if (zx_is_promise(obj) && obj.heap->items[0].type == ZX_OBJECT) {
      object_info(r, obj.heap->items[0])->prototype = parent;
    }
  } else if (obj.type == ZX_FUNCTION) {
    object_info(r, function_fields(r, obj, 1))->prototype = parent;
  } else if (obj.type == ZX_ARRAY) {
    object_info(r, array_fields(r, obj, 1))->prototype = parent;
  } else {
    link_parent(r, obj, parent);
  }
  return 1;
}

static ZxValue property_storage(ZxRuntime *r, ZxValue target, int create) {
  if (target.type == ZX_FUNCTION) {
    /* Reflection must see the lazy own properties even on the first read. */
    return function_fields(r, target, 1);
  }
  if (zx_is_promise(target)) {
    ZxValue *fields = target.heap->items;
    if (fields->type == ZX_VOID && create) {
      *fields = zx_object(r, NULL, NULL, 0);
    }
    return *fields;
  }
  if (buffer_or_data_view(target)) {
    ZxValue *fields = target.heap->items;
    if (fields->type == ZX_VOID && create) {
      *fields = zx_object(r, NULL, NULL, 0);
    }
    return *fields;
  }
  if (zx_collection_kind(target) || as_view(target) || host_object(target)) {
    ZxValue *fields = &target.heap->items[2];
    if (fields->type == ZX_VOID && create) {
      *fields = zx_object(r, NULL, NULL, 0);
    }
    return *fields;
  }
  return target;
}

/* Inspect slots without running the property's getter. The same representation
 * drives both reflection and compatibility checks on redefinition. */
static int own_property(ZxRuntime *r, ZxValue target, ZxValue key, PropertyState *state,
                        ZxValue *value) {
  size_t index;
  if (target.type == ZX_ARRAY) {
    if (named(key, "length")) {
      *value = zx_number(array_length(r, target));
    } else if (array_key(key, &index) && index < target.heap->length) {
      *value = target.heap->items[index];
      if (is_hole(*value)) {
        *value = zx_void();
        return 0;
      }
    } else {
      ZxValue fields = array_fields(r, target, 0);
      if (!own_field(r, fields, key)) {
        return 0;
      }
      *value = raw_field(r, fields, key);
    }
    *state = property_state(r, target, key);
    return 1;
  }
  if (target.type == ZX_STRING) {
    if (named(key, "length")) {
      *value = zx_number(target.heap->length);
      return 1;
    }
    if (!array_key(key, &index) || index >= target.heap->length) {
      return 0;
    }
    state->flags = PROP_ENUM;
    *value = zx_get(r, target, zx_number(index));
    return 1;
  }
  NumericView *view = as_view(target);
  double numeric;
  if (view && typed_index(r, key, &numeric)) {
    if (!isfinite(numeric) || numeric < 0 || signbit(numeric) ||
        trunc(numeric) != numeric || numeric >= view->length) {
      return 0;
    }
    state->flags = immutable_elements(target) ? PROP_ENUM : PROP_DEFAULT;
    *value = view_read(view, (size_t)numeric);
    return 1;
  }
  ZxValue fields = property_storage(r, target, 0);
  if (own_field(r, fields, key)) {
    *state = property_state(r, fields, key);
    *value = raw_field(r, fields, key);
    return 1;
  }
  if (target.type == ZX_FUNCTION && named(key, "prototype")) {
    *value = function_member(r, target, key);
    state->flags = target.heap->builtin >= 0 ? 0 : PROP_WRITE;
    return value->type != ZX_VOID;
  }
  return 0;
}

static ZxValue get_descriptor(ZxRuntime *r, ZxValue target, ZxValue key) {
  if (target.type == ZX_VOID || target.type == ZX_NULL) {
    property_error(r, "expected a property target");
  }
  ZxValue pair[] = {target, key}, hosted;
  if (is_exotic(target)) {
    return exotic_operation(r, ZX_OPERATION_OWN_PROPERTY, pair, 2);
  }
  if (host_answers(r, ZX_OPERATION_OWN_PROPERTY, pair, 2, &hosted)) {
    return hosted;
  }
  PropertyState state = {0};
  ZxValue value = zx_void();
  if (!own_property(r, target, key, &state, &value)) {
    return zx_void();
  }
  int accessor = state.flags & PROP_ACCESSOR;
  ZxValue keys[] = {zx_utf8(r, accessor ? "get" : "value"),
                    zx_utf8(r, accessor ? "set" : "writable"), zx_utf8(r, "enumerable"),
                    zx_utf8(r, "configurable")};
  ZxValue values[] = {accessor ? state.get : value,
                      accessor ? state.set : zx_boolean(!!(state.flags & PROP_WRITE)),
                      zx_boolean(!!(state.flags & PROP_ENUM)),
                      zx_boolean(!!(state.flags & PROP_CONFIG))};
  return zx_object(r, keys, values, 4);
}

/* ToPropertyDescriptor observes inherited fields in order. Use a private
 * null-prototype record to retain presence separately from undefined. */
static ZxValue convert_descriptor(ZxRuntime *r, ZxValue spec) {
  if (!proxy_object(spec)) {
    property_error(r, "expected a property descriptor object");
  }
  const char *const names[] = {"enumerable", "configurable", "value",
                               "writable",   "get",          "set"};
  ZxValue live[] = {spec, zx_object(r, NULL, NULL, 0), zx_void()};
  live[1].heap->builtin = ZX_NULL_PROTOTYPE;
  ZxRoots roots = {r->roots, live, 3};
  r->roots = &roots;
  int accessor = 0, data = 0;
  for (int i = 0; i < 6; i++) {
    live[2] = zx_utf8(r, names[i]);
    if (!zx_has(r, spec, live[2])) {
      continue;
    }
    ZxValue value = zx_get(r, spec, live[2]);
    if (i == 2 || i == 3) {
      data = 1;
    } else if (i >= 4) {
      accessor = 1;
      if (value.type != ZX_VOID && value.type != ZX_FUNCTION) {
        property_error(r, "expected an accessor function");
      }
    }
    if (i < 2 || i == 3) {
      value = zx_boolean(zx_truth(value));
    }
    put_field(r, live[1], live[2], value);
  }
  if (data && accessor) {
    property_error(r, "invalid mixed accessor and data descriptor");
  }
  r->roots = roots.parent;
  return live[1];
}

static int apply_descriptor(ZxRuntime *r, ZxValue target, ZxValue key, ZxValue spec) {
  if (is_exotic(target)) {
    ZxValue args[] = {target, key, spec};
    return zx_truth(exotic_operation(r, ZX_OPERATION_DEFINE, args, 3));
  }
  int data = has_field(r, spec, "value") || has_field(r, spec, "writable");
  int accessor = has_field(r, spec, "get") || has_field(r, spec, "set");
  NumericView *view = as_view(target);
  double numeric;
  if (view && typed_index(r, key, &numeric)) {
    if (immutable_elements(target)) {
      return typed_array_valid_index(target, numeric) && !accessor &&
             !zx_truth(read_field(r, spec, "configurable")) &&
             !zx_truth(read_field(r, spec, "writable")) &&
             (!has_field(r, spec, "enumerable") ||
              zx_truth(read_field(r, spec, "enumerable"))) &&
             (!has_field(r, spec, "value") ||
              same_value(view_read(view, (size_t)numeric),
                         read_field(r, spec, "value")));
    }
    if (!isfinite(numeric) || numeric < 0 || signbit(numeric) ||
        trunc(numeric) != numeric || numeric >= view->length || accessor ||
        (has_field(r, spec, "configurable") &&
         !zx_truth(read_field(r, spec, "configurable"))) ||
        (has_field(r, spec, "enumerable") &&
         !zx_truth(read_field(r, spec, "enumerable"))) ||
        (has_field(r, spec, "writable") &&
         !zx_truth(read_field(r, spec, "writable")))) {
      return 0;
    }
    if (has_field(r, spec, "value")) {
      view_write(view, (size_t)numeric, read_field(r, spec, "value"));
    }
    return 1;
  }
  int length = target.type == ZX_ARRAY && named(key, "length");
  if (length && has_field(r, spec, "value")) {
    size_t size = checked_array_length(r, read_field(r, spec, "value"));
    put_field(r, spec, zx_utf8(r, "value"), zx_number(size));
  }
  PropertyState old = {0};
  ZxValue previous = zx_void();
  int exists = own_property(r, target, key, &old, &previous);
  if (!exists && !extensible(r, target)) {
    return 0;
  }
  PropertyState state = old;
  ZxValue value = previous;
  if (data && (old.flags & PROP_ACCESSOR)) {
    state.flags &= ~PROP_ACCESSOR;
    state.get = state.set = zx_void();
  } else if (accessor) {
    state.flags = (state.flags & ~PROP_WRITE) | PROP_ACCESSOR;
    value = zx_void();
    if (has_field(r, spec, "get")) {
      state.get = read_field(r, spec, "get");
    }
    if (has_field(r, spec, "set")) {
      state.set = read_field(r, spec, "set");
    }
  }
  if (has_field(r, spec, "value")) {
    value = read_field(r, spec, "value");
  }
  const char *const attributes[] = {"writable", "enumerable", "configurable"};
  for (int i = 0; i < 3; i++) {
    if (has_field(r, spec, attributes[i])) {
      if (zx_truth(read_field(r, spec, attributes[i]))) {
        state.flags |= 1 << i;
      } else {
        state.flags &= ~(1 << i);
      }
    }
  }
  if (exists && !(old.flags & PROP_CONFIG)) {
    if ((state.flags ^ old.flags) & (PROP_ACCESSOR | PROP_ENUM | PROP_CONFIG)) {
      return 0;
    }
    if (old.flags & PROP_ACCESSOR) {
      if (!equal(state.get, old.get) || !equal(state.set, old.set)) {
        return 0;
      }
    } else if (!(old.flags & PROP_WRITE) &&
               ((state.flags & PROP_WRITE) || !same_value(value, previous))) {
      return 0;
    }
  }
  if (template_array(target)) {
    return 1;
  }
  if (target.type == ZX_ARRAY) {
    size_t index;
    if (length) {
      int ok = resize_array(r, target, (size_t)value.number);
      if (old.flags != state.flags) {
        save_state(r, target, key, state);
      }
      return ok;
    }
    if (array_key(key, &index)) {
      if (index >= array_length(r, target) &&
          !(property_state(r, target, zx_utf8(r, "length")).flags & PROP_WRITE)) {
        return 0;
      }
      put_array_index(r, target, index, value);
      save_state(r, target, key, state);
      return 1;
    }
    target = array_fields(r, target, 1);
  }
  target = property_storage(r, target, 1);
  if (target.type != ZX_OBJECT) {
    return 0;
  }
  put_field(r, target, key, value);
  save_state(r, target, key, state);
  return 1;
}

static int define_field(ZxRuntime *r, ZxValue target, ZxValue key, ZxValue spec) {
  if (!proxy_object(target)) {
    property_error(r, "expected a property target object");
  }
  ZxValue live[] = {target, key, spec};
  ZxRoots roots = {r->roots, live, 3};
  r->roots = &roots;
  live[2] = convert_descriptor(r, spec);
  int ok = apply_descriptor(r, target, key, live[2]);
  r->roots = roots.parent;
  return ok;
}

static ZxValue all_keys(ZxRuntime *r, ZxValue target) {
  if (is_exotic(target)) {
    return exotic_operation(r, ZX_OPERATION_OWN_KEYS, &target, 1);
  }
  ZxValue keys = own_string_keys(r, target);
  ZxValue symbols = own_symbols(r, symbol_storage(r, target));
  for (size_t i = 0; i < symbols.heap->length; i++) {
    put_array_index(r, keys, keys.heap->length, symbols.heap->items[i]);
  }
  return keys;
}

static ZxValue define_many(ZxRuntime *r, ZxValue target, ZxValue source) {
  if (!proxy_object(target) || source.type == ZX_NULL || source.type == ZX_VOID) {
    property_error(r, "expected an object and properties");
  }
  ZxValue live[] = {target, source, zx_void(), zx_void()};
  ZxRoots roots = {r->roots, live, 4};
  r->roots = &roots;
  live[2] = all_keys(r, source);
  size_t count = live[2].heap->length;
  live[3] = heap(r, ZX_ARRAY, count);
  for (size_t i = 0; i < count; i++) {
    ZxValue key = live[2].heap->items[i];
    ZxValue desc = get_descriptor(r, source, key);
    if (desc.type != ZX_VOID && zx_truth(read_field(r, desc, "enumerable"))) {
      live[3].heap->items[i] = convert_descriptor(r, zx_get(r, source, key));
    }
  }
  /* No property is defined until all conversions have succeeded. */
  for (size_t i = 0; i < count; i++) {
    ZxValue spec = live[3].heap->items[i];
    if (spec.type != ZX_VOID &&
        !apply_descriptor(r, target, live[2].heap->items[i], spec)) {
      property_error(r, "cannot define property");
    }
  }
  r->roots = roots.parent;
  return target;
}

/* A proxy sees only the attributes being changed. */
static int freeze(ZxRuntime *r, ZxValue obj) {
  if (!proxy_object(obj) || template_array(obj)) {
    return 1;
  }
  if (!prevent_extensions(r, obj)) {
    return 0;
  }
  ZxValue live[] = {all_keys(r, obj), zx_void(), zx_void()};
  ZxRoots roots = {r->roots, live, 3};
  r->roots = &roots;
  int ok = 1;
  for (size_t i = 0; ok && i < live[0].heap->length; i++) {
    ZxValue key = live[0].heap->items[i];
    live[1] = get_descriptor(r, obj, key);
    if (live[1].type == ZX_VOID) {
      continue;
    }
    live[2] = zx_object(r, NULL, NULL, 0);
    live[2].heap->builtin = ZX_NULL_PROTOTYPE;
    put_field(r, live[2], zx_utf8(r, "configurable"), zx_boolean(0));
    if (own_field(r, live[1], zx_utf8(r, "writable"))) {
      put_field(r, live[2], zx_utf8(r, "writable"), zx_boolean(0));
    }
    ok = apply_descriptor(r, obj, key, live[2]);
  }
  r->roots = roots.parent;
  return ok;
}

enum { STATE_KEY, STATE_NAME, STATE_VALUE, STATE_LENGTH };

static ZxValue *exotic_hidden(ZxValue);

/* The [key, name, value] of STATE_SET, or NULL. */
static ZxValue *object_state(ZxValue value) {
  const ZxValue *hidden = exotic_hidden(value);
  if (hidden) {
    return hidden->type == ZX_ARRAY ? hidden->heap->items : NULL;
  }
  const ObjectIndex *info = value.type == ZX_OBJECT ? value.heap->data : NULL;
  return info && info->state.type == ZX_ARRAY ? info->state.heap->items : NULL;
}

/* Give COPY the state of SOURCE and its parent, whose methods read the state.
 * A state that is not a plain value belongs to its module: the result is 0. */
int zx_copy_state(ZxRuntime *r, ZxValue source, ZxValue copy) {
  const ZxValue *state = object_state(source);
  if (!state) {
    return 1;
  }
  int type = state[STATE_VALUE].type;
  if (type != ZX_NUMBER && type != ZX_STRING && type != ZX_BOOLEAN && type != ZX_NULL &&
      type != ZX_VOID) {
    return 0;
  }
  ZxValue fresh = zx_array(r, state, STATE_LENGTH);
  ObjectIndex *info = object_info(r, copy);
  info->state = fresh;
  info->prototype = parent_record(r, source);
  return 1;
}

/* STATE_SET (object or function, key, name, value). The key is compared by identity, so
 * only the module that made it can read or replace the state. With a parent and
 * no object, the result is a new object: nothing refers to it yet, so it needs
 * none of the checks for changing a parent. */
static ZxValue state_set(ZxRuntime *r, const ZxValue *args, size_t n) {
  if (n == STATE_LENGTH + 2 && args[0].type == ZX_VOID && args[1].type == ZX_OBJECT &&
      args[2].type == ZX_STRING && proxy_object(args[4])) {
    ZxValue made = zx_object(r, NULL, NULL, 0);
    ZxRoots roots = {r->roots, &made, 1};
    r->roots = &roots;
    ObjectIndex *info = object_info(r, made);
    info->prototype = args[4];
    info->state = zx_array(r, args + 1, STATE_LENGTH);
    r->roots = roots.parent;
    return made;
  }
  ZxValue *hidden = n ? exotic_hidden(args[0]) : NULL;
  ZxValue target = n && args[0].type == ZX_FUNCTION && !hidden
                       ? function_fields(r, args[0], 1)
                       : args[0];
  if (n != STATE_LENGTH + 1 || (target.type != ZX_OBJECT && !hidden) ||
      args[1].type != ZX_OBJECT || args[2].type != ZX_STRING) {
    zx_error("a hidden state requires an ordinary object, a key object and a name");
  }
  /* Frames execute the private body. Remember the public callable on that
   * body for caller reflection, without retaining inactive invocations. */
  if (native_function_is(r, args[0], call_wrapped_function) &&
      named(args[2], "Function") &&
      equal(args[1], named_prototype(r, zx_utf8(r, "SloppyFunctions")))) {
    ZxValue body[] = {args[0].heap->items[0], args[1], args[2], args[0]};
    state_set(r, body, 4);
  }
  ZxValue *state = object_state(hidden ? args[0] : target);
  if (!state) {
    ZxValue fresh = zx_array(r, args + 1, STATE_LENGTH);
    *(hidden ? hidden : &object_info(r, target)->state) = fresh;
  } else if (state[STATE_KEY].heap != args[1].heap) {
    property_error(r, "the object already has a state of another module");
  } else {
    state[STATE_NAME] = args[2];
    state[STATE_VALUE] = args[3];
  }
  return zx_void();
}

static ZxValue state_get(ZxRuntime *r, ZxValue value, ZxValue key) {
  if (value.type == ZX_FUNCTION && !exotic_hidden(value)) {
    value = function_fields(r, value, 0);
  }
  const ZxValue *state = object_state(value);
  return state && key.type == ZX_OBJECT && state[STATE_KEY].heap == key.heap
             ? state[STATE_VALUE]
             : zx_void();
}

static ZxValue state_name(ZxValue value) {
  const ZxValue *state = object_state(value);
  return state ? state[STATE_NAME] : zx_void();
}

static ZxValue object_tag(ZxRuntime *r, ZxValue target) {
  if (target.type == ZX_VOID || target.type == ZX_NULL) {
    return zx_utf8(r, target.type == ZX_VOID ? "[object Undefined]" : "[object Null]");
  }
  ZxValue primitive = target;
  if (target.type == ZX_OBJECT && target.heap->data) {
    primitive = ((ObjectIndex *)target.heap->data)->boxed;
  }
  const char *tag = is_array_object(r, target)     ? "Array"
                    : target.type == ZX_FUNCTION   ? "Function"
                    : primitive.type == ZX_STRING  ? "String"
                    : primitive.type == ZX_BOOLEAN ? "Boolean"
                    : primitive.type == ZX_NUMBER  ? "Number"
                    : error_kind(target)           ? "Error"
                                                   : "Object";
  ZxValue obj = proxy_object(target) ? target : object_prototype(r, target);
  ZxValue custom = well_known_get(r, obj, "toStringTag");
  if (custom.type != ZX_STRING) {
    const ZxValue *state = object_state(target);
    custom = state ? state[STATE_NAME] : zx_utf8(r, tag);
  }
  return zx_join_strings(r, zx_join_strings(r, zx_utf8(r, "[object "), custom),
                         zx_utf8(r, "]"));
}

/* Before Object.prototype exists, a record without a parent has only its
 * constructor. Whatever a language module puts on Object.prototype makes the
 * prototype, and records find it through their parent from then on. */
static ZxValue object_member(ZxRuntime *r, ZxValue obj, ZxValue key) {
  (void)obj;
  if (!named(key, "constructor")) {
    return zx_void();
  }
  return zx_builtin(r, ZX_BUILTIN_OBJECT);
}

#include "exotic.h"

/* GetFunctionRealm follows bound targets only when the prototype is not an
 * object. The state of a delegating constructor starts with its target. */
static ZxValue constructor_realm_target(ZxRuntime *r, ZxValue constructor) {
  for (;;) {
    ExoticData *exotic = exotic_data(constructor);
    if (native_function_is(r, constructor, call_bound_function)) {
      constructor = constructor.heap->items[0];
    } else if (exotic && exotic->revoked) {
      property_error(r, "cannot perform an operation on a revoked object");
    } else if (exotic && exotic->state.type == ZX_ARRAY && exotic->state.heap->length) {
      constructor = exotic->state.heap->items[0];
    } else {
      return constructor;
    }
  }
}

/* Read the private table captured by a function without consulting visible fields. */
static ZxValue captured_parent_table(ZxRuntime *r, ZxValue fn) {
  fn = constructor_realm_target(r, fn);
  return native_function_is(r, fn, empty_function)
             ? fn.heap->items[1].heap->items[PARENT_OTHERS]
             : zx_void();
}

/* [[Construct]] is independent of public name, prototype and proxy traps. */
static int is_constructor(ZxRuntime *r, ZxValue fn) {
  while (native_function_is(r, fn, call_bound_function) ||
         native_function_is(r, fn, call_wrapped_function)) {
    fn = fn.heap->items[0];
  }
  if (fn.type != ZX_FUNCTION) {
    return 0;
  }
  int id = fn.heap->builtin;
  if (id == ZX_HEAP_CLOSURE) {
    ZxFunction *body = &r->program.functions[fn.heap->function];
    return body->result != ZX_RESULT_ASYNC &&
           !lambda_marker(r->program.strings[body->name]);
  }
  if (id != ZX_HEAP_NATIVE) {
    return constructor_kind(id) || id == ZX_BUILTIN_DOM_PARSER;
  }
  ExoticData *exotic = exotic_data(fn);
  if (exotic) {
    return (exotic->kind & EXOTIC_CONSTRUCTIBLE) != 0;
  }
  if (fn.heap->function >= r->native_count) {
    return 0;
  }
  ZxNative entry = r->natives[fn.heap->function].function;
  return entry == construct_numeric || entry == empty_function ||
         entry == standalone_function || entry == r->function_constructor ||
         entry == shadow_constructor ||
         (r->host_constructor && r->host_constructor(entry));
}

/* [[Construct]] with an explicit new target over a dense argument array. */
static ZxValue construct_value(ZxRuntime *r, ZxValue target, ZxValue list,
                               ZxValue new_target) {
  if (!is_constructor(r, target) || !is_constructor(r, new_target)) {
    property_error(r, "expected a constructor");
  }
  ZxValue call[] = {target, list, new_target};
  ZxRoots roots = {r->roots, call, 3};
  r->roots = &roots;
  ZxValue result = object_operation(r, METHOD_CONSTRUCT, call, 3);
  r->roots = roots.parent;
  return result;
}

static int property_key_value(ZxValue key) {
  return key.type == ZX_STRING || zx_is_symbol(key);
}

/* Strict object operations take objects, property keys and dense argument
 * arrays only; any other operand is an engine error, with no conversion.
 * Calls and construction fail as the engine's own call and new do. The
 * predicates and changes give 1 or 0. */
static ZxValue strict_operation(ZxRuntime *r, int id, const ZxValue *args, size_t n) {
  static const unsigned char arity[] = {3, 4, 2, 3, 2, 1, 2, 1, 3, 3, 1};
  if (n != arity[id - ZX_BUILTIN_PROPERTY_GET]) {
    zx_error("invalid object operation arguments");
  }
  if (id == ZX_BUILTIN_IS_CONSTRUCTOR) {
    return zx_number(is_constructor(r, args[0]));
  }
  if (id == ZX_BUILTIN_CALL_THIS || id == ZX_BUILTIN_CONSTRUCT) {
    ZxValue list = args[id == ZX_BUILTIN_CALL_THIS ? 2 : 1];
    if (list.type != ZX_ARRAY || array_length(r, list) != list.heap->length) {
      zx_error("calls require a dense argument array");
    }
    return id == ZX_BUILTIN_CALL_THIS
               ? invoke_with_receiver(r, args[0], args[1], list.heap->items,
                                      list.heap->length)
               : construct_value(r, args[0], list, args[2]);
  }
  if (!proxy_object(args[0])) {
    property_error(r, "object operations require an object");
  }
  /* PROPERTY_HAS takes the keys that GET takes. */
  if (id <= ZX_BUILTIN_PROPERTY_DELETE && id != ZX_BUILTIN_PROPERTY_HAS &&
      !property_key_value(args[1])) {
    property_error(r, "object operations require a string or symbol key");
  }
  if ((id == ZX_BUILTIN_PROPERTY_DEFINE && !proxy_object(args[2])) ||
      (id == ZX_BUILTIN_PARENT_SET && args[1].type != ZX_NULL &&
       !proxy_object(args[1]))) {
    property_error(r, "object operations require an object operand");
  }
  static const int methods[] = {METHOD_GET,           METHOD_SET,    METHOD_HAS,
                                METHOD_DEFINE,        METHOD_DELETE, METHOD_KEYS,
                                METHOD_SET_PROTOTYPE, METHOD_PREVENT};
  int method = methods[id - ZX_BUILTIN_PROPERTY_GET];
  ZxValue result = object_operation(r, method, args, n);
  return method == METHOD_GET || method == METHOD_KEYS ? result
                                                       : zx_number(zx_truth(result));
}

/* The parent that a new object around a plain value stores. The initializer of that
 * parent can make one, which gets its own parent afterwards. */
static ZxValue boxed_parent(ZxRuntime *r, ZxValue value) {
  const ZxImageParent *parent = image_parent(r, kind_of(r, value));
  return parent && parent->making ? zx_null() : object_prototype(r, value);
}

static ZxValue reflection_builtin(ZxRuntime *r, int id, const ZxValue *args, size_t n) {
  if (id >= ZX_BUILTIN_PROPERTY_GET && id <= ZX_BUILTIN_IS_CONSTRUCTOR) {
    return strict_operation(r, id, args, n);
  }
  return object_operation(r, id, args, n);
}

static ZxValue object_operation(ZxRuntime *r, int id, const ZxValue *args, size_t n) {
  ZxValue target = n ? args[0] : zx_void(), arg = n > 1 ? args[1] : zx_void(),
          third = n > 2 ? args[2] : zx_void();
  if (id == ZX_BUILTIN_OBJECT) {
    ZX_ONLY_BUILTIN(ZX_BUILTIN_OBJECT);
    if (target.type == ZX_OBJECT || target.type == ZX_ARRAY ||
        target.type == ZX_FUNCTION ||
        (target.type == ZX_USERDATA && !zx_is_symbol(target) && !big_data(target))) {
      return target;
    }
    ZxValue result = zx_object(r, NULL, NULL, 0);
    if (target.type != ZX_VOID && target.type != ZX_NULL) {
      ObjectIndex *info = object_info(r, result);
      info->boxed = target;
      info->prototype = boxed_parent(r, target);
      if (target.type == ZX_STRING) {
        builtin_field(r, result, "length", zx_number(target.heap->length), 0);
        for (size_t i = 0; i < target.heap->length; i++) {
          ZxValue key = zx_text(r, zx_number(i));
          put_field(r, result, key, zx_string(r, target.heap->text + i, 1));
          save_state(r, result, key, (PropertyState){.flags = PROP_ENUM});
        }
      }
    }
    return result;
  }
  int reflect = id >= METHOD_GET;
  if (is_exotic(target)) {
    if (reflect && id != METHOD_DEFINE) {
      return exotic_operation(r, id - METHOD_GET, args, n);
    }
    if (id == ZX_BUILTIN_OBJECT_DESCRIPTOR) {
      return exotic_operation(r, ZX_OPERATION_OWN_PROPERTY, args, n);
    }
    if (id == ZX_BUILTIN_OBJECT_EXTENSIBLE) {
      return zx_boolean(
          zx_truth(exotic_operation(r, ZX_OPERATION_EXTENSIBLE, args, n)));
    }
    if (id == ZX_BUILTIN_OBJECT_PREVENT || id == ZX_BUILTIN_OBJECT_SET_PROTOTYPE ||
        id == ZX_BUILTIN_DELETE) {
      int operation = id == ZX_BUILTIN_OBJECT_PREVENT ? ZX_OPERATION_PREVENT_EXTENSIONS
                      : id == ZX_BUILTIN_DELETE       ? ZX_OPERATION_DELETE
                                                      : ZX_OPERATION_SET_PARENT;
      if (!zx_truth(exotic_operation(r, operation, args, n))) {
        property_error(r, "the object refused the operation");
      }
      return id == ZX_BUILTIN_DELETE ? zx_boolean(1) : target;
    }
  }
  if (reflect && !proxy_object(target)) {
    property_error(r, "object operation requires an object");
  }
  /* Host objects with their own property behavior, such as a WindowProxy. */
  ZxValue hosted;
  int method = reflect                              ? id
               : id == ZX_BUILTIN_OBJECT_DESCRIPTOR ? METHOD_DESCRIPTOR
               : id == ZX_BUILTIN_DELETE            ? METHOD_DELETE
               : id == ZX_BUILTIN_OBJECT_DEFINE     ? METHOD_DEFINE
                                                    : 0;
  if (target.type == ZX_USERDATA && !is_exotic(target) && r->host_method && method &&
      r->host_method(r, method - METHOD_GET, args, n, &hosted)) {
    if (id == ZX_BUILTIN_DELETE && !zx_truth(hosted)) {
      property_error(r, "cannot delete non-configurable property");
    }
    if (id == ZX_BUILTIN_OBJECT_DEFINE) {
      if (!zx_truth(hosted)) {
        property_error(r, "cannot redefine property");
      }
      return target;
    }
    return hosted;
  }
  switch (id) {
  case ZX_BUILTIN_OBJECT_DESCRIPTOR:
  case METHOD_DESCRIPTOR:
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_OBJECT_DESCRIPTOR) ||
               ZX_USES_BUILTIN(ZX_BUILTIN_PROPERTY_GET) || ZX_EXISTS(ZX_PART_EXOTIC));
    return get_descriptor(r, target, property_key(r, arg));
  case ZX_BUILTIN_OBJECT_CREATE: {
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_OBJECT_CREATE));
    ZxValue result = zx_object(r, NULL, NULL, 0);
    if (!set_parent(r, result, target)) {
      property_error(r, "invalid object prototype");
    }
    return arg.type == ZX_VOID ? result : define_many(r, result, arg);
  }
  case ZX_BUILTIN_OBJECT_DEFINE:
  case METHOD_DEFINE: {
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_OBJECT_DEFINE) ||
               ZX_USES_BUILTIN(ZX_BUILTIN_PROPERTY_DEFINE) ||
               ZX_EXISTS(ZX_PART_EXOTIC));
    int ok = define_field(r, target, property_key(r, arg), third);
    if (reflect) {
      return zx_boolean(ok);
    }
    if (!ok) {
      property_error(r, "cannot redefine property");
    }
    return target;
  }
  case ZX_BUILTIN_OBJECT_FREEZE:
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_OBJECT_FREEZE));
    if (!freeze(r, target)) {
      property_error(r, "cannot set object integrity level");
    }
    return target;
  case ZX_BUILTIN_OBJECT_PREVENT:
  case METHOD_PREVENT:
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_OBJECT_PREVENT) ||
               ZX_USES_BUILTIN(ZX_BUILTIN_EXTENSIONS_PREVENT) ||
               ZX_EXISTS(ZX_PART_EXOTIC));
    if (!prevent_extensions(r, target)) {
      if (reflect) {
        return zx_boolean(0);
      }
      property_error(r, "cannot prevent extensions");
    }
    return reflect ? zx_boolean(1) : target;
  case ZX_BUILTIN_OBJECT_EXTENSIBLE:
  case METHOD_EXTENSIBLE:
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_OBJECT_EXTENSIBLE) ||
               ZX_EXISTS(ZX_PART_EXOTIC));
    return zx_boolean(extensible(r, target));
  case METHOD_PROTOTYPE:
    return object_prototype(r, target);
  case ZX_BUILTIN_OBJECT_SET_PROTOTYPE:
  case METHOD_SET_PROTOTYPE: {
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_OBJECT_SET_PROTOTYPE) ||
               ZX_USES_BUILTIN(ZX_BUILTIN_PARENT_SET) || ZX_EXISTS(ZX_PART_EXOTIC));
    if (!reflect && !proxy_object(target)) {
      if (target.type == ZX_NULL || target.type == ZX_VOID ||
          (arg.type != ZX_NULL && !proxy_object(arg))) {
        property_error(r, "invalid prototype or receiver");
      }
      return target;
    }
    int ok = set_parent(r, target, arg);
    if (reflect) {
      return zx_boolean(ok);
    }
    if (!ok) {
      property_error(r, "cannot change prototype");
    }
    return target;
  }
  case METHOD_GET: {
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_PROPERTY_GET) || ZX_EXISTS(ZX_PART_VIEW) ||
               ZX_EXISTS(ZX_PART_EXOTIC));
    ZxValue key = property_key(r, arg), receiver = n > 2 ? third : target;
    if (target.type == ZX_ARRAY) {
      return array_get_as(r, target, key, receiver);
    }
    if (target.type == ZX_FUNCTION) {
      return function_get_as(r, target, key, receiver);
    }
    if (numeric_record_property(target, key)) {
      return buffer_get_as(r, target, key, receiver);
    }
    if (as_view(target)) {
      ZxValue element;
      if (typed_element(r, target, key, &element)) {
        return element;
      }
      ZxValue fields = property_storage(r, target, 0);
      if (own_field(r, fields, key)) {
        return read_record_as(r, fields, key, receiver);
      }
    }
    if (zx_collection_kind(target)) {
      ZxValue fields = property_storage(r, target, 0);
      if (own_field(r, fields, key)) {
        return read_record_as(r, fields, key, receiver);
      }
      ZxValue proto = object_prototype(r, target);
      return proto.type == ZX_OBJECT ? read_record_as(r, proto, key, receiver)
                                     : zx_get(r, target, key);
    }
    if (target.type == ZX_OBJECT) {
      /* A data property's identity is independent of the supplied receiver. */
      if (own_field(r, target, key) &&
          !(property_state(r, target, key).flags & PROP_ACCESSOR)) {
        return raw_field(r, target, key);
      }
      return read_record_as(r, target, key, receiver);
    }
    return zx_get(r, target, key);
  }
  case METHOD_SET: {
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_PROPERTY_SET) || ZX_EXISTS(ZX_PART_EXOTIC));
    ZxValue key = property_key(r, arg);
    if (as_view(target)) {
      return zx_boolean(record_write(r, target, key, third, n > 3 ? args[3] : target));
    }
    if (target.type == ZX_OBJECT || target.type == ZX_FUNCTION ||
        buffer_or_data_view(target) || zx_collection_kind(target)) {
      return zx_boolean(record_write(r, target, key, third, n > 3 ? args[3] : target));
    }
    if (target.type == ZX_ARRAY) {
      return zx_boolean(n > 3 && !equal(target, args[3])
                            ? record_write(r, target, key, third, args[3])
                            : array_write(r, target, key, third));
    }
    zx_set(r, target, key, third);
    return zx_boolean(1);
  }
  case METHOD_HAS:
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_PROPERTY_HAS) || ZX_EXISTS(ZX_PART_EXOTIC));
    return zx_boolean(zx_has(r, target, arg));
  case METHOD_KEYS:
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_PROPERTY_KEYS) || ZX_EXISTS(ZX_PART_EXOTIC));
    return all_keys(r, target);
  case METHOD_DELETE:
  case ZX_BUILTIN_DELETE: {
    ZX_ONLY_IF(ZX_USES_BUILTIN(ZX_BUILTIN_DELETE) ||
               ZX_USES_BUILTIN(ZX_BUILTIN_PROPERTY_DELETE) ||
               ZX_EXISTS(ZX_PART_EXOTIC));
    ZxValue key = property_key(r, arg);
    NumericView *view = as_view(target);
    double numeric;
    if (view && typed_index(r, key, &numeric)) {
      int exists = isfinite(numeric) && numeric >= 0 && !signbit(numeric) &&
                   trunc(numeric) == numeric && numeric < view->length;
      if (exists && !reflect) {
        property_error(r, "cannot delete typed array element");
      }
      return zx_boolean(!exists);
    }
    if (target.type == ZX_ARRAY) {
      if (template_array(target) && get_descriptor(r, target, key).type != ZX_VOID) {
        if (!reflect) {
          property_error(r, "cannot delete a frozen template property");
        }
        return zx_boolean(0);
      }
      size_t index;
      if (array_key(key, &index)) {
        int ok = delete_array_index(r, target, index);
        if (!ok && !reflect) {
          property_error(r, "cannot delete non-configurable array property");
        }
        return zx_boolean(ok);
      }
      if (named(key, "length")) {
        if (!reflect) {
          property_error(r, "cannot delete array length");
        }
        return zx_boolean(0);
      }
      if (!target.heap->data) {
        return zx_boolean(1);
      }
      target = (ZxValue){ZX_OBJECT, .heap = target.heap->data};
    }
    if (target.type == ZX_FUNCTION || target.type == ZX_USERDATA) {
      target = property_storage(r, target, 0);
      if (target.type == ZX_VOID) {
        return zx_boolean(1);
      }
    }
    if (target.type != ZX_OBJECT) {
      property_error(r, "expected an ordinary object");
    }
    if (own_field(r, target, key) &&
        !(property_state(r, target, key).flags & PROP_CONFIG)) {
      if (!reflect) {
        property_error(r, "cannot delete non-configurable property");
      }
      return zx_boolean(0);
    }
    zx_object_delete(r, target, key);
    return zx_boolean(1);
  }
  case METHOD_CONSTRUCT: {
    ZxValue constructor = third;
    /* These argument checks precede GetPrototypeFromConstructor. */
    collection_input(r, target.heap->builtin, arg.heap->items, arg.heap->length);
    /* BoundFunction.[[Construct]] prepends the captured arguments, ignores
     * bound this and substitutes newTarget at every matching bound layer. */
    if (native_function_is(r, target, call_bound_function)) {
      ZxValue *saved = target.heap->items;
      size_t count = saved[2].heap->length;
      if (arg.heap->length > SIZE_MAX - count) {
        property_error(r, "too many bound arguments");
      }
      ZxValue list = arg;
      if (count) {
        list = heap(r, ZX_ARRAY, count + arg.heap->length);
        memcpy(list.heap->items, saved[2].heap->items, count * sizeof(ZxValue));
        if (arg.heap->length) {
          memcpy(list.heap->items + count, arg.heap->items,
                 arg.heap->length * sizeof(ZxValue));
        }
      }
      ZxValue params[] = {saved[0], list,
                          equal(constructor, target) ? saved[0] : constructor};
      ZxRoots bound = {r->roots, params, 3};
      r->roots = &bound;
      ZxValue result = object_operation(r, id, params, 3);
      r->roots = bound.parent;
      return result;
    }
    /* Buffers validate size and DataView validates the initial range before
     * reading newTarget.prototype. A getter may mutate the backing store. */
    if (native_function_is(r, target, construct_numeric)) {
      int kind = (int)target.heap->items[0].number;
      if (zx_buffer_or_data_view(kind)) {
        /* Snapshot arguments before a coercion can mutate the source array. */
        ZxValue values[3];
        size_t count = arg.heap->length < 3 ? arg.heap->length : 3;
        for (size_t i = 0; i < count; i++) {
          values[i] = array_item(arg.heap, i);
        }
        ZxRoots saved = {r->roots, values, count};
        r->roots = &saved;
        ZxValue result = construct_storage(r, kind, values, count, constructor);
        r->roots = saved.parent;
        return result;
      }
    }
    /* A function wrapped with 3 creates its own object from the new target. */
    if (native_function_is(r, target, call_wrapped_function) &&
        target.heap->items[1].type == ZX_NUMBER && target.heap->items[1].number == 3) {
      ZxValue result = invoke_with_context(r, target, zx_void(), arg.heap->items,
                                           arg.heap->length, constructor, 0);
      if (!proxy_object(result)) {
        property_error(r, "a constructor must return an object");
      }
      return result;
    }
    if (native_function_is(r, target, construct_numeric) && arg.heap->length &&
        !proxy_object(arg.heap->items[0])) {
      buffer_to_index(r, arg.heap->items[0]); /* Before the prototype is read. */
    }
    ZxValue receiver = zx_object(r, NULL, NULL, 0);
    ZxRoots roots = {r->roots, &receiver, 1};
    r->roots = &roots;
    /* Primitive wrapper constructors convert before reading newTarget.prototype. */
    int boxed = target.heap->builtin == ZX_BUILTIN_NUMBER ||
                target.heap->builtin == ZX_BUILTIN_STRING ||
                target.heap->builtin == ZX_BUILTIN_BOOLEAN;
    if (boxed) {
      /* Only String called as a function accepts a Symbol argument. */
      ZxValue primitive = target.heap->builtin == ZX_BUILTIN_STRING && arg.heap->length
                              ? zx_text(r, ordinary_primitive(r, arg.heap->items[0], 1))
                              : zx_call(r, target, arg.heap->items, arg.heap->length);
      ZX_MAKES_BUILTIN(ZX_BUILTIN_OBJECT);
      receiver = reflection_builtin(r, ZX_BUILTIN_OBJECT, &primitive, 1);
    }
    /* A host-backed Function and a standalone one use the same creation
     * rules. The original constructor is independent of property writes. */
    int function_ctor = native_function_is(r, target, standalone_function) ||
                        (r->function_constructor &&
                         native_function_is(r, target, r->function_constructor));
    ZxValue prototype = constructor_prototype(r, constructor);
    ZxValue realm =
        proxy_object(prototype) ? zx_void() : constructor_realm_target(r, constructor);
    if (native_function_is(r, realm, empty_function)) {
      const ZxValue *intrinsics = realm.heap->items[1].heap->items;
      if (function_ctor) {
        prototype = intrinsics[PARENT_FUNCTION];
      } else if (native_function_is(r, target, construct_numeric)) {
        prototype = intrinsics[PARENT_VIEWS + (int)target.heap->items[0].number];
      } else {
        int kind = constructor_kind(target.heap->builtin);
        if (kind) {
          prototype = intrinsics[kind];
        }
      }
    }
    if (proxy_object(prototype)) {
      link_parent(r, receiver, prototype);
    } else if (native_function_is(r, realm, empty_function)) {
      /* GetPrototypeFromConstructor uses the constructor's realm. */
      object_info(r, receiver)->prototype = realm.heap->items[0];
    }
    /* A derived Object constructor allocates from newTarget.prototype and
     * ignores its arguments. A direct Object(value) still performs boxing. */
    if (target.heap->builtin == ZX_BUILTIN_OBJECT && !equal(target, constructor)) {
      r->roots = roots.parent;
      return receiver;
    }
    if (boxed) {
      r->roots = roots.parent;
      return receiver;
    }
    int kind = target.heap->builtin;
    int hosted = kind == ZX_HEAP_NATIVE && r->host_constructor &&
                 r->host_constructor(r->natives[target.heap->function].function);
    /* What the host makes can depend on the class that is constructed. */
    ZxValue result, params[] = {target, arg, constructor};
    if (native_function_is(r, target, construct_numeric)) {
      result = new_numeric(r, target, arg.heap->items, arg.heap->length);
    } else if (!hosted || !r->host_method ||
               !r->host_method(r, ZX_OPERATION_CONSTRUCT, params, 3, &result)) {
      result = invoke_with_context(r, target, receiver, arg.heap->items,
                                   arg.heap->length, constructor, 0);
    }
    if (native_function_is(r, target, construct_numeric) && proxy_object(prototype)) {
      result.heap->items[1] = prototype;
    }
    int derived =
        !equal(target, constructor) &&
        (kind == ZX_BUILTIN_ARRAY ||
         (kind >= ZX_BUILTIN_MAP && kind <= ZX_BUILTIN_FINALIZATION_REGISTRY) ||
         ZX_ERROR_CONSTRUCTOR(kind) || function_ctor);
    if ((hosted || derived) && proxy_object(prototype) && proxy_object(result) &&
        !set_parent(r, result, prototype)) {
      property_error(r, "cannot initialize constructed prototype");
    }
    r->roots = roots.parent;
    return proxy_object(result) ? result : receiver;
  }
  case METHOD_APPLY:
    return invoke_with_receiver(r, target, arg, third.heap->items, third.heap->length);
  default:
    zx_error("invalid reflection operation");
  }
}

/* A delegating object presents the storage category its methods report. */
static int is_array_object(ZxRuntime *r, ZxValue target) {
  if (is_exotic(target)) {
    ZxValue type = exotic_operation(r, ZX_OPERATION_VALUE_TYPE, &target, 1);
    return type.type == ZX_NUMBER && type.number == ZX_ARRAY;
  }
  return target.type == ZX_ARRAY;
}

/* Standalone native programs have no Document. Their Function intrinsic
 * still owns a constructor. Literal bodies are compiled by the frontend. */
static ZxValue empty_function(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  (void)r;
  (void)fn;
  (void)args;
  (void)n;
  return zx_void();
}

static ZxValue standalone_function(ZxRuntime *r, ZxValue fn, const ZxValue *args,
                                   size_t n) {
  /* The texts are made first: an object can throw its own error here. */
  for (size_t i = 0; i < n; i++) {
    zx_text(r, args[i]);
  }
  if (n > 1 || (n && !named(args[0], ""))) {
    property_error(r, "Function source must be known at compile time");
  }
  ZxValue object_proto = fn.heap->items[1];
  ZxValue created = zx_native_closure(r, empty_function, fn.heap->items + 1, 2);
  ZxValue proto = zx_object(r, NULL, NULL, 0);
  object_info(r, proto)->prototype = object_proto;
  builtin_field(r, proto, "constructor", created, PROP_WRITE | PROP_CONFIG);
  ZxValue fields = function_fields(r, created, 1);
  object_info(r, fields)->prototype = fn.heap->items[2].heap->items[PARENT_FUNCTION];
  builtin_field(r, fields, "prototype", proto, PROP_WRITE);
  builtin_field(r, fields, "name", zx_utf8(r, "anonymous"), PROP_CONFIG);
  builtin_field(r, fields, "length", zx_number(0), PROP_CONFIG);
  return created;
}

#ifndef ZX_NO_ASYNC
#endif

/* Remembers where the parent holds the method, so that a call finds it there. */
static void method_place(ZxRuntime *r, ZxValue parent, ZxMethodEntry *entry) {
  entry->prototypes = r->prototypes.heap;
  entry->fields = parent.heap;
  entry->slot = object_key(r, parent.heap, entry->name, NULL);
  /* Every change of the parent counts from now on. */
  object_info(r, parent)->shared = 1;
  zx_parents_changed(r);
}

/* The parent that an image made for KIND can hold the methods of the runner. */
static void methods_adopt(ZxRuntime *r, int kind, ZxValue parent) {
  for (size_t i = 0; parent.type == ZX_OBJECT && i < r->method_capacity; i++) {
    ZxMethodEntry *entry = &r->methods[i];
    if (entry->name.type == ZX_STRING && method_owner(entry->core) == kind &&
        own_field(r, parent, entry->name)) {
      method_place(r, parent, entry);
    }
  }
}

/* The prototype of a kind of plain value or table carries the registered methods. */
static void method_field(ZxRuntime *r, ZxValue proto, ZxMethodEntry *entry) {
  if (!own_field(r, proto, entry->name)) {
    int kind = (int)(entry->core / CORE_KIND);
    ZxValue fn = sequence_member(r, kind, zx_void(), entry->name);
    PropertyState state = {.flags = PROP_CONFIG | PROP_WRITE};
    if (kind >= CORE_TABLE / CORE_KIND &&
        entry->core % CORE_KIND == CORE_TABLE_SIZE - CORE_TABLE) {
      ZxRoots roots = {r->roots, &fn, 1};
      r->roots = &roots;
      size_t length = entry->name.heap->length;
      uint16_t *text = allocate((length + 4) * sizeof *text);
      for (size_t i = 0; i < length + 4; i++) {
        text[i] = i < 4 ? (uint16_t)"get "[i] : entry->name.heap->text[i - 4];
      }
      ZxValue name = zx_string(r, text, length + 4);
      free(text);
      builtin_field(r, function_fields(r, fn, 1), "name", name, PROP_CONFIG);
      r->roots = roots.parent;
      state = (PropertyState){.flags = PROP_CONFIG | PROP_ACCESSOR, .get = fn};
      fn = zx_void();
    }
    put_field(r, proto, entry->name, fn);
    save_state(r, proto, entry->name, state);
    method_place(r, proto, entry);
  }
}

static void method_publish(ZxRuntime *r, ZxMethodEntry *entry) {
  int kind = method_owner(entry->core);
  ZxValue proto = known_prototype(r, kind);
  if (proto.type == ZX_ARRAY) {
    proto = array_fields(r, proto, 1);
  }
  if (proto.type == ZX_OBJECT) {
    method_field(r, proto, entry);
  }
}

static void kind_function(ZxRuntime *r, ZxValue out, const char *name, ZxValue fn) {
  ZxRoots roots = {r->roots, &fn, 1};
  r->roots = &roots;
  zx_array_push(r, out, zx_utf8(r, name));
  zx_array_push(r, out, zx_number(0));
  zx_array_push(r, out, fn);
  r->roots = roots.parent;
}

static ZxValue view_static(ZxRuntime *r, ZxNative method, ZxValue operation,
                           const char *name, int length) {
  ZxValue fn = zx_native_closure(r, method, &operation, 1);
  ZxValue fields = function_fields(r, fn, 1);
  builtin_field(r, fields, "name", zx_utf8(r, name), PROP_CONFIG);
  builtin_field(r, fields, "length", zx_number(length), PROP_CONFIG);
  return fn;
}

/* The kind of a numeric array, or nothing for any other value. */
static ZxValue view_kind(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  (void)r;
  (void)fn;
  const NumericView *view = n ? as_view(args[0]) : NULL;
  return view ? zx_number(view->kind) : zx_void();
}

/* What reads and makes buffers and numeric arrays. */
static void view_functions(ZxRuntime *r, int kind, ZxValue out) {
  if (kind == PARENT_VIEW) {
    initialize_typed_array_getters(r, out);
    kind_function(r, out, "kind", zx_native_closure(r, view_kind, NULL, 0));
    kind_function(r, out, "from",
                  view_static(r, typed_static, zx_number(ZX_TA_FROM), "from", 1));
    kind_function(r, out, "of",
                  view_static(r, typed_static, zx_number(ZX_TA_OF), "of", 0));
    return;
  }
  int view = kind - PARENT_VIEWS;
  kind_function(r, out, "construct",
                view_static(r, construct_numeric, zx_number(view), "construct", 0));
  if (zx_buffer_or_data_view(view)) {
    initialize_buffer_prototype(r, out, view);
  } else if (view == ZX_TA_U8) {
    kind_function(r, out, "fromBase64",
                  view_static(r, typed_byte_decoder, zx_boolean(0), "fromBase64", 1));
    kind_function(r, out, "fromHex",
                  view_static(r, typed_byte_decoder, zx_boolean(1), "fromHex", 1));
  }
}

/* The functions that only the runner has for a KIND: the two of its own iterators, the
 * test for a function's objects, the host's compiler of source text, and what buffers
 * and numeric arrays need. */
static void kind_functions(ZxRuntime *r, int kind, ZxValue out) {
  if (kind == PARENT_VIEW || (kind > PARENT_VIEWS && kind < PARENT_ERRORS)) {
    view_functions(r, kind, out);
  } else if (kind > PARENT_ITERATORS && kind <= PARENT_ITERATORS + ITER_SET) {
    kind_function(r, out, "next", iterator_function_of(r, kind, 0));
    kind_function(r, out, "open", iterator_function_of(r, kind, 1));
  } else if (kind == PARENT_FUNCTION) {
    kind_function(r, out, "inherits",
                  zx_native_closure(r, function_has_instance, NULL, 0));
    ZxValue document = r->builtins[ZX_BUILTIN_DOCUMENT];
    if (r->function_constructor && document.type == ZX_FUNCTION &&
        document.heap->builtin == ZX_HEAP_NATIVE) {
      kind_function(r, out, "compile",
                    zx_native_closure(r, r->function_constructor, &document, 1));
    } else {
      /* What it makes remembers the realm. */
      ZxValue captures[] = {zx_object(r, NULL, NULL, 0), *parent_slot(r, PARENT_RECORD),
                            r->prototypes};
      ZxValue empty = zx_native_closure(r, standalone_function, captures, 3);
      empty.heap->function_properties = empty.heap->items;
      kind_function(r, out, "compile", empty);
    }
  }
}
