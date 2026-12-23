/* The parents that an image names for whole kinds of values: ZX01's Parents table.
 * The initializer of a kind runs once per realm, when a key it names is searched or
 * the parent itself is asked for. */
enum { PARENT_CLASSES = 128 };

static ZxImageParent *image_parent(ZxRuntime *r, int kind) {
  const ZxProgram *p = &r->program;
  return kind > 0 && (uint32_t)kind < p->parent_limit && p->parent_index[kind]
             ? &p->parents[p->parent_index[kind] - 1]
             : NULL;
}

/* Kinds shared by all programs have their number as their place; classes follow. */
static ZxValue *parent_slot(ZxRuntime *r, int kind) {
  if (r->prototypes.type == ZX_VOID) {
    r->prototypes = heap(r, ZX_ARRAY, PARENT_COUNT + r->program.parent_count);
  }
  ZxValue *slots = r->prototypes.heap->items;
  return kind < PARENT_COUNT ? slots + kind
                             : slots + PARENT_COUNT + r->program.parent_index[kind] - 1;
}

static int parent_names(ZxRuntime *r, const ZxImageParent *parent, ZxValue key) {
  if (key.type != ZX_STRING ||
      !(parent->filter >> (zx_property_hash(key.heap) & 63) & 1)) {
    return 0;
  }
  for (uint32_t i = 0; i < parent->name_count; i++) {
    if (same_string(r->program.strings[parent->names[i]].heap, key.heap)) {
      return 1;
    }
  }
  return 0;
}

static void parent_check(ZxRuntime *r, const ZxImageParent *parent, ZxValue made) {
  ZxValue fields = made.type == ZX_ARRAY      ? array_fields(r, made, 0)
                   : made.type == ZX_FUNCTION ? function_fields(r, made, 0)
                                              : made;
  for (size_t i = 0; fields.type == ZX_OBJECT && i < fields.heap->length; i++) {
    ZxValue key = fields.heap->keys[i];
    if (key.type == ZX_STRING && !parent_names(r, parent, key)) {
      zx_error("a parent has a key that its image does not name");
    }
  }
}

static void parent_link(ZxRuntime *r, ZxValue object, ZxValue parent) {
  if (object.type == ZX_USERDATA) {
    object.heap->items[1] = parent;
    return;
  }
  ZxValue fields = object.type == ZX_ARRAY      ? array_fields(r, object, 1)
                   : object.type == ZX_FUNCTION ? function_fields(r, object, 1)
                                                : object;
  ObjectIndex *info = object_info(r, fields);
  info->prototype = parent;
  info->shared = 1;
}

/* The parent of a kind that the image names, made when this is the first need. */
static ZxValue parent_make(ZxRuntime *r, int kind) {
  ZxImageParent *parent = image_parent(r, kind);
  ZxValue known = *parent_slot(r, kind);
  if (known.type != ZX_VOID) {
    return known;
  }
  if (parent->making) {
    property_error(r, "a parent is needed while it is made");
  }
  ZxValue live[] = {zx_void(), zx_void(), zx_void()};
  ZxRoots roots = {r->roots, live, 3};
  r->roots = &roots;
  /* Until images name the parents of records too, a class without a base extends
     the runner's own. */
  live[0] = parent->base                     ? parent_make(r, (int)parent->base)
            : image_parent(r, PARENT_RECORD) ? zx_null()
                                             : intrinsic_prototype(r, PARENT_RECORD);
  live[1] = zx_closure(r, parent->initializer, NULL, 0);
  ZxValue argument = zx_number(kind);
  parent->making = 1;
  int done = zx_protected_call(r, live[1], &argument, 1, &live[2]);
  parent->making = 0;
  if (!done) {
    r->roots = roots.parent;
    zx_throw(r, live[2]);
  }
  if (!proxy_object(live[2]) || is_exotic(live[2])) {
    zx_error("a parent must be an ordinary object");
  }
  parent_check(r, parent, live[2]);
  parent_link(r, live[2], live[0]);
  r->roots = roots.parent;
  return *parent_slot(r, kind) = live[2];
}

/* Where a search for KEY goes on after a value of KIND: a parent that already exists or
 * that names the key, passing over any other. Nothing when none is left. */
static ZxValue parent_search(ZxRuntime *r, int kind, ZxValue key) {
  for (const ZxImageParent *parent; (parent = image_parent(r, kind));) {
    ZxValue known = *parent_slot(r, kind);
    if (known.type != ZX_VOID) {
      return known;
    }
    if (zx_is_symbol(key) || parent_names(r, parent, key)) {
      return parent_make(r, kind);
    }
    kind = (int)parent->base;
  }
  return image_parent(r, PARENT_RECORD) ? zx_void() : known_prototype(r, PARENT_RECORD);
}

/* The class of an instance is in the record's head. */
static int instance_kind(ZxValue record) {
  return record.heap->builtin >= PARENT_CLASSES ? record.heap->builtin : 0;
}

static ZxValue instance_new(ZxRuntime *r, const ZxValue *args, size_t n) {
  int kind = n >= 2 && n <= 3 && args[0].type == ZX_NUMBER &&
                     args[0].number >= PARENT_CLASSES && args[0].number <= INT16_MAX
                 ? (int)args[0].number
                 : 0;
  if (!image_parent(r, kind) || args[1].type != ZX_OBJECT || args[1].heap->builtin ||
      args[1].heap->data) {
    zx_error("invalid instance of a class");
  }
  if (n == 3) {
    /* Room for the fields that its constructor adds. */
    if (args[2].type != ZX_NUMBER ||
        !(args[2].number >= 0 && args[2].number <= 65535) ||
        args[2].number != trunc(args[2].number)) {
      zx_error("an instance has room for 0 to 65535 fields");
    }
    zx_reserve_values(r, args[1].heap, (size_t)args[2].number);
  }
  args[1].heap->builtin = (int16_t)kind;
  return args[1];
}
