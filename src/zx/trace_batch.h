#ifndef ZIRAN_ZX_TRACE_BATCH_H
#define ZIRAN_ZX_TRACE_BATCH_H
#include "scalar_trace.h"
#include "guarded.h"
#ifdef ZIRAN_POSIX_RUNNER
#include "execution_profile.h"
#endif
#include "trace_llvm.h"
#include <limits.h>
#include <stdlib.h>

/* A scan proves the same path through a run of numeric table elements.
   Only the position and the element may vary. References are one-based
   frame registers or earlier reads, never retained heap addresses. */
enum {
  ZX_SCAN_FIXED,
  ZX_SCAN_POSITION,
  ZX_SCAN_NEXT,
  ZX_SCAN_ELEMENT,
  ZX_SCAN_INTRINSIC
};

typedef struct {
  ZxValue v;
  unsigned kind, ref;
} ZxScanValue;

typedef struct {
  unsigned op, matches, reverse;
  double key;
} ZxScanGuard;

enum {
  ZX_SCAN_ROOT = ZX_TRACE_REGS + 1,
  ZX_SCAN_FIRST = ZX_SCAN_ROOT + 1,
  ZX_SCAN_MAXREADS = 96,
  ZX_SCAN_DEPTH = 6,
  ZX_SCAN_TERMS = 6,
  ZX_SCAN_WRITES = 8,
  ZX_SCAN_MIN = 16,
  ZX_SCAN_WORK = 1500
};

enum {
  ZX_SCAN_INPUT,
  ZX_SCAN_FIELD,
  ZX_SCAN_CAPTURE,
  ZX_SCAN_GLOBAL,
  ZX_SCAN_LITERAL,
  ZX_SCAN_WRITE,
  ZX_SCAN_SAME,
  ZX_SCAN_FRAME
};

typedef struct {
  unsigned char op, type;
  unsigned short a;
  unsigned b;
  uint64_t bits;
} ZxScanRead;

typedef struct {
  unsigned id, top, tail, limit, nreads, data, count, depth;
  ZxScanGuard guards[ZX_SCAN_TERMS];
  ZxScanRead reads[ZX_SCAN_MAXREADS];
} ZxScanPlan;

typedef struct {
  ZxScanPlan first, second;
} ZxScanSite;

/* Save only the instruction plan. Every entry still validates this frame's
   registers, callable identities, fields, iterators and captured cells. */
typedef struct ZxTraceSite {
  uint32_t function, top, tail, fork;
  unsigned is_scan;

  union {
    struct {
      ZxScalarTrace primary, other;
    };

    ZxScanSite scan;
  };
} ZxTraceSite;

static inline ZxHeap *zx_trace_container(const ZxFrame *frame, ZxValue **extra,
                                         unsigned id) {
  return id < frame->nregisters ? frame->registers[id].heap
                                : extra[id - frame->nregisters]->heap;
}

#ifdef ZX_TRACE_LLVM
/* Resolve addresses only. Each iteration reads the latest value, even
   after an aliased write. No call, insertion or collection can relocate
   these slots. Never prefetch keys from an array the trace can modify. */
static unsigned zx_loop_slots(const ZxLoopCode *code, ZxHeap *target,
                              const ZxHeap *source, size_t cursor, ZxValue **slots) {
  int map = target->type == ZX_USERDATA;
  if (map ? target->items[2].type != ZX_VOID : code->map_only || target == source) {
    return 0;
  }
  ZxTraceMapSlot seen[ZX_TRACE_MAP_SLOTS] = {0};
  size_t available = source->length - cursor;
  unsigned count = 0;
  while (count < code->lookahead && count < available) {
    ZxValue key = source->items[cursor + count];
    if (key.type != ZX_NUMBER && !(map && key.type == ZX_STRING)) {
      break;
    }
    ZxValue *value = map ? zx_trace_map_slot(target, key, seen)
                         : zx_guard_element(target, key.number);
    if (!value || value->type != ZX_NUMBER) {
      break;
    }
    slots[count++] = value;
  }
  return count;
}
#endif

/* A map read followed by arithmetic and a write through the same iterator
   key needs a single address lookup. A missing key, a nonnumeric slot or
   a failed arithmetic guard ends the prefix before that write. The caller
   restores the final successful write for ordinary last-iteration replay. */
static inline int zx_trace_update_map(const ZxScalarTrace *t, ZxHeap *map,
                                      const ZxHeap *source, size_t cursor,
                                      unsigned limit, double *values,
                                      ZxTraceMapSlot *slots, ZxTraceWrite *undo,
                                      unsigned *iteration) {
  if (t->carried || t->forks || t->append || t->commit || map->type != ZX_USERDATA ||
      map->items[2].type != ZX_VOID || t->count != t->invariant + 3 ||
      t->element != ZX_TRACE_REGS + t->count - 1) {
    return 0;
  }
  unsigned input = ZX_TRACE_REGS + t->invariant;
  const ZxTraceStep *pull = t->steps + t->invariant, *load = pull + 1, *op = load + 1;
  if (pull->op != ZX_TRACE_KEY_NEXT || t->key != input ||
      (load->op != ZX_GUARD_MAP_GET && load->op != ZX_GUARD_MAP_GET_DEFAULT &&
       load->op != ZX_GUARD_INDEX) ||
      load->left + 1u != t->store || load->right != input) {
    return 0;
  }
  int reverse = op->right == input + 1;
  unsigned operand = reverse ? op->left : op->right;
  if (op->op > ZX_GUARD_FLOOR_MOD || (!reverse && op->left != input + 1) ||
      operand >= input) {
    return 0;
  }
  for (unsigned i = 0; i < t->invariant; ++i) {
    if (t->steps[i].op != ZX_TRACE_CONSTANT) {
      return 0;
    }
    values[ZX_TRACE_REGS + i] = zx_scalar_constant(t->steps[i].bits);
  }
  double amount = values[operand];
  size_t available = source->length - cursor;
  unsigned i = 0;
  for (; i < limit && i < available; ++i) {
    ZxValue key = source->items[cursor + i];
    ZxValue *slot;

    if (key.type != ZX_NUMBER && key.type != ZX_STRING) {
      break;
    }
    slot = zx_trace_map_slot(map, key, slots);
    if (!slot || slot->type != ZX_NUMBER) {
      break;
    }

    double current = slot->number, result;
    if (!zx_guard_number(op->op, reverse ? amount : current, reverse ? current : amount,
                         &result)) {
      break;
    }
    *undo = (ZxTraceWrite){slot, current, NULL};
    slot->number = result;
  }
  *iteration = i;
  return 1;
}

#include "trace_reduce.h"

/* Hoist the invariant selector only. Keep unordered comparisons, the first
   nonnumeric slot and the complete last iteration observable to the caller. */
static unsigned zx_scan_run(const ZxScanGuard *c, const ZxValue *base, unsigned n) {
  double key = c->key;
  int hit = c->matches;
  unsigned i = 0, op = c->op;
  if (c->reverse && op >= ZX_GUARD_LT && op <= ZX_GUARD_GE) {
    op = (op - ZX_GUARD_LT + 2) % 4 + ZX_GUARD_LT;
  }
  switch (op) {
  case ZX_GUARD_EQ:
    while (i < n && base[i].type == ZX_NUMBER && ((base[i].number == key) == hit)) {
      ++i;
    }
    break;
  case ZX_GUARD_NE:
    while (i < n && base[i].type == ZX_NUMBER && ((base[i].number != key) == hit)) {
      ++i;
    }
    break;
  case ZX_GUARD_LT:
    while (i < n && base[i].type == ZX_NUMBER && ((base[i].number < key) == hit)) {
      ++i;
    }
    break;
  case ZX_GUARD_LE:
    while (i < n && base[i].type == ZX_NUMBER && ((base[i].number <= key) == hit)) {
      ++i;
    }
    break;
  case ZX_GUARD_GT:
    while (i < n && base[i].type == ZX_NUMBER && ((base[i].number > key) == hit)) {
      ++i;
    }
    break;
  case ZX_GUARD_GE:
    while (i < n && base[i].type == ZX_NUMBER && ((base[i].number >= key) == hit)) {
      ++i;
    }
    break;
  }
  return i;
}

/* A counted search reads consecutive numeric slots until a comparison
   changes direction. The trace has already validated the
   table, captures and callee. Check the range once and keep the last complete
   iteration for ordinary execution, including its debug location and locals. */
