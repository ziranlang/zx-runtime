/* The parents that an image names for whole kinds of values: ZX01's Parents table.
 * The initializer of a kind runs once per realm, when a key it names is searched or
 * the parent itself is asked for. */
enum {
  PARENT_CLASSES = 128,
  CHOSEN_KINDS = 0x6000, /* See link_parent. */
  CHOSEN_LIMIT = ZX_NUMBER_KINDS - CHOSEN_KINDS,
  PARENT_TYPE_ERROR = PARENT_ERRORS + ZX_BUILTIN_TYPE_ERROR - ZX_BUILTIN_ERROR
};

/* Kept out of its callers, which programs without named parents run often. */
#define ZX_RARE __attribute__((noinline))

static ZxImageParent *image_parent(ZxRuntime *r, int kind) {
  const ZxProgram *p = &r->program;
  return kind > 0 && (uint32_t)kind < p->parent_limit && p->parent_index[kind]
             ? &p->parents[p->parent_index[kind] - 1]
             : NULL;
}

/* Kinds shared by all programs have their number as their place; classes follow. */
static ZxValue *parent_slot(ZxRuntime *r, int kind) {
  if (kind >= CHOSEN_KINDS) {
    return r->chosen_parents.heap->items + (kind - CHOSEN_KINDS) % CHOSEN_LIMIT;
  }
  if (r->prototypes.type == ZX_VOID) {
    r->prototypes = heap(r, ZX_ARRAY, PARENT_COUNT + r->program.parent_count);
  }
  if (kind < PARENT_COUNT) {
    return r->prototypes.heap->items + kind;
  }
  /* A host can add an image with classes of its own to a program that runs. */
  ZxHeap *slots = r->prototypes.heap;
  size_t place = PARENT_COUNT + (size_t)r->program.parent_index[kind] - 1;
  if (place >= slots->length) {
    zx_reserve_values(r, slots, place + 1);
    memset(slots->items + slots->length, 0,
           (place + 1 - slots->length) * sizeof *slots->items);
    slots->length = place + 1;
  }
  return slots->items + place;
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

/* A method that the image registered for a kind needs no place among the names. */
static int parent_expects(ZxRuntime *r, const ZxImageParent *parent, ZxValue key) {
  if (parent_names(r, parent, key)) {
    return 1;
  }
  for (int i = 0; i < CORE_KINDS; i++) {
    const ZxMethodEntry *entry = method_find(r, i, key);
    if (entry && method_owner(entry->core) == (int)parent->kind) {
      return 1;
    }
  }
  return 0;
}

static ZxValue parent_fields(ZxRuntime *r, ZxValue parent, int create) {
  return parent.type == ZX_ARRAY      ? array_fields(r, parent, create)
         : parent.type == ZX_FUNCTION ? function_fields(r, parent, create)
                                      : parent;
}

static void parent_check(ZxRuntime *r, const ZxImageParent *parent, ZxValue made) {
  ZxValue fields = parent_fields(r, made, 0);
  for (size_t i = 0; fields.type == ZX_OBJECT && i < fields.heap->length; i++) {
    ZxValue key = fields.heap->keys[i];
    if (key.type == ZX_STRING && !parent_expects(r, parent, key)) {
      zx_error("a parent has a key that its image does not name");
    }
  }
}

static void methods_adopt(ZxRuntime *, int, ZxValue);

static void parent_link(ZxRuntime *r, ZxValue object, ZxValue parent) {
  if (object.type == ZX_USERDATA) {
    object.heap->items[1] = parent;
    return;
  }
  ZxValue fields = parent_fields(r, object, 1);
  ObjectIndex *info = object_info(r, fields);
  info->prototype = parent;
  info->shared = 1;
}

/* A parent can say which numbers some fields of its objects hold: its own record
 * "[[Numbers]]" gives one of these for the name of a field. A store then converts the
 * value as an assignment to such a variable does in C and Java. */
enum { HOLDS_F32, HOLDS_I32, HOLDS_I16, HOLDS_I8, HOLDS_BOOLEAN };

static int kind_of(ZxRuntime *, ZxValue);
static ZxValue parent_record(ZxRuntime *, ZxValue);
static ZxValue parent_search(ZxRuntime *, int, ZxValue);

/* The record that says it for the objects of PARENT, or NULL. */
static ZxHeap *parent_numbers(ZxRuntime *r, ZxValue parent) {
  while (parent.type == ZX_OBJECT && !is_exotic(parent)) {
    const ZxHeap *fields = parent.heap;
    for (size_t i = 0; i < fields->length; i++) {
      if (named(fields->keys[i], "[[Numbers]]")) {
        return fields->items[i].type == ZX_OBJECT ? fields->items[i].heap : NULL;
      }
    }
    /* Search a lazy image parent only if it can supply this field. Inspecting
     * class metadata must not run unrelated initializers. */
    ZxValue next = own_parent(r, parent);
    if (next.type == ZX_VOID) {
      int kind = kind_of(r, parent);
      if (!image_parent(r, kind)) {
        break;
      }
      next = parent_search(r, kind, zx_utf8(r, "[[Numbers]]"));
    }
    parent = next;
  }
  return NULL;
}

/* What the field KEY of OBJECT, which has one of ZX_NUMBER_KINDS, holds after a store
 * of VALUE. */
static ZxValue held_value(ZxRuntime *r, ZxValue object, ZxValue key, ZxValue value) {
  const ObjectIndex *info = parent_slot(r, object.heap->builtin)->heap->data;
  size_t at = object_key(r, info->numbers, key, NULL);
  if (at >= info->numbers->length) {
    return value;
  }
  int holds = (int)info->numbers->items[at].number;
  if (holds == HOLDS_BOOLEAN) {
    return zx_boolean(zx_truth(value));
  }
  double number = value.type == ZX_NUMBER    ? value.number
                  : value.type == ZX_BOOLEAN ? zx_truth(value)
                                             : 0;
  return zx_number(holds == HOLDS_F32   ? (float)number
                   : holds == HOLDS_I32 ? (int32_t)zx_to_uint32(number)
                   : holds == HOLDS_I16 ? (int16_t)zx_to_uint32(number)
                                        : (int8_t)zx_to_uint32(number));
}

/* The kind of PARENT, a parent that the program chose itself for more than one object,
 * or 0 for the first and for a parent without one. It is kept as long as the program
 * runs, so the kinds are limited. */
static int chosen_kind(ZxRuntime *r, ZxValue parent) {
  if (parent.type != ZX_OBJECT || is_exotic(parent)) {
    return 0;
  }
  ObjectIndex *info = object_info(r, parent);
  if (info->kind) {
    return info->kind;
  }
  ZxHeap *numbers = parent_numbers(r, parent);
  if (!info->children && !numbers) {
    info->children = 1;
    return 0;
  }
  if (r->chosen_parents.type == ZX_VOID) {
    r->chosen_parents = heap(r, ZX_ARRAY, 0);
    parent_slot(r, PARENT_RECORD);
  }
  ZxHeap *known = r->chosen_parents.heap;
  if (known->length >= CHOSEN_LIMIT || r->program.parent_limit > CHOSEN_KINDS) {
    if (numbers) {
      zx_error("too many classes with numeric fields");
    }
    return 0;
  }
  zx_reserve_values(r, known, known->length + 1);
  known->items[known->length] = parent;
  info->numbers = numbers;
  info->kind =
      (short)((numbers ? ZX_NUMBER_KINDS : CHOSEN_KINDS) + (int)known->length++);
  /* Mark exactly the stored links that shared_method can cache. */
  for (ZxValue v = parent; v.type == ZX_OBJECT && !is_exotic(v);
       v = parent_record(r, v)) {
    object_info(r, v)->shared = 1;
  }
  return info->kind;
}

/* Gives OBJECT, which has no parent that the image names, the PARENT. The objects after
 * the first get the number of the parent in their head instead of a table, as instances
 * of a class that the image names have. */
static void link_parent(ZxRuntime *r, ZxValue object, ZxValue parent) {
  ZxHeap *heap = object.heap;
  int own = !heap->builtin || heap->builtin >= CHOSEN_KINDS;
  int kind = own ? chosen_kind(r, parent) : 0;
  if (kind && (!heap->data || kind >= ZX_NUMBER_KINDS)) {
    heap->builtin = (int16_t)kind;
  }
  if (heap->data || !kind) {
    object_info(r, object)->prototype = parent;
  }
}

/* Any search can lead here, and its caller keeps no root for the name or the value. So
 * nothing is collected until the parent is made. */
static int parent_run(ZxRuntime *r, ZxValue maker, ZxValue kind, ZxValue *made) {
  int paused = r->collection_paused;
  size_t count = r->next_collection, bytes = r->next_collection_bytes;
  r->collection_paused = 1;
  r->next_collection = SIZE_MAX;
  r->next_collection_bytes = 0;
  int done = zx_reserved_call(r, maker, &kind, 1, made);
  r->collection_paused = paused;
  r->next_collection = count;
  r->next_collection_bytes = bytes;
  return done;
}

/* The parent of a kind that the image names, made when this is the first need. */
static ZX_RARE ZxValue parent_make(ZxRuntime *r, int kind) {
  ZxImageParent *parent = image_parent(r, kind);
  ZxValue known = *parent_slot(r, kind);
  if (known.type != ZX_VOID) {
    return known;
  }
  if (parent->making) {
    /* The error itself has parents, which can be among those that are made now. */
    for (ZxImageParent *error = image_parent(r, PARENT_TYPE_ERROR); error;
         error = image_parent(r, (int)error->base)) {
      if (error->making) {
        zx_error("a parent is needed while it is made");
      }
    }
    property_error(r, "a parent is needed while it is made");
  }
  ZxValue live[] = {zx_void(), zx_void(), zx_void()};
  ZxRoots roots = {r->roots, live, 3};
  r->roots = &roots;
  live[0] = parent->base ? parent_make(r, (int)parent->base) : zx_null();
  live[1] = zx_closure(r, parent->initializer, NULL, 0);
  parent->making = 1;
  int done = parent_run(r, live[1], zx_number(kind), &live[2]);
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
  *parent_slot(r, kind) = live[2];
  zx_parents_changed(r);
  methods_adopt(r, kind, parent_fields(r, live[2], 0));
  r->roots = roots.parent;
  return live[2];
}

/* Where a search for KEY goes on after a value of KIND: a parent that already exists or
 * that names the key, passing over any other. Null when none is left. */
static ZX_RARE ZxValue parent_search(ZxRuntime *r, int kind, ZxValue key) {
  if (key.type == ZX_NUMBER) {
    key = zx_text(r, key);
  }
  for (const ZxImageParent *parent; (parent = image_parent(r, kind));) {
    ZxValue known = *parent_slot(r, kind);
    if (known.type != ZX_VOID) {
      return known;
    }
    if (zx_is_symbol(key) || parent_expects(r, parent, key)) {
      return parent_make(r, kind);
    }
    kind = (int)parent->base;
  }
  return zx_null();
}

/* Whether OBJECT is a parent of the image without a base, which never gets one. */
static int parent_is_root(ZxRuntime *r, ZxValue object) {
  for (uint32_t i = 0; i < r->program.parent_count; i++) {
    const ZxImageParent *parent = &r->program.parents[i];
    if (!parent->base && equal(object, *parent_slot(r, (int)parent->kind))) {
      return 1;
    }
  }
  return 0;
}

/* The class of an error whose kind has no parent in the image that could name it. */
static const char *bare_error(ZxRuntime *r, ZxValue error) {
  int kind = error_kind(error) ? error_kind(error) - ZX_BUILTIN_ERROR : -1;
  return kind < 0 || image_parent(r, PARENT_ERRORS + kind) ? NULL : error_names[kind];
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
