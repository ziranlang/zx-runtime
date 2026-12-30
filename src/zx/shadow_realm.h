#include "typed.h"

/* The realm record is a private, traced vector. Each crossing saves the
 * caller's lazy intrinsic caches and restores them even if the callee threw.
 * Symbols and the symbol registry belong to the agent and are never swapped. */
enum {
  REALM_PROTOTYPES = ZX_BUILTIN_COUNT,
  REALM_ATOMICS,
  REALM_GLOBAL,
  REALM_SCRIPTS,
  REALM_MODULES,
  REALM_MAIN,    /* The realm that the program started in, or nothing for itself. */
  REALM_STATE,   /* The modules with own variables here: the number of each and what
                    its variables hold, or hold outside while this realm is active. */
  REALM_PARENTS, /* The same for where modules look up the members of awaitables. */
  REALM_SIZE
};

/* The realm of the code that runs now, which has a record from the first need on. */
static ZxValue realm_active(ZxRuntime *r) {
  if (r->active_realm.type == ZX_VOID) {
    r->active_realm = heap(r, ZX_ARRAY, REALM_SIZE);
  }
  return r->active_realm;
}

/* Exchanges what the active realm keeps of its modules with what they hold outside. */
static void realm_exchange(ZxRuntime *r) {
  ZxValue *items = r->active_realm.heap->items, state = items[REALM_STATE];
  for (size_t i = 0; state.type == ZX_ARRAY && i < state.heap->length; i += 2) {
    ZxModule *module = &r->program.modules[(uint32_t)state.heap->items[i].number];
    ZxValue *kept = state.heap->items[i + 1].heap->items;
    for (uint32_t k = 0; k < module->slots; k++) {
      ZxValue value = module->globals[k];
      module->globals[k] = kept[k];
      kept[k] = value;
    }
  }
#ifndef ZX_NO_ASYNC
  if (state.type == ZX_ARRAY) {
    zx_async_parents_exchange(r, &items[REALM_PARENTS]);
  }
#endif
}

static const ZxClass shadow_class = {"ShadowRealm", NULL, NULL, NULL};

static void switch_realm(ZxRuntime *r, ZxValue next) {
  realm_exchange(r);
  ZxValue *from = r->active_realm.heap->items, *to = next.heap->items;
  memcpy(from, r->builtins, sizeof r->builtins);
  from[REALM_PROTOTYPES] = r->prototypes;
  from[REALM_ATOMICS] = r->atomics;
  r->active_realm = next;
  memcpy(r->builtins, to, sizeof r->builtins);
  r->prototypes = to[REALM_PROTOTYPES];
  zx_parents_changed(r);
  r->atomics = to[REALM_ATOMICS];
  realm_exchange(r);
}

/* Goes to a realm that was active before. That is nothing while there is only one. */
void zx_realm_enter(ZxRuntime *r, ZxValue realm) {
  if (r->active_realm.type == ZX_VOID) {
    return;
  }
  ZxValue main = r->active_realm.heap->items[REALM_MAIN];
  if (realm.type == ZX_VOID) {
    realm = main.type == ZX_VOID ? r->active_realm : main;
  }
  if (realm.heap != r->active_realm.heap) {
    switch_realm(r, realm);
  }
}

static ZxValue shadow_construct(ZxRuntime *r, ZxValue receiver) {
  ZxValue active = realm_active(r), main = active.heap->items[REALM_MAIN];
  ZxValue state = heap(r, ZX_ARRAY, REALM_SIZE);
  ZxRoots root = {r->roots, &state, 1};
  r->roots = &root;
  state.heap->items[REALM_MAIN] = main.type == ZX_VOID ? active : main;
  state.heap->items[REALM_GLOBAL] = initialize_realm(r, state.heap->items);
  ZxValue instance = zx_userdata(r, &shadow_class, NULL, state);
  instance.heap->items[1] = object_prototype(r, receiver);
  r->roots = root.parent;
  return instance;
}

static ZxValue shadow_state(ZxRuntime *r, ZxValue instance) {
  if (instance.type != ZX_USERDATA || instance.heap->userdata_class != &shadow_class) {
    property_error(r, "incompatible ShadowRealm receiver");
  }
  return instance.heap->items[0];
}