static int zx_trace_scan(const ZxScalarTrace *t, ZxFrame *frame, ZxValue **extra,
                         const double *v) {
  if (t->carried != 1 || t->store || t->append || t->iterator || t->commit ||
      t->unrolled || !t->invariant || t->invariant > 2 || t->count != 8) {
    return 0;
  }
  unsigned id = t->carry[0], base = ZX_TRACE_REGS + t->invariant;
  const ZxTraceStep *s = t->steps + t->invariant;
  const ZxTraceStep *inc = t->steps + t->count - 1;
  if (id >= frame->nregisters || t->type[id] != ZX_NUMBER ||
      t->steps[0].op != ZX_TRACE_TRUE || t->steps[0].left >= ZX_TRACE_REGS ||
      t->steps[0].left == id || !v[t->steps[0].left] || s[0].op != ZX_GUARD_LE ||
      s[0].left != id || s[0].right >= ZX_TRACE_REGS || s[0].right == id ||
      s[1].op != ZX_TRACE_TRUE || s[1].left != base || s[2].op != ZX_TRACE_ITEM ||
      s[2].right != id || s[2].left >= ZX_TRACE_REGS ||
      t->type[s[2].left] != ZX_TABLE || s[3].left != base + 2 ||
      inc->op != ZX_TRACE_PLAIN || inc->left != id || inc->right >= ZX_TRACE_REGS ||
      inc->right == id || t->alias[id] != ZX_TRACE_REGS + t->count - 1) {
    return 0;
  }
  const ZxHeap *table = zx_trace_container(frame, extra, s[2].left);
  double first = v[id];
  unsigned n =
      zx_trace_scan_count(table, first, v[s->right], v[inc->right], zx_trace_limit(t));
  if (n < 2) {
    return 0;
  }
  const ZxValue *items = table->items + ((uint32_t)first - 1);
  unsigned i = 0;
  if (t->invariant == 2 && t->steps[1].op == ZX_TRACE_CONSTANT &&
      (s[3].op == ZX_GUARD_EQ || s[3].op == ZX_GUARD_NE) && s[3].right == base - 1 &&
      (s[4].op == ZX_TRACE_TRUE || s[4].op == ZX_TRACE_FALSE) &&
      s[4].left == base + 3) {
    double needle = zx_scalar_constant(t->steps[1].bits);
    int equal = (s[3].op == ZX_GUARD_EQ) == (s[4].op == ZX_TRACE_TRUE);
    ZxScanGuard guard = {ZX_GUARD_EQ, equal, 0, needle};
    i = zx_scan_run(&guard, items, n);
  }
  if (i < 2) {
    return 0;
  }
  frame->registers[id].number = first + i - 1;
  return 1;
}

