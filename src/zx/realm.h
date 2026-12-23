/* Realms share the heap, symbol registry and well-known symbols of their
 * agent. Build fresh intrinsic caches without invoking user code, then pin
 * each constructor's prototype explicitly before restoring the parent. */
static ZxValue initialize_realm(ZxRuntime *r, ZxValue *snapshot) {
  ZxValue parent[ZX_BUILTIN_COUNT + 1];
  memcpy(parent, r->builtins, sizeof r->builtins);
  parent[ZX_BUILTIN_COUNT] = r->prototypes;
  ZxRoots roots = {r->roots, parent, ZX_BUILTIN_COUNT + 1};
  r->roots = &roots;
  memset(r->builtins, 0, sizeof r->builtins);
  r->prototypes = zx_void();
  zx_parents_changed(r);
  ZxValue global = zx_object(r, NULL, NULL, 0);
  ZxRoots child = {r->roots, &global, 1};
  r->roots = &child;
  const int method = PROP_WRITE | PROP_CONFIG;
  object_info(r, global)->prototype = intrinsic_prototype(r, PARENT_RECORD);
  builtin_field(r, global, "globalThis", global, method);
  for (size_t i = 0; i < sizeof constructors / sizeof *constructors; i++) {
    const char *label = parent_name(constructors[i].kind);
    ZxValue proto = intrinsic_prototype(r, constructors[i].kind);
    if (proto.type == ZX_NULL) {
      continue;
    }
    ZX_MAKES_ANY_BUILTIN();
    ZxValue ctor = (zx_builtin)(r, constructors[i].id);
    ZxValue fields = function_fields(r, ctor, 1);
    builtin_field(r, fields, "prototype", proto, 0);
    builtin_field(r, global, label, ctor, method);
  }
  /* The parents of these kinds make their constructors. */
  for (int i = -2; i < ZX_TA_COUNT; i++) {
    int kind = i > 0    ? PARENT_VIEWS + i
               : !i     ? PARENT_FUNCTION
               : i > -2 ? PARENT_BIG
                        : PARENT_SYMBOL;
    const char *label = parent_name(kind);
    if (!image_parent(r, kind)) {
      continue;
    }
    ZxValue proto = intrinsic_prototype(r, kind);
    builtin_field(r, global, label, read_field(r, proto, "constructor"), method);
  }
  ZxValue array = function_fields(r, zx_builtin(r, ZX_BUILTIN_ARRAY), 1);
  builtin_field(r, array, "of", zx_builtin(r, ZX_BUILTIN_ARRAY_OF), method);
  builtin_field(r, array, "from", zx_builtin(r, ZX_BUILTIN_ARRAY_FROM), method);
  builtin_field(r, global, "Math", named_prototype(r, zx_utf8(r, "Math")), method);
  builtin_field(r, global, "ShadowRealm",
                named_prototype(r, zx_utf8(r, "ShadowRealmConstructor")), method);
  if (snapshot) {
    memcpy(snapshot, r->builtins, sizeof r->builtins);
    snapshot[ZX_BUILTIN_COUNT] = r->prototypes;
  }
  r->prototypes = parent[ZX_BUILTIN_COUNT];
  zx_parents_changed(r);
  memcpy(r->builtins, parent, sizeof r->builtins);
  r->roots = roots.parent;
  return global;
}

static ZxValue create_realm(ZxRuntime *r) {
  return initialize_realm(r, NULL);
}