/* The variables of MODULE as they are before it starts. */
static ZxValue realm_variables(ZxRuntime *r, const ZxModule *module) {
  ZxValue fresh = heap(r, ZX_ARRAY, module->slots);
  for (uint32_t i = 0; module->types && i < module->slots; i++) {
    if (module->types[i] != ZX01_DYN) {
      fresh.heap->items[i].type = module->types[i] == ZX01_I64 ? ZX_WORD : ZX_NUMBER;
    }
  }
  return fresh;
}

/* Gives a realm the scripts that it can evaluate. START holds functions: the first ones
 * start modules, which get variables of their own in this realm, and the last one gets
 * the realm's global object. */
static ZxValue shadow_link(ZxRuntime *r, ZxValue instance, ZxValue scripts,
                           ZxValue start) {
  ZxValue state = shadow_state(r, instance);
  if (scripts.type != ZX_FUNCTION || state.heap->items[REALM_SCRIPTS].type != ZX_VOID) {
    property_error(r, "invalid ShadowRealm script table");
  }
  state.heap->items[REALM_SCRIPTS] = scripts;
  if (start.type != ZX_ARRAY || !start.heap->length) {
    return instance;
  }
  ZxValue live[] = {instance, start, zx_array(r, NULL, 0), r->active_realm, zx_void()};
  ZxRoots roots = {r->roots, live, 5};
  r->roots = &roots;
  size_t last = start.heap->length - 1;
  for (size_t i = 0; i <= last; i++) {
    ZxValue fn = start.heap->items[i];
    if (fn.type != ZX_FUNCTION || fn.heap->builtin != ZX_HEAP_CLOSURE) {
      property_error(r, "invalid ShadowRealm start");
    }
    if (i < last) {
      uint32_t module = r->program.functions[fn.heap->function].module;
      zx_array_push(r, live[2], zx_number(module));
      live[4] = realm_variables(r, &r->program.modules[module]);
      zx_array_push(r, live[2], live[4]);
    }
  }
  state.heap->items[REALM_STATE] = live[2];
  switch_realm(r, state);
  int ok = 1;
  for (size_t i = 0; ok && i <= last; i++) {
    ok = zx_protected_call(r, start.heap->items[i], &state.heap->items[REALM_GLOBAL],
                           i == last, &live[4]);
  }
  switch_realm(r, live[3]);
  if (!ok) {
    zx_throw(r, live[4]);
  }
  r->roots = roots.parent;
  return instance;
}

static ZxValue shadow_wrap(ZxRuntime *r, ZxValue value, ZxValue home) {
  if (!proxy_object(value)) {
    return value;
  }
  if (value.type != ZX_FUNCTION) {
    property_error(r, "only primitives and functions can cross realms");
  }
  /* Wrapping is directional. Even a function returning to its original
   * realm gets a new wrapper, without the target's own properties. */
  ZxValue capture[] = {value, home};
  ZxValue fn = zx_native_closure(r, shadow_call, capture, 2);
  ZxValue name = read_field(r, value, "name"), length = read_field(r, value, "length");
  ZxValue fields = function_fields(r, fn, 1);
  builtin_field(r, fields, "name", name.type == ZX_STRING ? name : zx_utf8(r, ""),
                PROP_CONFIG);
  builtin_field(r, fields, "length",
                zx_number(length.type == ZX_NUMBER && length.number > 0
                              ? floor(length.number)
                              : 0),
                PROP_CONFIG);
  return fn;
}

static ZxValue shadow_apply(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  (void)fn;
  if (n < 2) {
    property_error(r, "missing realm call frame");
  }
  return invoke_with_receiver(r, args[0], args[1], args + 2, n - 2);
}

static ZxValue shadow_run(ZxRuntime *r, ZxValue destination, ZxValue target,
                          const ZxValue *args, size_t n) {
  ZxValue live[] = {r->active_realm, destination, target, zx_void()};
  ZxRoots roots = {r->roots, live, 4};
  r->roots = &roots;
  switch_realm(r, destination);
  int ok = zx_protected_call(r, target, args, n, &live[3]);
  switch_realm(r, live[0]);
  if (!ok) {
    property_error(r, "ShadowRealm execution failed");
  }
  ZxValue result = shadow_wrap(r, live[3], destination);
  r->roots = roots.parent;
  return result;
}