static int zx_trace_run(ZxRuntime *r, const ZxScalarTrace *primary, ZxFrame *frame,
                        const ZxScalarTrace *other, unsigned fork, size_t slot,
                        unsigned *initial) {
  const ZxScalarTrace *t = primary;
  ZxTraceBytes bytes = {0};
  double v[ZX_TRACE_REGS + ZX_TRACE_STEPS], next[ZX_TRACE_REGS];
  const ZxValue *keys[ZX_TRACE_STEPS];
  ZxValue *regs = frame->registers;
  ZxValue *extra[ZX_TRACE_EXTRA], defaults[ZX_TRACE_EXTRA];
  for (unsigned i = 0; i < t->globals; ++i) {
    const ZxTraceField *field = t->fields + i;
    extra[i] = zx_global(r, field->object, field->key);
  }
  for (unsigned i = t->globals; i < t->field_count; ++i) {
    const ZxTraceField *field = t->fields + i;
    if (field->kind == ZX_FIELD_DEFAULT) {
      defaults[i] = zx_number_bits(field->bits);
    }
    if (!zx_trace_field(extra, i, regs[field->object], r->program.strings[field->key],
                        field->kind, defaults + i)) {
      return 0;
    }
  }
  if ((t->cells && !zx_trace_cells(frame, t->cells, extra + t->globals)) ||
      (t->missing && regs[t->missing - 1].type != ZX_VOID) ||
      (t->length_name && !zx_trace_length_name(regs[t->length_name - 1]))) {
    return 0;
  }
  ZxValue *state = NULL;
  size_t cursor = 0;
  if (t->iterator) {
    state = zx_iterator_values(r, regs[t->next - 1], regs[t->iterator - 1]);
    if (!state) {
      return 0;
    }
    cursor = (size_t)state[1].number;
  }
  for (unsigned i = 0; i < t->slots; ++i) {
    if (!t->type[i]) {
      continue;
    }
    const ZxValue *value =
        i < frame->nregisters ? regs + i : extra[i - frame->nregisters];
    if (t->type[i] == ZX_TRACE_INDEXABLE ? !zx_trace_indexable(*value)
                                         : value->type != t->type[i]) {
      if (t->byte_source == i + 1 && zx_trace_borrow_bytes(*value, &bytes)) {
        continue;
      }
      return 0;
    }
    if (t->type[i] == ZX_NUMBER || t->type[i] == ZX_BOOLEAN) {
      v[i] = value->number;
    }
  }
  if (bytes.data && zx_trace_byte_range(t)) {
    const ZxTraceStep *test = t->steps + t->invariant;
    zx_trace_check_range(&bytes, v[test->left], v[test->right]);
  }
  /* The delayed append must never hide a new element from the iterator.
     The source and destination remain fixed until the batch retires. */
  ZxHeap *destination =
      t->append ? zx_trace_container(frame, extra, t->append - 1) : NULL;
  if (state && destination == state[0].heap) {
    return 0;
  }
  for (unsigned i = 0; i < t->method_count; ++i) {
    const ZxTraceMethod *m = t->methods + i;
    const ZxValue *fn =
        m->name == UINT32_MAX
            ? regs + m->object
            : zx_plain_field(regs[m->object], r->program.strings[m->name]);
    if (!fn || !zx_call_binding(r, *fn, m->id, m->receiver, m->arity)) {
      return 0;
    }
  }
  for (unsigned i = 0; i < t->map_method_count; ++i) {
    const ZxTraceMapMethod *method = t->map_methods + i;
    ZxValue object = method->object < frame->nregisters
                         ? regs[method->object]
                         : *extra[method->object - frame->nregisters];
    ZxValue same = method->same < frame->nregisters
                       ? regs[method->same]
                       : *extra[method->same - frame->nregisters];
    if (object.type != same.type || object.heap != same.heap ||
        !zx_trace_map_method(r, object, r->program.strings[method->name],
                             method->write)) {
      return 0;
    }
  }
  for (unsigned i = 0; i < t->callee_count; ++i) {
    const ZxTraceCallee *c = t->callees + i;
    if (!zx_call_binding(r, *zx_global(r, c->module, c->slot), c->id, 0, c->arity)) {
      return 0;
    }
  }
  /* The ziran/lua entries must still be the exact natives the plan pinned;
     a rebound global replays in the interpreter. */
  for (unsigned i = 0; i < t->native_count; ++i) {
    const ZxTraceNative *n = t->natives + i;
    if (!zx_lua_entry_live(r, n->module, n->slot, n->native) ||
        zx_lua_entry_at(&r->program, n->module, n->slot) != (int)n->entry) {
      return 0;
    }
  }
  ZxValue mapping = zx_void();
  unsigned mapping_limit = ZX_TRACE_BATCH;
  if (t->mapping_count) {
    if (!state || !t->store || fork != ZX_TRACE_STEPS) {
      return 0;
    }
    for (unsigned i = 0; i < t->mapping_count; ++i) {
      const ZxTraceMapping *m = t->mappings + i;
      ZxValue object = m->object < frame->nregisters
                           ? regs[m->object]
                           : *extra[m->object - frame->nregisters];
      const ZxValue *globals = r->program.modules[m->module].globals;
      if (!globals || !zx_mapping_binding(r, globals[m->slot], object, m->write) ||
          (mapping.type != ZX_VOID &&
           (mapping.type != object.type || mapping.heap != object.heap))) {
        return 0;
      }
      mapping = object;
    }
    mapping_limit = zx_mapping_prefix(mapping, state[0].heap, cursor, ZX_TRACE_BATCH);
    if (mapping_limit < 2) {
      return 0;
    }
  }
  if (t->binding_count && !zx_trace_bindings(r, frame, t->bindings, t->binding_count)) {
    return 0;
  }
#ifdef ZX_TRACE_LLVM
  ZxLoopCompiler *compiler = zx_loop_compiler;
  ZxLoopCode *code = zx_loop_code(compiler, r, slot);
  if (code) {
    zx_loop_poll(compiler, code);
  }
  /* Wait for another entry before spending a compilation attempt. This also
     avoids compiling a long trace whose final batch exhausted the loop. */
  if (code && code->heat >= ZX_JIT_THRESHOLD && !code->attempted &&
      compiler->attempts < ZX_JIT_BUDGET) {
    zx_jit_compile(compiler, code, primary, other, fork);
  }
  int portable = !compiler || (code && code->attempted && !code->native.entry);
#else
  int portable = 1;
#endif
  if (!t->mapping_count && portable && fork == ZX_TRACE_STEPS &&
      zx_trace_scan(primary, frame, extra, v)) {
    return ZX_TRACE_REPLAY;
  }
  if (!t->mapping_count && portable && (primary->carried || destination) &&
      (primary->count <= ZX_REDUCE_STEPS || primary->unrolled)) {
    int reduced = zx_trace_columns(primary, other, fork, frame, extra, v, state, cursor,
                                   destination);
    if (reduced) {
      return reduced;
    }
  }
#ifdef ZX_TRACE_LLVM
  if (code && code->native.entry && code->heat >= ZX_JIT_THRESHOLD) {
    double previous[6];
    ZxLoopOutput output = {.items = compiler->output};
    unsigned array = llvm_loop_array_source(t);
    if (array) {
      const ZxHeap *source = zx_trace_container(frame, extra, array - 1);
      if (!llvm_loop_array_input(&output, source)) {
        return 0;
      }
    } else if (t->store) {
      output.slots = compiler->output;
      ZxHeap *target = t->store ? zx_trace_container(frame, extra, t->store - 1) : NULL;
      output.capacity =
          zx_loop_slots(code, target, state[0].heap, cursor, output.slots);
      if (output.capacity > mapping_limit) {
        output.capacity = mapping_limit;
      }
      if (!output.capacity) {
        return 0;
      }
    } else if (state) {
      const ZxHeap *source = state[0].heap;
      output.input = source->items + cursor;
      output.end = source->items + source->length;
    }
    if (destination) {
      size_t limit =
          destination->capacity < UINT32_MAX ? destination->capacity : UINT32_MAX;
      if (destination->data || destination->array_prototype ||
          destination->length >= limit) {
        return 0;
      }
      size_t room = limit - destination->length;
      output.capacity = room < ZX_TRACE_BATCH ? (uint32_t)room : ZX_TRACE_BATCH;
    }
    unsigned completed = loop_entry(code, 0)(v, previous, &output);
    compiler->entries++;
    compiler->iterations += completed;
    if (t->store) {
      /* Stop speculating far ahead of an arithmetic guard that keeps
         failing. Grow back to a full batch after successful entries. */
      if (completed < output.capacity) {
        code->lookahead = completed < 16 ? 16 : completed;
      } else if (completed == code->lookahead) {
        code->lookahead =
            completed < ZX_TRACE_BATCH / 2 ? completed * 2 : ZX_TRACE_BATCH;
      }
    }
    /* A side exit can retire no work, including when its only iteration
       must be replayed. Requalify the existing page through successful
       scalar batches before speculating again on the current inputs. */
    if (!completed || (!t->commit && completed == 1)) {
      code->heat = 0;
    }
    if (!completed) {
      return 0;
    }
    if (state) {
      state[1].number = cursor + completed - 1;
    }
    if (t->store) {
      output.slots[completed - 1]->number = output.overwritten;
    }
    /* The shared plan excludes every read of the destination, so all
       retired appends are visible together before the next safepoint. */
    for (unsigned i = 0; i < output.previous; i++) {
      destination->items[destination->length++] =
          (ZxValue){ZX_NUMBER, .number = output.items[i]};
    }
    for (unsigned j = 0; j < t->carried; j++) {
      unsigned id = t->carry[j];
      ZxValue *value =
          id < frame->nregisters ? regs + id : extra[id - frame->nregisters];
      value->number = t->commit ? v[id] : previous[j];
    }
    if (mapping.type != ZX_VOID) {
      zx_mapping_finish(mapping);
    }
    return t->commit ? ZX_TRACE_COMMITTED : (completed > 1 ? ZX_TRACE_REPLAY : 0);
  }
#else
  (void)slot;
  (void)initial;
#endif
  ZxTraceMapSlot slots[ZX_TRACE_MAP_SLOTS];
  ZxTraceMapSlot *cache = NULL;
  if (t->store && zx_trace_boxed_key(t, t->key)) {
    memset(slots, 0, sizeof slots);
    cache = slots;
  }
  ZxTraceWrite undo = {0};
  ZxValue pending = {.type = ZX_VOID};
  double last[ZX_TRACE_EXTRA];
  unsigned iteration = 0;
  unsigned limit = zx_trace_limit(primary);
  if (limit > mapping_limit) {
    limit = mapping_limit;
  }
#ifdef ZX_TRACE_LLVM
  limit = zx_loop_trial(compiler, r, initial, limit, primary->commit);
#endif
  if (state && t->store &&
      zx_trace_update_map(t, zx_trace_container(frame, extra, t->store - 1),
                          state[0].heap, cursor, limit, v, cache, &undo, &iteration)) {
    goto done;
  }
  for (; iteration < limit; ++iteration) {
    t = primary;
    const ZxTraceStep *write = NULL;
    for (unsigned i = iteration ? t->invariant : 0; i < t->count; ++i) {
      const ZxTraceStep *s = &t->steps[i];
      if (i == fork) {
        if ((v[s->left] != 0) != (s->op == ZX_TRACE_TRUE)) {
          t = other;
        }
        continue;
      }
      double *out = &v[ZX_TRACE_REGS + i];
      switch (s->op) {
        /* A constant selector lets the C compiler inline the arithmetic and
           its exact guard without a second dispatch through zx_guard_number. */
#define ZX_NUMBER_STEP(selector)                                                       \
  case selector:                                                                       \
    if (!zx_guard_number(selector, v[s->left], v[s->right], out)) {                    \
      goto done;                                                                       \
    }                                                                                  \
    break
        ZX_NUMBER_STEP(ZX_GUARD_ADD);
        ZX_NUMBER_STEP(ZX_GUARD_SUB);
        ZX_NUMBER_STEP(ZX_GUARD_MUL);
        ZX_NUMBER_STEP(ZX_GUARD_FLOOR_MOD);
        ZX_NUMBER_STEP(ZX_GUARD_FLOOR_DIV);
        ZX_NUMBER_STEP(ZX_GUARD_DIV);
        ZX_NUMBER_STEP(ZX_GUARD_LT);
        ZX_NUMBER_STEP(ZX_GUARD_LE);
        ZX_NUMBER_STEP(ZX_GUARD_GT);
        ZX_NUMBER_STEP(ZX_GUARD_GE);
        ZX_NUMBER_STEP(ZX_GUARD_EQ);
        ZX_NUMBER_STEP(ZX_GUARD_NE);
        ZX_NUMBER_STEP(ZX_GUARD_TRUTH);
        ZX_NUMBER_STEP(ZX_TRACE_PLAIN + 0);
        ZX_NUMBER_STEP(ZX_TRACE_PLAIN + 1);
        ZX_NUMBER_STEP(ZX_TRACE_PLAIN + 2);
        ZX_NUMBER_STEP(ZX_TRACE_PLAIN + 3);
#undef ZX_NUMBER_STEP
      case ZX_TRACE_CONSTANT:
        memcpy(out, &s->bits, sizeof *out);
        break;
      case ZX_TRACE_TRUE:
        if (!v[s->left]) {
          goto done;
        }
        break;
      case ZX_TRACE_FALSE:
        if (v[s->left]) {
          goto done;
        }
        break;
      case ZX_TRACE_NOT:
        *out = !v[s->left];
        break;
      case ZX_TRACE_I32:
      case ZX_TRACE_TYPED_STEP:
      case ZX_TRACE_TYPED_CMP: {
        /* Typed scalar steps. The plan whitelisted the portable results;
           only the dynamic error edges remain to replay. */
        unsigned type = (unsigned)s->bits & 255;
        unsigned v3 = ((unsigned)s->bits >> 8) & 255;
        unsigned mode = (unsigned)s->bits >> 16;
        if (s->op == ZX_TRACE_TYPED_CMP) {
          ZxValue flag =
              zx_typed_compare(type, v3, (ZxValue){ZX_NUMBER, .number = v[s->left]},
                               (ZxValue){ZX_NUMBER, .number = v[s->right]});
          if (flag.type != ZX_BOOLEAN) {
            goto done;
          }
          *out = flag.number;
          break;
        }
        if (type == ZX01_I32 &&
            (v3 == ZX01_SDIV || v3 == ZX01_UDIV || v3 == ZX01_SREM ||
             v3 == ZX01_UREM) &&
            !(uint32_t)v[s->right]) {
          goto done;
        }
        if (s->op == ZX_TRACE_I32 && v3 == ZX01_CONVERT && mode >= 5) {
          double value = trunc(v[s->left]);
          if (!(mode == 5 ? value >= -0x1p31 && value < 0x1p31
                          : value >= 0 && value < 0x1p32)) {
            goto done;
          }
        }
        ZxValue computed =
            s->op == ZX_TRACE_I32
                ? zx_i32(v3, mode, (ZxValue){ZX_NUMBER, .number = v[s->left]},
                         (ZxValue){ZX_NUMBER, .number = v[s->right]})
                : zx_typed(type, v3, (ZxValue){ZX_NUMBER, .number = v[s->left]},
                           (ZxValue){ZX_NUMBER, .number = v[s->right]});
        if (computed.type != ZX_NUMBER && computed.type != ZX_BOOLEAN) {
          goto done;
        }
        *out = computed.number;
        break;
      }
      case ZX_TRACE_TYPED_CONV: {
        unsigned mode = (unsigned)s->bits & 255;
        unsigned from = ((unsigned)s->bits >> 8) & 255;
        unsigned to = (unsigned)s->bits >> 16;
        if (mode == 5 || mode == 6) {
          double value = trunc(v[s->left]);
          if (to == ZX01_I32) {
            if (!(mode == 5 ? value >= -0x1p31 && value < 0x1p31
                            : value >= 0 && value < 0x1p32)) {
              goto done;
            }
          } else if (!(mode == 5 ? value >= -0x1p63 && value < 0x1p63
                                 : value >= 0 && value < 0x1p64)) {
            goto done;
          }
        }
        ZxValue converted = zx_typed_convert(
            mode, from, to, (ZxValue){ZX_NUMBER, .number = v[s->left]});
        if (converted.type != ZX_NUMBER) {
          goto done;
        }
        *out = converted.number;
        break;
      }
      case ZX_TRACE_MEM_LOAD: {
        /* Linear memory: the block identity is read live every step, so a
           grown or moved block between plan and batch stays correct; an
           out-of-range address replays in the interpreter. */
        static const unsigned char widths[ZX_LOAD_VALUE + 1] = {
            [ZX_LOAD_U8] = 1,  [ZX_LOAD_S8] = 1,      [ZX_LOAD_U16] = 2,
            [ZX_LOAD_S16] = 2, [ZX_LOAD_I32] = 4,     [ZX_LOAD_F32] = 4,
            [ZX_LOAD_F64] = 8, [ZX_LOAD_POINTER] = 4, [ZX_LOAD_VALUE] = 4};
        uint32_t at = (uint32_t)v[s->left];
        unsigned width =
            s->bits < sizeof widths && widths[s->bits] ? widths[s->bits] : 0;
        if (!width || at >= r->memory.size || width > r->memory.size - at) {
          goto done;
        }
        ZxValue loaded = zx_typed_load(r, (unsigned)s->bits,
                                       (ZxValue){ZX_NUMBER, .number = v[s->left]});
        if (loaded.type != ZX_NUMBER) {
          goto done;
        }
        *out = loaded.number;
        break;
      }
      case ZX_TRACE_MEM_STORE: {
        static const unsigned char widths[ZX_STORE_VALUE + 1] = {
            [ZX_STORE_I8] = 1,   [ZX_STORE_I16] = 2, [ZX_STORE_I32] = 4,
            [ZX_STORE_F32] = 4,  [ZX_STORE_F64] = 8, [ZX_STORE_POINTER] = 8,
            [ZX_STORE_VALUE] = 4};
        uint32_t at = (uint32_t)v[s->left];
        unsigned width =
            s->bits < sizeof widths && widths[s->bits] ? widths[s->bits] : 0;
        if (!width || at >= r->memory.size || width > r->memory.size - at) {
          goto done;
        }
        write = s;
        break;
      }
      case ZX_TRACE_KEY_NEXT:
        if (!state ||
            !(keys[i] = zx_trace_key_at(
                  state[0].heap, (ZxValue){ZX_NUMBER, .number = cursor + iteration}))) {
          goto done;
        }
        break;
      case ZX_TRACE_KEY_AT:
      case ZX_GUARD_INDEX:
      case ZX_GUARD_MAP_GET:
      case ZX_GUARD_MAP_GET_DEFAULT: {
        ZxValue key = zx_trace_boxed_key(t, s->right)
                          ? *keys[s->right - ZX_TRACE_REGS]
                          : (ZxValue){ZX_NUMBER, .number = v[s->right]};
        ZxHeap *h = zx_trace_container(frame, extra, s->left);
        if (s->op == ZX_TRACE_KEY_AT) {
          if (!(keys[i] = zx_trace_key_at(h, key))) {
            goto done;
          }
        } else if (s->op == ZX_GUARD_INDEX) {
          if (!zx_trace_index(h, key, out)) {
            goto done;
          }
        } else if (!zx_trace_get(h, key, s->op == ZX_GUARD_MAP_GET_DEFAULT, s->bits,
                                 out, t->store == s->left + 1u ? cache : NULL)) {
          goto done;
        }
        break;
      }
      case ZX_TRACE_NEXT:
        if (!state || !zx_trace_next(state, cursor + iteration, out)) {
          goto done;
        }
        break;
      case ZX_TRACE_JS_ITEM:
        if (bytes.data
                ? !zx_trace_read_byte(&bytes, v[s->right], out)
                : v[s->right] < 0 || !zx_guard_numeric_element(
                                         zx_trace_container(frame, extra, s->left),
                                         v[s->right], out)) {
          goto done;
        }
        break;
      case ZX_TRACE_LEN:
        if (!zx_trace_length(zx_trace_container(frame, extra, s->left), out)) {
          goto done;
        }
        break;
      case ZX_TRACE_ITEM:
        if (!zx_trace_item(zx_trace_container(frame, extra, s->left), v[s->right],
                           out)) {
          goto done;
        }
        break;
      default:
        if (!zx_guard_number(s->op, v[s->left], v[s->right], out)) {
          goto done;
        }
      }
    }
    if (t->append) {
      ZxValue item =
          t->element == 255 ? zx_void() : (ZxValue){ZX_NUMBER, .number = v[t->element]};
      if (!zx_trace_append(destination, &pending, item)) {
        break;
      }
    }
    if (t->store) {
      ZxHeap *h = zx_trace_container(frame, extra, t->store - 1);
      if (zx_trace_boxed_key(t, t->key)
              ? !zx_trace_key_store(h, *keys[t->key - ZX_TRACE_REGS], v[t->element],
                                    &undo, cache)
              : !zx_trace_store(h, v[t->key], v[t->element], &undo)) {
        break;
      }
    }
    if (write) {
      zx_typed_store(r, (unsigned)write->bits,
                     (ZxValue){ZX_NUMBER, .number = v[write->left]},
                     (ZxValue){ZX_NUMBER, .number = v[write->right]});
    }
    /* Parallel copy. The previous state is exactly the restart point. */
    for (unsigned j = 0; j < t->carried; ++j) {
      unsigned id = t->carry[j];
      next[j] = v[t->alias[id]];
      if (t->commit) {
        continue;
      }
      if (id < frame->nregisters) {
        regs[id].number = v[id];
      } else {
        last[id - frame->nregisters] = v[id];
      }
    }
    for (unsigned j = 0; j < t->carried; ++j) {
      v[t->carry[j]] = next[j];
    }
  }
done:
#ifdef ZX_TRACE_LLVM
  if (iteration) {
    zx_loop_heat(code, initial, iteration - !primary->commit);
  }
#endif
  if (primary->commit) {
    for (unsigned j = 0; j < primary->carried; ++j) {
      unsigned id = primary->carry[j];
      regs[id].number = v[id];
    }
    return iteration ? ZX_TRACE_COMMITTED : 0;
  }
  if (state && iteration) {
    state[1].number = cursor + iteration - 1;
  }
  if (iteration && (t->field_count || t->cells)) {
    for (unsigned j = 0; j < t->carried; ++j) {
      unsigned id = t->carry[j];
      if (id >= frame->nregisters) {
        unsigned cell = id - frame->nregisters;
        extra[cell]->number = last[cell];
      }
    }
  }
  zx_trace_restore(undo);
  if (mapping.type != ZX_VOID) {
    zx_mapping_finish(mapping);
  }
  return iteration > 1 ? ZX_TRACE_REPLAY : 0;
}

