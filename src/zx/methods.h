/* Named methods of plain values. The image registers each name it uses with a
 * core operation over plain operands, and with a function of the source
 * language for every operand the core does not cover. The engine itself knows
 * no method name. A core number holds the receiver's kind in its upper part. */
enum { CORE_KIND = 64 };

enum {
  CORE_NUMBER = 0 * CORE_KIND,
  CORE_NUMBER_SELF,
  CORE_NUMBER_RADIX,
  CORE_NUMBER_FIXED,
  CORE_NUMBER_EXPONENT,
  CORE_NUMBER_PRECISION,
  CORE_KINDS = 1
};

struct ZxMethodEntry {
  ZxValue name, other;
  unsigned core, length;
};

ZxValue zx_radix_string(ZxRuntime *, double, double);
ZxValue zx_number_string(ZxRuntime *, double, double, int, int);
static void method_publish(ZxRuntime *, int kind, const ZxMethodEntry *);
static ZxValue sequence_member(ZxRuntime *, int, ZxValue, ZxValue);

static int method_kind(ZxValue v) {
  return v.type == ZX_NUMBER ? CORE_NUMBER / CORE_KIND : -1;
}

/* Images register a few names, so a short probe from the hash finds one. */
static ZxMethodEntry *method_slot(const ZxRuntime *r, int kind, ZxValue name) {
  if (!r->method_capacity || name.type != ZX_STRING) {
    return NULL;
  }
  size_t mask = r->method_capacity - 1;
  size_t at = (zx_property_hash(name.heap) + (size_t)kind * 31) & mask;
  while (r->methods[at].name.type == ZX_STRING &&
         ((int)(r->methods[at].core / CORE_KIND) != kind ||
          (r->methods[at].name.heap != name.heap &&
           !same_string(r->methods[at].name.heap, name.heap)))) {
    at = (at + 1) & mask;
  }
  return &r->methods[at];
}

static const ZxMethodEntry *method_find(const ZxRuntime *r, int kind, ZxValue name) {
  const ZxMethodEntry *entry = kind < 0 ? NULL : method_slot(r, kind, name);
  return entry && entry->name.type == ZX_STRING ? entry : NULL;
}

static ZxMethodEntry *method_add(ZxRuntime *r, int kind, ZxValue name) {
  if ((r->method_count + 1) * 2 > r->method_capacity) {
    ZxMethodEntry *old = r->methods;
    size_t count = r->method_capacity;
    r->method_capacity = count ? count * 2 : 16;
    r->methods = allocate(r->method_capacity * sizeof *old);
    for (size_t i = 0; i < count; i++) {
      if (old[i].name.type == ZX_STRING) {
        *method_slot(r, (int)(old[i].core / CORE_KIND), old[i].name) = old[i];
      }
    }
    free(old);
  }
  ZxMethodEntry *entry = method_slot(r, kind, name);
  if (entry->name.type != ZX_STRING) {
    r->method_count++;
    entry->name = name;
  }
  return entry;
}

/* METHOD_DEFINE core, name, length, other, repeated. A later call can supply the
 * language's function for a name that has only its core operation. */
static ZxValue method_define(ZxRuntime *r, const ZxValue *args, size_t n) {
  for (size_t i = 0; i + 4 <= n; i += 4) {
    double core = args[i].type == ZX_NUMBER ? args[i].number : -1;
    double length = args[i + 2].type == ZX_NUMBER ? args[i + 2].number : -1;
    if (!(core >= 0 && core < CORE_KINDS * CORE_KIND) || core != trunc(core) ||
        args[i + 1].type != ZX_STRING || !(length >= 0 && length < 256)) {
      zx_error("METHOD_DEFINE takes a core number, a name, a length and a function");
    }
    int kind = (int)core / CORE_KIND;
    ZxMethodEntry *entry = method_add(r, kind, args[i + 1]);
    entry->core = (unsigned)core;
    entry->length = (unsigned)length;
    if (args[i + 3].type == ZX_FUNCTION) {
      entry->other = args[i + 3];
    }
    method_publish(r, kind, entry);
  }
  return zx_void();
}

static void methods_mark(const ZxRuntime *r, void (*mark)(ZxValue)) {
  for (size_t i = 0; i < r->method_capacity; i++) {
    if (r->methods[i].name.type == ZX_STRING) {
      mark(r->methods[i].name);
      mark(r->methods[i].other);
    }
  }
}

/* The text of a number: shortest or in a radix, or with a given number of
 * digits. A missing operand selects the shortest text or no fraction. */
static int number_core(ZxRuntime *r, unsigned core, double number, const ZxValue *args,
                       size_t n, ZxValue *out) {
  if (core == CORE_NUMBER_SELF) {
    *out = zx_number(number);
    return 1;
  }
  int omitted = !n || args[0].type == ZX_VOID;
  if (!omitted && args[0].type != ZX_NUMBER) {
    return 0;
  }
  double digits = omitted ? 0 : args[0].number;
  switch (core) {
  case CORE_NUMBER_RADIX:
    *out = zx_radix_string(r, number, omitted ? 10 : digits);
    return 1;
  case CORE_NUMBER_FIXED:
    *out = zx_number_string(r, number, digits, 1, 0);
    return 1;
  case CORE_NUMBER_EXPONENT:
    *out = zx_number_string(r, number, digits, 0, omitted ? -1 : 1);
    return 1;
  case CORE_NUMBER_PRECISION:
    *out = omitted ? zx_text(r, zx_number(number))
                   : zx_number_string(r, number, digits, 0, 0);
    return 1;
  default:
    return 0;
  }
}

static ZxValue method_apply(ZxRuntime *r, const ZxMethodEntry *entry, ZxValue receiver,
                            const ZxValue *args, size_t n) {
  ZxValue out = zx_void();
  if (method_kind(receiver) == (int)(entry->core / CORE_KIND) &&
      number_core(r, entry->core, receiver.number, args, n, &out)) {
    return out;
  }
  if (entry->other.type != ZX_FUNCTION) {
    char *name = zx_to_utf8(r, entry->name);
    char message[160];
    snprintf(message, sizeof message, "'%.60s' does not accept these operands here",
             name);
    free(name);
    property_error(r, message);
  }
  /* The method itself is an operand too: its name can lead to a replacement. */
  ZxValue operands[] = {receiver, zx_void(), zx_void()};
  ZxRoots roots = {r->roots, operands, 3};
  r->roots = &roots;
  operands[1] = zx_array(r, args, n);
  operands[2] = sequence_member(r, receiver.type, zx_void(), entry->name);
  out = zx_call(r, entry->other, operands, 3);
  r->roots = roots.parent;
  return out;
}