static ZxValue shadow_invoke(ZxRuntime *r, ZxValue fn, ZxValue receiver,
                             const ZxValue *args, size_t n) {
  if (n > SIZE_MAX - 2) {
    property_error(r, "too many wrapped arguments");
  }
  ZxValue frame = heap(r, ZX_ARRAY, n + 2);
  ZxRoots root = {r->roots, &frame, 1};
  r->roots = &root;
  frame.heap->items[0] = fn.heap->items[0];
  frame.heap->items[1] = shadow_wrap(r, receiver, r->active_realm);
  for (size_t i = 0; i < n; i++) {
    frame.heap->items[i + 2] = shadow_wrap(r, args[i], r->active_realm);
  }
  ZxValue result =
      shadow_run(r, fn.heap->items[1], zx_native_closure(r, shadow_apply, NULL, 0),
                 frame.heap->items, n + 2);
  r->roots = root.parent;
  return result;
}

static ZxValue shadow_call(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  return shadow_invoke(r, fn, zx_void(), args, n);
}

static ZxValue shadow_dispatch(ZxRuntime *r, ZxValue fn, ZxValue receiver,
                               const ZxValue *args, size_t n) {
  ZxValue state = shadow_state(r, receiver);
  if (zx_truth(fn.heap->items[0])) {
#ifndef ZX_NO_ASYNC
    ZxValue message = zx_utf8(r, "module is not linked in this ShadowRealm");
    return zx_promise_reject(r, zx_promise_new(r),
                             error_new(r, ZX_BUILTIN_TYPE_ERROR, &message, 1));
#else
    property_error(r, "asynchronous modules require a promise host");
#endif
  }
  if (!n || args[0].type != ZX_STRING) {
    property_error(r, "ShadowRealm.evaluate requires a string");
  }
  ZxValue script = state.heap->items[REALM_SCRIPTS];
  if (script.type != ZX_FUNCTION) {
    ZxValue message = zx_utf8(r, "Script source was not known at compile time");
    zx_throw(r, error_new(r, ZX_BUILTIN_EVAL_ERROR, &message, 1));
  }
  ZxValue input[] = {args[0], state.heap->items[REALM_GLOBAL]};
  return shadow_run(r, state, script, input, 2);
}

static ZxValue shadow_method(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  return shadow_dispatch(r, fn, zx_void(), args, n);
}

static ZxValue shadow_constructor(ZxRuntime *r, ZxValue fn, const ZxValue *args,
                                  size_t n) {
  (void)fn;
  (void)args;
  (void)n;
  property_error(r, "ShadowRealm requires new");
  return zx_void();
}

static ZxValue shadow_intrinsic(ZxRuntime *r) {
  const int method = PROP_WRITE | PROP_CONFIG;
  ZxValue ctor = zx_native_closure(r, shadow_constructor, NULL, 0);
  put_field(r, *r->prototypes.heap->items, zx_utf8(r, "ShadowRealmConstructor"), ctor);
  ZxValue fields = function_fields(r, ctor, 1);
  ZxValue proto = zx_object(r, NULL, NULL, 0);
  builtin_field(r, fields, "prototype", proto, 0);
  builtin_field(r, fields, "name", zx_utf8(r, "ShadowRealm"), PROP_CONFIG);
  builtin_field(r, fields, "length", zx_number(0), PROP_CONFIG);
  builtin_field(r, proto, "constructor", ctor, method);
  ZxValue tag = well_known_key(r, "toStringTag");
  put_field(r, proto, tag, zx_utf8(r, "ShadowRealm"));
  save_state(r, proto, tag, (PropertyState){.flags = PROP_CONFIG});
  for (int i = 0; i < 2; i++) {
    ZxValue kind = zx_boolean(i);
    const char *name = i ? "importValue" : "evaluate";
    ZxValue fn = zx_native_closure(r, shadow_method, &kind, 1);
    ZxValue properties = function_fields(r, fn, 1);
    builtin_field(r, properties, "name", zx_utf8(r, name), PROP_CONFIG);
    builtin_field(r, properties, "length", zx_number(i + 1), PROP_CONFIG);
    builtin_field(r, proto, name, fn, method);
  }
  return ctor;
}