static size_t zx_trace_slot(ZxRuntime *r, unsigned function, unsigned tail) {
  return (function * 31u + tail) % (sizeof r->trace_sites / sizeof *r->trace_sites);
}

static int zx_trace_site_matches(const ZxTraceSite *site, unsigned function,
                                 unsigned top, unsigned tail) {
  return site && site->function == function && site->top == top && site->tail == tail;
}

/* Plans contain instruction and binding descriptors, never borrowed guest
   pointers. Equality only deduplicates cache storage; every execution still
   passes zx_trace_run's live guards, including method and callee identities. */
static int zx_trace_site_plan(const ZxTraceSite *site, unsigned fork,
                              const ZxScalarTrace *primary,
                              const ZxScalarTrace *other) {
  return site->fork == fork && !memcmp(&site->primary, primary, sizeof *primary) &&
         (fork == ZX_TRACE_STEPS || !memcmp(&site->other, other, sizeof *other));
}

static size_t zx_trace_cache_store(ZxRuntime *r, unsigned function, unsigned top,
                                   unsigned tail, const ZxScalarTrace *primary,
                                   const ZxScalarTrace *other, unsigned fork,
                                   unsigned initial, const ZxScanSite *scan) {
#ifndef ZX_TRACE_LLVM
  (void)initial;
#endif
  size_t count = sizeof r->trace_sites / sizeof *r->trace_sites;
  size_t first = zx_trace_slot(r, function, tail), slot = SIZE_MAX;
  for (size_t i = 0; i < count; ++i) {
    size_t candidate = (first + i) % count;
    ZxTraceSite *site = r->trace_sites[candidate];
    if (zx_trace_site_matches(site, function, top, tail) && site->is_scan && scan) {
      slot = candidate;
      break;
    }
    if (zx_trace_site_matches(site, function, top, tail) && !site->is_scan && !scan &&
        zx_trace_site_plan(site, fork, primary, other)) {
#ifdef ZX_TRACE_LLVM
      if (zx_loop_compiler && zx_loop_compiler->runtime == r) {
        zx_loop_heat(zx_loop_compiler->slots + candidate, NULL, initial);
      }
#endif
      return candidate;
    }
    if (!site && slot == SIZE_MAX) {
      slot = candidate;
    }
  }
  /* Keep alternate live bindings in the existing bounded cache. Only a full
     cache evicts the hashed slot; its code and pending job retire together. */
  if (slot == SIZE_MAX) {
    slot = first;
  }
  ZxTraceSite *site = r->trace_sites[slot];
#ifdef ZX_TRACE_LLVM
  ZxLoopCompiler *compiler = zx_loop_compiler;
  if (!scan && site && !site->is_scan && compiler && compiler->runtime == r &&
      compiler->worker->diagnostic && compiler->slots[slot].pending) {
    fprintf(stderr,
            "ZX01 LLVM replacement site=%zu old_function=%u function=%u "
            "old_top=%u top=%u old_tail=%u tail=%u same_plan=0 "
            "old_callees=%u callees=%u old_methods=%u methods=%u "
            "old_callee=%u callee=%u old_method=%u method=%u\n",
            slot, site->function, function, site->top, top, site->tail, tail,
            site->primary.callee_count, primary->callee_count,
            site->primary.method_count, primary->method_count,
            site->primary.callee_count ? site->primary.callees[0].id : UINT_MAX,
            primary->callee_count ? primary->callees[0].id : UINT_MAX,
            site->primary.method_count ? site->primary.methods[0].id : UINT_MAX,
            primary->method_count ? primary->methods[0].id : UINT_MAX);
  }
#endif
  if (!site) {
    site = malloc(sizeof *site);
    if (!site) {
      zx_error("out of memory");
    }
    r->allocation_bytes += sizeof *site;
    r->trace_sites[slot] = site;
  }
#ifdef ZX_TRACE_LLVM
  zx_jit_retire(r, slot);
  if (compiler && compiler->runtime == r) {
    compiler->slots[slot].heat = initial;
  }
#endif
  site->function = function;
  site->top = top;
  site->tail = tail;
  site->is_scan = scan != NULL;
  if (scan) {
    site->scan = *scan;
    return slot;
  }
  site->primary = *primary;
  site->fork = fork;
  if (fork < ZX_TRACE_STEPS) {
    site->other = *other;
  }
  return slot;
}

static inline int zx_trace_enter(ZxRuntime *r, ZxFrame *frame, unsigned function,
                                 unsigned top, unsigned tail) {
  if (r->lua_debug_event) {
    return 0;
  }
  size_t count = sizeof r->trace_sites / sizeof *r->trace_sites;
  size_t first = zx_trace_slot(r, function, tail);
  for (size_t i = 0; i < count; ++i) {
    size_t slot = (first + i) % count;
    ZxTraceSite *site = r->trace_sites[slot];
    if (zx_trace_site_matches(site, function, top, tail) && !site->is_scan &&
        site->primary.commit &&
        zx_trace_run(r, &site->primary, frame, &site->other, site->fork, slot, NULL)) {
      return 1;
    }
  }
  return 0;
}

typedef struct {
  const ZxStackChunk *chunk;
  size_t left;
} ZxScanCapacity;

/* A proven call must fit in the existing stack chunks. Simulate the frame
   reservation without changing the stack, allocating or collecting. */
static int zx_scan_reserve_frame(ZxScanCapacity *path, unsigned depth, unsigned slots) {
  ZxScanCapacity space = path[depth - 1];
  if (slots > space.left) {
    space.chunk = space.chunk->next;
    if (!space.chunk || space.chunk->capacity < slots) {
      return 0;
    }
    space.left = space.chunk->capacity;
  }
  space.left -= slots;
  path[depth] = space;
  return 1;
}

typedef struct {
  ZxScanCapacity space[ZX_SCAN_DEPTH];
  ZxScanPlan *plan;
  ZxRuntime *r;

  struct {
    ZxValue *slot;
    ZxScanValue current;
    unsigned mod, key;
  } pending[ZX_SCAN_WRITES];

  unsigned writes;
  ZxFrame *frame;
  unsigned top, tail, counter, work, n, terms, compared;
  double first;
  ZxHeap *data;
  ZxScanGuard guards[ZX_SCAN_TERMS];
  unsigned char input[ZX_TRACE_REGS], written[ZX_TRACE_REGS];
} ZxScanPath;

static int zx_scan_identical(ZxValue a, ZxValue b) {
  return a.type == b.type && a.word == b.word;
}

static inline ZxScanValue zx_scan_fixed(ZxValue v) {
  return (ZxScanValue){v, ZX_SCAN_FIXED, 0};
}

static inline int zx_scan_valid_word(ZxScanValue x) {
  return x.kind == ZX_SCAN_FIXED && x.v.type == ZX_NUMBER && x.v.number >= 0 &&
         x.v.number <= UINT32_MAX && x.v.number == (uint32_t)x.v.number;
}

/* A path that cannot be encoded may still run once. Only publish complete
   read sets. Repeated frame reservations must stay in call order. */
static unsigned zx_scan_record(ZxScanPath *p, unsigned op, unsigned a, unsigned b,
                               ZxValue value) {
  ZxScanPlan *t = p->plan;
  if (!t || a > 65535 || t->nreads >= ZX_SCAN_MAXREADS) {
    p->plan = NULL;
    return 0;
  }
  uint64_t bits = 0;
  switch (value.type) {
  case ZX_VOID:
  case ZX_NUMBER:
  case ZX_BOOLEAN:
  case ZX_NULL:
    bits = value.word;
    break;
  case ZX_FUNCTION:
    if (value.heap->builtin != ZX_HEAP_CLOSURE ||
        value.heap->function >= p->r->program.function_count) {
      p->plan = NULL;
      return 0;
    }
    bits = value.heap->function;
    break;
  case ZX_STRING:
    bits = value.heap->builtin;
    break;
  case ZX_TABLE:
    break;
  default:
    p->plan = NULL;
    return 0;
  }
  if (((op == ZX_SCAN_FIELD || op == ZX_SCAN_SAME) && (!a || !b)) ||
      (op == ZX_SCAN_CAPTURE && !a)) {
    p->plan = NULL;
    return 0;
  }
  ZxScanRead d = {op, value.type, a, b, bits};
  if (op != ZX_SCAN_FRAME) {
    for (unsigned j = 0; j < t->nreads; j++) {
      if (!memcmp(&t->reads[j], &d, sizeof d)) {
        return ZX_SCAN_FIRST + j;
      }
    }
  }
  t->reads[t->nreads] = d;
  return ZX_SCAN_FIRST + t->nreads++;
}

static int zx_scan_replay(const ZxScanPlan *t, ZxScanPath *p) {
  if (!t->data || t->id != p->frame->closure.heap->function || t->top != p->top ||
      t->tail != p->tail || p->first > t->limit || p->r->depth + t->depth >= 512) {
    return 0;
  }
  ZxValue v[ZX_SCAN_FIRST + ZX_SCAN_MAXREADS];
  v[ZX_SCAN_ROOT] = p->frame->closure;
  for (unsigned j = 0; j < t->nreads; j++) {
    const ZxScanRead *d = t->reads + j;
    ZxValue x, *ptr, source;
#define ZX_SCAN_VAL(k) ((k) < ZX_SCAN_ROOT ? p->frame->registers[(k) - 1] : v[(k)])
    switch (d->op) {
    case ZX_SCAN_FRAME:
      if (!zx_scan_reserve_frame(p->space, d->a, d->b)) {
        return 0;
      }
      continue;
    case ZX_SCAN_SAME:
      if (!zx_scan_identical(ZX_SCAN_VAL(d->a), ZX_SCAN_VAL(d->b))) {
        return 0;
      }
      continue;
    case ZX_SCAN_INPUT:
      x = p->frame->registers[d->a];
      break;
    case ZX_SCAN_LITERAL:
      x = p->r->program.strings[d->b];
      break;
    case ZX_SCAN_GLOBAL:
    case ZX_SCAN_WRITE:
      ptr = zx_global(p->r, d->a, d->b);
      if (!ptr) {
        return 0;
      }
      x = *ptr;
      break;
    case ZX_SCAN_CAPTURE:
      source = ZX_SCAN_VAL(d->a);
      if (source.type != ZX_FUNCTION || source.heap->builtin != ZX_HEAP_CLOSURE ||
          d->b >= source.heap->length || source.heap->items[d->b].type != ZX_CELL) {
        return 0;
      }
      x = source.heap->items[d->b].heap->items[0];
      break;
    case ZX_SCAN_FIELD:
      source = ZX_SCAN_VAL(d->a);
      if (source.type != ZX_TABLE || ZX_SCAN_VAL(d->b).type != ZX_STRING) {
        return 0;
      }
      x = zx_table_get(source, ZX_SCAN_VAL(d->b));
      break;
    default:
      return 0;
    }
    if (x.type != d->type) {
      return 0;
    }
    switch (x.type) {
    case ZX_TABLE:
      break;
    case ZX_STRING:
      if ((uint64_t)x.heap->builtin != d->bits) {
        return 0;
      }
      break;
    case ZX_FUNCTION:
      if (x.heap->builtin != ZX_HEAP_CLOSURE || x.heap->function != d->bits) {
        return 0;
      }
      break;
    default:
      if (x.word != d->bits) {
        return 0;
      }
      break;
    }
    v[ZX_SCAN_FIRST + j] = x;
  }
  ZxValue table = ZX_SCAN_VAL(t->data);
#undef ZX_SCAN_VAL
  if (table.type != ZX_TABLE || p->first > table.heap->length) {
    return 0;
  }
  p->data = table.heap;
  p->terms = t->count;
  memcpy(p->guards, t->guards, sizeof t->guards);
  unsigned n = t->limit - (unsigned)p->first + 1;
  if (n < p->n) {
    p->n = n;
  }
  return 1;
}

static inline int zx_scan_predicate(const ZxScanGuard *c, double x) {
  double result;
  return zx_guard_number(c->op, c->reverse ? c->key : x, c->reverse ? x : c->key,
                         &result) &&
         (result != 0) == c->matches;
}

#define ZX_SCAN_CHECK(x)                                                               \
  do {                                                                                 \
    if (!(x)) {                                                                        \
      return 0;                                                                        \
    }                                                                                  \
  } while (0)

/* Only inspect explicit value and table operations whose result can be
   established without entering host code or allocating guest objects. */
static int zx_scan_intrinsic(ZxScanPath *p, unsigned id, const ZxScanValue *inputs,
                             unsigned n, ZxScanValue *result) {
  ZxScanValue out;
  ZxScanValue h = inputs[0], k = inputs[1];
  switch (id) {
  case ZX_BUILTIN_VALUE_TYPE:
    ZX_SCAN_CHECK(n == 1);
    out = zx_scan_fixed(zx_number(h.v.type));
    break;
  case ZX_BUILTIN_IS_CLOSURE:
    ZX_SCAN_CHECK(n == 1 && h.v.type == ZX_FUNCTION && !h.kind);
    out = zx_scan_fixed(zx_number(h.v.heap->builtin == ZX_HEAP_CLOSURE));
    break;
  case ZX_BUILTIN_PARAMETER_TYPE:
    ZX_SCAN_CHECK(
        n == 2 && h.v.type == ZX_FUNCTION && h.v.heap->builtin == ZX_HEAP_CLOSURE &&
        h.v.heap->function < p->r->program.function_count && zx_scan_valid_word(k));
    {
      const ZxFunction *g = &p->r->program.functions[h.v.heap->function];
      unsigned j = k.v.number;
      out = zx_scan_fixed(zx_number(j >= g->arity ? -1 : (int)g->parameters[j]));
    }
    break;
  case ZX_BUILTIN_AS_BYTES:
    ZX_SCAN_CHECK(n == 1 && !h.kind && h.v.type == ZX_STRING &&
                  h.v.heap->builtin == ZX_HEAP_BYTES);
    out = h;
    break;
  case ZX_BUILTIN_TABLE_META:
    ZX_SCAN_CHECK(n == 1 && !h.kind && h.v.type == ZX_TABLE);
    p->plan = NULL;
    out = zx_scan_fixed(zx_table_metatable(h.v));
    ZX_SCAN_CHECK(out.v.type == ZX_VOID);
    break;
  case ZX_BUILTIN_TABLE_GET:
    ZX_SCAN_CHECK(n == 2 && !h.kind && h.v.type == ZX_TABLE);
    /* Beyond both indexed regions the increasing suffix stays absent. */
    if (k.kind == ZX_SCAN_POSITION && p->compared && p->first > h.v.heap->length &&
        p->first > h.v.heap->table_sparse_end) {
      p->plan = NULL;
      out = zx_scan_fixed(zx_void());
      break;
    }
    if (k.kind == ZX_SCAN_POSITION) {
      ZX_SCAN_CHECK(!p->data && p->compared && p->first <= h.v.heap->length);
      p->data = h.v.heap;
      if (!h.ref) {
        p->plan = NULL;
      }
      out = (ZxScanValue){p->data->items[(size_t)p->first - 1], ZX_SCAN_ELEMENT, 0};
      ZX_SCAN_CHECK(out.v.type == ZX_NUMBER);
      if (p->plan) {
        p->plan->data = h.ref;
      }
    } else {
      ZX_SCAN_CHECK(!k.kind && k.v.type == ZX_STRING);
      out = zx_scan_fixed(zx_table_get(h.v, k.v));
      out.ref = zx_scan_record(p, ZX_SCAN_FIELD, h.ref, k.ref, out.v);
    }
    break;
  default:
    ZX_SCAN_CHECK(0);
  }
  *result = out;
  return 1;
}

/* Preserve the provenance of the increment. A comparison becomes constant
   only for the range or the element predicate recorded alongside it. */
static int zx_scan_pair(ZxScanPath *p, unsigned op, ZxScanValue x, ZxScanValue y,
                        ZxScanValue *result) {
  ZX_SCAN_CHECK(x.v.type == ZX_NUMBER && y.v.type == ZX_NUMBER);
  if (op == ZX_GUARD_ADD) {
    ZX_SCAN_CHECK(x.kind == ZX_SCAN_POSITION && !y.kind && y.v.number == 1);
    *result = (ZxScanValue){zx_number(p->first + 1), ZX_SCAN_NEXT, 0};
    return 1;
  }
  ZX_SCAN_CHECK(zx_guard_comparison(op));
  double b;
  ZX_SCAN_CHECK(zx_guard_number(op, x.v.number, y.v.number, &b));
  *result = zx_scan_fixed(zx_boolean(!!b));
  if (x.kind == ZX_SCAN_POSITION && !y.kind && op == ZX_GUARD_LE) {
    ZX_SCAN_CHECK(b && y.v.number <= UINT32_MAX);
    unsigned n = (unsigned)y.v.number - (unsigned)p->first + 1;
    /* Avoid walking through callees when only a short suffix remains. */
    ZX_SCAN_CHECK(n >= ZX_SCAN_MIN);
    p->n = n < p->n ? n : p->n;
    p->compared = 1;
    if (p->plan && p->plan->limit > (unsigned)y.v.number) {
      p->plan->limit = (unsigned)y.v.number;
    }
  } else if ((x.kind == ZX_SCAN_ELEMENT && !y.kind) ||
             (y.kind == ZX_SCAN_ELEMENT && !x.kind)) {
    ZX_SCAN_CHECK(p->terms < ZX_SCAN_TERMS);
    p->guards[p->terms++] = (ZxScanGuard){op, !!b, y.kind == ZX_SCAN_ELEMENT,
                                          y.kind ? x.v.number : y.v.number};
  } else {
    ZX_SCAN_CHECK(!x.kind && !y.kind);
  }
  return 1;
}

static int zx_scan_invariants(ZxScanPath *p, const ZxFunction *f, const ZxScanValue *v,
                              const unsigned char *used, const unsigned char *defined) {
  for (unsigned j = 0; j < p->writes; j++) {
    unsigned module = p->pending[j].mod, slot = p->pending[j].key;
    ZxScanValue x = p->pending[j].current;
    ZxValue *ptr = p->pending[j].slot;
    ZX_SCAN_CHECK(zx_scan_identical(*ptr, x.v));
    if (x.v.type == ZX_STRING || x.v.type == ZX_FUNCTION || x.v.type == ZX_TABLE) {
      unsigned global = zx_scan_record(p, ZX_SCAN_GLOBAL, module, slot, x.v);
      if (!x.ref || !global) {
        p->plan = NULL;
      } else if (x.ref != global) {
        zx_scan_record(p, ZX_SCAN_SAME, x.ref, global, zx_void());
      }
    } else {
      zx_scan_record(p, ZX_SCAN_WRITE, module, slot, x.v);
    }
  }
  for (unsigned i = 0; i < f->registers; i++) {
    if (used[i] && i != p->counter) {
      ZX_SCAN_CHECK(!v[i].kind && zx_scan_identical(v[i].v, p->frame->registers[i]));
    }
  }
  for (unsigned i = 0; i < f->registers && p->plan; i++) {
    if (used[i] && i != p->counter) {
      ZxValue a = p->frame->registers[i];
      if ((a.type == ZX_TABLE || a.type == ZX_FUNCTION || a.type == ZX_STRING) &&
          v[i].ref != i + 1) {
        p->plan = NULL;
        break;
      }
      zx_scan_record(p, ZX_SCAN_INPUT, i, 0, a);
    }
  }
  if (p->plan) {
    p->plan->count = p->terms;
    memcpy(p->plan->guards, p->guards, sizeof p->guards);
  }
  memcpy(p->input, used, f->registers);
  memcpy(p->written, defined, f->registers);
  return 1;
}

/* Follow forward edges only. The bounded call tree shares one collection of
   guards and a private overlay for global writes. At the backedge all live
   inputs except the counter, including written globals, must be unchanged. */
static int zx_scan_prove(ZxScanPath *p, ZxValue closure, ZxScanValue *args,
                         unsigned count, unsigned depth, ZxScanValue *result,
                         unsigned closure_ref) {
  unsigned id = closure.heap->function, pc = depth ? 0 : p->top;
  if (id >= p->r->program.function_count) {
    return 0;
  }
  const ZxFunction *f = &p->r->program.functions[id];
  ZX_SCAN_CHECK(f->code && !f->body && depth < ZX_SCAN_DEPTH &&
                p->r->depth + depth < 512 && f->registers <= ZX_TRACE_REGS &&
                f->result != ZX_RESULT_ASYNC);
  if (depth) {
    ZX_SCAN_CHECK(count >= f->arity && zx_untyped_signature(f) &&
                  f->locals <= UINT32_MAX - f->registers);
    unsigned slots = f->registers + f->locals;
    ZX_SCAN_CHECK(zx_scan_reserve_frame(p->space, depth, slots));
    zx_scan_record(p, ZX_SCAN_FRAME, depth, slots, zx_void());
  }

  if (p->plan && p->plan->depth < depth) {
    p->plan->depth = depth;
  }
  ZxScanValue v[ZX_TRACE_REGS] = {0};
  unsigned char used[ZX_TRACE_REGS] = {0}, defined[ZX_TRACE_REGS] = {0};
  if (!depth) {
    for (unsigned i = 0; i < f->registers; ++i) {
      v[i] = (ZxScanValue){p->frame->registers[i], ZX_SCAN_FIXED, i + 1};
    }
    v[p->counter] = (ZxScanValue){zx_number(p->first), ZX_SCAN_POSITION, 0};
  }
#define ZX_SCAN_READ(i) (used[(i)] |= !defined[(i)], v[(i)])
  for (; pc < (depth ? f->length : p->tail); ++pc) {
    ZX_SCAN_CHECK(++p->work <= ZX_SCAN_WORK);
    const ZxInstruction *ins = f->code + pc;
    const uint32_t *a = ins->args;
    if (ins->op == ZX_OP_LINE) {
      continue;
    }
    ZX_SCAN_CHECK(ins->count);
    unsigned dst = a[0];
    ZxScanValue out = {0}, x, y;
    if (ins->op == ZX_OP_JUMP) {
      ZX_SCAN_CHECK(dst > pc && dst < (depth ? f->length : p->tail + 1));
      pc = dst - 1;
      continue;
    }
    if (ins->op == ZX_OP_GLOBAL_SET) {
      ZX_SCAN_CHECK(a[2] < f->registers);
      x = ZX_SCAN_READ(a[2]);
      ZxValue *ptr = zx_global(p->r, a[0], a[1]);
      ZX_SCAN_CHECK(ptr && !x.kind);
      unsigned j = 0;
      while (j < p->writes && p->pending[j].slot != ptr) {
        j++;
      }
      ZX_SCAN_CHECK(j < ZX_SCAN_WRITES);
      if (j == p->writes) {
        p->writes++;
      }
      p->pending[j].slot = ptr;
      p->pending[j].current = x;
      p->pending[j].mod = a[0];
      p->pending[j].key = a[1];
      continue;
    }
    ZX_SCAN_CHECK(dst < f->registers);
    ZxTraceSources inputs_of = zx_trace_sources(ins);
    if (inputs_of.first <= ins->count) {
      for (unsigned j = inputs_of.first; j < ins->count; ++j) {
        ZX_SCAN_CHECK(a[j] < f->registers);
      }
    }
    switch (inputs_of.form) {
    case ZX_SOURCE_INTRINSIC:
      ZX_SCAN_CHECK(a[1] < ZX_BUILTIN_COUNT &&
                    p->r->builtins[a[1]].type == ZX_FUNCTION);
      out = (ZxScanValue){zx_number(a[1]), ZX_SCAN_INTRINSIC, 0};
      break;
    case ZX_SOURCE_SINGLE:
      x = ZX_SCAN_READ(a[2]);
      ZX_SCAN_CHECK(x.kind != ZX_SCAN_INTRINSIC &&
                    (x.v.type == ZX_BOOLEAN || x.v.type == ZX_NUMBER));
      if (a[1] == 2) {
        out = x;
        out.v.type = ZX_NUMBER;
      } else {
        ZX_SCAN_CHECK(!a[1] && !x.kind);
        out = zx_scan_fixed(zx_boolean(!zx_condition(x.v)));
      }
      break;
    case ZX_SOURCE_PAIR: {
      x = ZX_SCAN_READ(a[2]);
      y = ZX_SCAN_READ(a[3]);
      ZX_SCAN_CHECK(zx_scan_pair(p, a[1], x, y, &out));
      break;
    }
    default:
      switch (ins->op) {
      case ZX_OP_BRANCH:
        x = ZX_SCAN_READ(dst);
        ZX_SCAN_CHECK(!x.kind && (x.v.type == ZX_BOOLEAN || x.v.type == ZX_NUMBER));
        if (!zx_condition(x.v)) {
          ZX_SCAN_CHECK(a[1] > pc && a[1] < (depth ? f->length : p->tail + 1));
          pc = a[1] - 1;
        }
        continue;
      case ZX_OP_CLEAR:
        ZX_SCAN_CHECK(a[1] <= f->registers - dst);
        for (unsigned j = 0; j < a[1]; j++) {
          v[dst + j] = zx_scan_fixed(zx_void());
          defined[dst + j] = 1;
        }
        continue;
      case ZX_OP_ARGUMENT:
        ZX_SCAN_CHECK(depth && a[1] < count);
        out = args[a[1]];
        break;
      case ZX_OP_UNDEFINED:
        out = zx_scan_fixed(zx_void());
        break;
      case ZX_OP_NUMBER:
        out = zx_scan_fixed(zx_literal_number(a[1] | (uint64_t)a[2] << 32));
        break;
      case ZX_OP_STRING:
        ZX_SCAN_CHECK(a[1] < p->r->program.string_count);
        out = zx_scan_fixed(p->r->program.strings[a[1]]);
        out.ref = zx_scan_record(p, ZX_SCAN_LITERAL, 0, a[1], out.v);
        break;
      case ZX_OP_BOOLEAN:
        out = zx_scan_fixed(zx_boolean(a[1]));
        break;
      case ZX_OP_MOVE:
        out = ZX_SCAN_READ(a[1]);
        break;
      case ZX_OP_CAPTURE_GET:
        ZX_SCAN_CHECK(a[1] < closure.heap->length &&
                      closure.heap->items[a[1]].type == ZX_CELL);
        out = zx_scan_fixed(closure.heap->items[a[1]].heap->items[0]);
        out.ref = zx_scan_record(p, ZX_SCAN_CAPTURE, closure_ref, a[1], out.v);
        break;
      case ZX_OP_GLOBAL_GET: {
        ZxValue *ptr = zx_global(p->r, a[1], a[2]);
        ZX_SCAN_CHECK(ptr);
        unsigned j = 0;
        while (j < p->writes && p->pending[j].slot != ptr) {
          j++;
        }
        if (j < p->writes) {
          out = p->pending[j].current;
        } else {
          out = zx_scan_fixed(*ptr);
          out.ref = zx_scan_record(p, ZX_SCAN_GLOBAL, a[1], a[2], out.v);
        }
        break;
      }

      case ZX_OP_TYPED_UNBOX:
        out = ZX_SCAN_READ(a[2]);
        ZX_SCAN_CHECK(out.kind != ZX_SCAN_INTRINSIC && zx_unbox_matches(a[1], out.v));
        break;

      case ZX_OP_TYPED_CONVERT:
        x = ZX_SCAN_READ(a[4]);
        ZX_SCAN_CHECK(zx_scan_valid_word(x));
        ZX_SCAN_CHECK(((a[1] == 5 || a[1] == 6) && a[2] == ZX01_F64 &&
                       a[3] == ZX01_I32 && (a[1] != 5 || x.v.number <= INT32_MAX)) ||
                      (a[1] == 3 && a[2] == ZX01_I32 && a[3] == ZX01_F64));
        out = zx_scan_fixed(zx_typed_convert(a[1], a[2], a[3], x.v));
        break;
      case ZX_OP_I32:
        ZX_SCAN_CHECK(a[3] < f->registers && a[4] < f->registers);
        x = ZX_SCAN_READ(a[3]);
        y = ZX_SCAN_READ(a[4]);
        ZX_SCAN_CHECK(zx_scan_valid_word(x) && zx_scan_valid_word(y) &&
                      (a[1] == ZX01_COMPARE || a[1] == ZX01_LSHR || a[1] == ZX01_BAND));
        out = zx_scan_fixed(zx_i32(a[1], a[2], x.v, y.v));
        break;
      case ZX_OP_TYPED_SELECT:
        x = ZX_SCAN_READ(a[1]);
        ZX_SCAN_CHECK(!x.kind && x.v.type == ZX_BOOLEAN);
        out = ZX_SCAN_READ(a[zx_condition(x.v) ? 2 : 3]);
        break;

      case ZX_OP_CALL: {
        ZX_SCAN_CHECK(ins->count >= 2 && ins->count <= 10);
        unsigned n = ins->count - 2;
        ZxScanValue inputs[8] = {0};
        x = ZX_SCAN_READ(a[1]);
        for (unsigned i = 0; i < n; i++) {
          inputs[i] = ZX_SCAN_READ(a[i + 2]);
          ZX_SCAN_CHECK(inputs[i].kind != ZX_SCAN_INTRINSIC);
        }
        if (x.kind == ZX_SCAN_INTRINSIC) {
          ZX_SCAN_CHECK(zx_scan_intrinsic(p, (unsigned)x.v.number, inputs, n, &out));
        } else {
          ZX_SCAN_CHECK(!x.kind && x.v.type == ZX_FUNCTION &&
                        x.v.heap->builtin == ZX_HEAP_CLOSURE);
          if (!zx_scan_prove(p, x.v, inputs, n, depth + 1, &out, x.ref)) {
            return 0;
          }
        }
        break;
      }
      case ZX_OP_RETURN:
        ZX_SCAN_CHECK(depth);
        *result = ZX_SCAN_READ(dst);
        ZX_SCAN_CHECK((!result->kind &&
                       (result->v.type == ZX_VOID || result->v.type == ZX_BOOLEAN ||
                        result->v.type == ZX_NUMBER || result->v.type == ZX_TABLE ||
                        result->v.type == ZX_FUNCTION)) ||
                      result->kind == ZX_SCAN_ELEMENT);
        return 1;
      default:
        ZX_SCAN_CHECK(0);
      }
    }
    v[dst] = out;
    defined[dst] = 1;
  }
  ZX_SCAN_CHECK(!depth && p->compared && p->data && p->terms &&
                v[p->counter].kind == ZX_SCAN_NEXT);
  return zx_scan_invariants(p, f, v, used, defined);
#undef ZX_SCAN_CHECK
#undef ZX_SCAN_READ
}

/* A second path can cover another outcome only when both paths touch the
   same registers. Re-execute the last accepted iteration in the ordinary
   engine so every scratch value is correct at the first side exit. */
static int zx_scan_batch(ZxRuntime *r, ZxFrame *frame, unsigned top, unsigned tail,
                         ZxScanSite *site) {
  unsigned id = frame->closure.heap->function;
  if (id >= r->program.function_count) {
    return 0;
  }
  const ZxFunction *f = r->program.functions + id;
  if (!(f->code && tail > top + 2 && tail < f->length &&
        f->registers == frame->nregisters && f->registers <= ZX_TRACE_REGS &&
        r->frame == frame && r->heap_count <= r->next_collection &&
        (!r->next_collection_bytes || r->allocation_bytes < r->next_collection_bytes) &&
        f->code[tail - 1].op == ZX_OP_MOVE && f->code[tail].op == ZX_OP_JUMP &&
        f->code[tail].args[0] == top)) {
    return 0;
  }
  const ZxInstruction *increment = f->code + tail - 2;
  if (zx_trace_sources(increment).form != ZX_SOURCE_PAIR ||
      increment->args[1] != ZX_GUARD_ADD ||
      increment->args[0] != f->code[tail - 1].args[1]) {
    return 0;
  }
  unsigned i = f->code[tail - 1].args[0];
  if (i >= f->registers) {
    return 0;
  }
  ZxValue x = frame->registers[i];
  if (!(r->stack && x.type == ZX_NUMBER && x.number >= 1 && x.number <= UINT32_MAX &&
        x.number == (unsigned)x.number)) {
    return 0;
  }
  ZxScanPath p = {.space = {{r->stack, r->stack->capacity - r->stack->used}},
                  .r = r,
                  .frame = frame,
                  .top = top,
                  .tail = tail,
                  .counter = i,
                  .first = x.number,
                  .n = ZX_TRACE_BATCH};

  int hit = site && zx_scan_replay(&site->first, &p);
  ZxScanSite candidate;
  if (!hit) {
    candidate.first =
        (ZxScanPlan){.id = id, .top = top, .tail = tail, .limit = UINT32_MAX};
    p.plan = &candidate.first;
  }
  if (!hit && !zx_scan_prove(&p, frame->closure, NULL, 0, 0, NULL, ZX_SCAN_ROOT)) {
    return 0;
  }
  unsigned k = 0;
  const ZxValue *base = p.data->items + (size_t)p.first - 1;
  size_t avail = p.data->length - (size_t)p.first + 1;
  ZxScanPath second = {.space = {{r->stack, r->stack->capacity - r->stack->used}},
                       .r = r,
                       .frame = frame,
                       .top = top,
                       .tail = tail,
                       .counter = i,
                       .n = ZX_TRACE_BATCH};
  int both = 0;
  if (p.terms == 1) {
    k = zx_scan_run(p.guards, base, p.n < avail ? p.n : (unsigned)avail);
  }
  for (; k < p.n && k < avail && base[k].type == ZX_NUMBER; k++) {
    unsigned j = 0;
    for (; j < p.terms && zx_scan_predicate(&p.guards[j], base[k].number); j++) {
    }
    if (j == p.terms) {
      continue;
    }
    if (!both) {
      if (k >= ZX_SCAN_MIN) {
        break;
      }
      second.first = p.first + k;
      if (hit) {
        if (!zx_scan_replay(&site->second, &second) || second.data != p.data) {
          break;
        }
      } else {
        candidate.second =
            (ZxScanPlan){.id = id, .top = top, .tail = tail, .limit = UINT32_MAX};
        second.plan = &candidate.second;
        if (!zx_scan_prove(&second, frame->closure, NULL, 0, 0, NULL, ZX_SCAN_ROOT) ||
            second.data != p.data || memcmp(p.input, second.input, f->registers) ||
            memcmp(p.written, second.written, f->registers)) {
          break;
        }
      }
      both = 1;
      if (second.n + k < p.n) {
        p.n = second.n + k;
      }
    }
    for (j = 0;
         j < second.terms && zx_scan_predicate(&second.guards[j], base[k].number);
         j++) {
    }
    if (j < second.terms) {
      break;
    }
  }
  if (k < ZX_SCAN_MIN) {
    if (hit) {
      site->first.data = 0;
    }
    return 0;
  }
  if (!hit && p.plan && (!both || second.plan)) {
    if (!both) {
      candidate.second = (ZxScanPlan){0};
    }
    zx_trace_cache_store(r, id, top, tail, NULL, NULL, 0, 0, &candidate);
  }
  frame->registers[i].number += k - 1;
  return ZX_TRACE_REPLAY;
}

static int zx_trace_batch(ZxRuntime *r, ZxFrame *frame, unsigned top, unsigned tail) {
  const ZxFunction *fn = &r->program.functions[frame->closure.heap->function];
  if (fn->registers != frame->nregisters || fn->registers > ZX_TRACE_REGS ||
      tail - top >
          (fn->result == ZX_RESULT_PACK ? ZX_TRACE_LUA_SPAN : ZX_TRACE_STEPS)) {
    return 0;
  }
  unsigned function = frame->closure.heap->function;
  size_t count = sizeof r->trace_sites / sizeof *r->trace_sites;
  size_t first = zx_trace_slot(r, function, tail);
  ZxScanSite *scan = NULL;
  unsigned found = 0, dynamic = 0;
  for (size_t i = 0; i < count; ++i) {
    size_t slot = (first + i) % count;
    ZxTraceSite *site = r->trace_sites[slot];
    if (!zx_trace_site_matches(site, function, top, tail)) {
      continue;
    }
    if (site->is_scan) {
      scan = &site->scan;
      continue;
    }
    int result =
        zx_trace_run(r, &site->primary, frame, &site->other, site->fork, slot, NULL);
    if (result) {
      return result;
    }
    found = 1;
    dynamic |= site->primary.sampled || site->primary.forks ||
               site->primary.callee_count || site->primary.method_count;
  }
  /* Every profiled call must enter the actual callee. */
#if !defined(ZIRAN_NATIVE_COUNTS) && !defined(ZIRAN_GUEST_PROFILE)
#ifdef ZIRAN_POSIX_RUNNER
  if (!zx_execution_profile || zx_execution_profile->runtime != r)
#endif
  {
    if (zx_scan_batch(r, frame, top, tail, scan)) {
      return ZX_TRACE_REPLAY;
    }
  }
#else
  (void)scan;
  (void)zx_scan_batch;
#endif
  /* Instruction-only map plans need no rebuild after a receiver, method or
     alias guard misses. Sampled bounds and live call bindings can need a new
     variant, after all retained variants have passed their full entry guards. */
  if (found && !dynamic) {
    return 0;
  }
  ZxScalarTrace t, other;
  for (unsigned reverse = 0;; reverse = ~0u) {
    if (!zx_trace_plan(&t, &r->program, fn, top, tail, reverse, frame->registers)) {
      return 0;
    }
    unsigned fork = zx_trace_fork(&t, &other, &r->program, fn, top, tail, reverse);
    t.byte_source = zx_trace_byte_source(&t, fork);
    t.commit = zx_trace_can_commit(&t, fn, top);
    /* Replaying a completed iteration would repeat its memory mutation.
       A fork can also choose an arm with a different write. */
    if (!t.commit &&
        (t.memory_store || (fork != ZX_TRACE_STEPS && other.memory_store))) {
      return 0;
    }
    unsigned initial = 0;
    int result = zx_trace_run(r, &t, frame, &other, fork, SIZE_MAX, &initial);
    if (result) {
      zx_trace_cache_store(r, function, top, tail, &t, &other, fork, initial, NULL);
      return result;
    }
    if (reverse || !t.forks) {
      return 0;
    }
  }
}
#endif
