#ifndef ZIRAN_ZX_TRACE_FIELDS_H
#define ZIRAN_ZX_TRACE_FIELDS_H
#include "guarded.h"
#include <math.h>

/* Invariant lookups are checked at entry. Neither a proxy nor a replacement
   function can run inside a batch. */
enum {
  ZX_TRACE_CAP = 0,
  ZX_TRACE_GLOBAL = 254,
  ZX_TRACE_TEXT = 255,
  ZX_TRACE_BINDINGS = 24
};

enum { ZX_TRACE_LEN = 43, ZX_TRACE_ITEM };

enum { ZX_FIELD_MAP, ZX_FIELD_OBJECT, ZX_FIELD_GET, ZX_FIELD_DEFAULT };

/* Resolve once per batch. A field slot cannot move while the loop has
   no allocations, structural edits or user calls. Reject aliases across
   different paths so each scalar has exactly one backing address. */
static inline int zx_trace_field(ZxValue **extra, unsigned id, ZxValue obj, ZxValue key,
                                 unsigned kind, ZxValue *missing) {
  if (key.type != ZX_STRING) {
    return 0;
  }
  ZxValue *slot;
  if (kind == ZX_FIELD_OBJECT) {
    slot = zx_plain_field(obj, key);
  } else {
    if ((kind == ZX_FIELD_GET || kind == ZX_FIELD_DEFAULT) &&
        (zx_collection_kind(obj) != ZX_BUILTIN_MAP ||
         obj.heap->items[2].type != ZX_VOID)) {
      return 0;
    }
    slot = zx_map_slot(obj, key);
    if (slot) {
      zx_map_written(obj.heap);
    } else if (kind == ZX_FIELD_DEFAULT) {
      slot = missing;
    }
  }
  if (!slot || slot->type != ZX_NUMBER) {
    return 0;
  }
  for (unsigned i = 0; i < id; ++i) {
    if (extra[i] == slot) {
      return 0;
    }
  }
  extra[id] = slot;
  return 1;
}

static inline int zx_trace_length(const ZxHeap *h, double *out) {
  return zx_dense_length((ZxValue){h->type, .heap = (ZxHeap *)h}, out);
}

/* One numeric store at the end of a pure iteration is visible to all
   aliases on the next iteration. Restore just the final completed store
   when the VM resumes at that iteration's inputs. No allocation, callback
   or other observer can intervene while the undo record is live. */
typedef struct {
  ZxValue *slot;
  double previous;
  ZxHeap *appended;
} ZxTraceWrite;

static inline int zx_trace_store(ZxHeap *h, double key, double value,
                                 ZxTraceWrite *undo) {
  ZxValue *slot;
  if (h->type == ZX_USERDATA) {
    int inserted = 0;
    slot = zx_map_number(h, key, &inserted);
    if (inserted) {
      slot->number = value;
      *undo = (ZxTraceWrite){.appended = h};
      return 1;
    }
  } else {
    slot = zx_guard_element(h, key);
  }
  if (!slot || slot->type != ZX_NUMBER) {
    return 0;
  }
  *undo = (ZxTraceWrite){slot, slot->number, NULL};
  slot->number = value;
  return 1;
}

/* A dynamic dictionary key is borrowed from a dense iterator or an indexed
   read. No allocation, callback or structural change can invalidate it before
   the final write. Missing text keys are inserted by the ordinary operation.
 */
static inline const ZxValue *zx_trace_subscript(const ZxHeap *h, ZxValue key) {
  if (key.type == ZX_NUMBER) {
    return h->type == ZX_USERDATA ? zx_map_number(h, key.number, NULL)
                                  : zx_guard_element(h, key.number);
  }
  if (key.type == ZX_STRING && h->type == ZX_USERDATA) {
    return zx_map_slot((ZxValue){ZX_USERDATA, .heap = (ZxHeap *)h}, key);
  }
  return NULL;
}

static inline const ZxValue *zx_trace_key_at(const ZxHeap *h, ZxValue key) {
  const ZxValue *v = zx_trace_subscript(h, key);
  return v && (v->type == ZX_STRING || v->type == ZX_NUMBER) ? v : NULL;
}

static inline int zx_trace_index(const ZxHeap *h, ZxValue key, double *out) {
  const ZxValue *v = zx_trace_subscript(h, key);
  if (!v || v->type != ZX_NUMBER) {
    return 0;
  }
  *out = v->number;
  return 1;
}

/* A direct-mapped cache repeatedly evicts both keys of a colliding pair.
   Keep the first few identities in each set for this batch and reuse the
   last entry for new inputs. Empty entries always follow occupied ones. */
enum { ZX_TRACE_WAYS = 4, ZX_TRACE_MAP_SLOTS = 32 };

static inline unsigned zx_trace_set(uintptr_t id, unsigned shift, unsigned slots) {
  return ZX_TRACE_WAYS * (((id >> 4) ^ (id >> shift)) & (slots / ZX_TRACE_WAYS - 1));
}

/* A batch cannot call user code or relocate map entries. Cache only successful
   lookups by identity, and read the current value even after an aliased write.
   Equal strings with different identities still use the normal key comparison. */
typedef struct {
  const ZxHeap *map, *key;
  ZxValue *slot;
} ZxTraceMapSlot;

static inline ZxValue *zx_trace_map_slot(const ZxHeap *h, ZxValue key,
                                         ZxTraceMapSlot *slots) {
  ZxValue map = {ZX_USERDATA, .heap = (ZxHeap *)h};
  if (!slots || key.type != ZX_STRING) {
    return zx_map_slot(map, key);
  }
  ZxTraceMapSlot *entry =
      slots + zx_trace_set((uintptr_t)key.heap, 8, ZX_TRACE_MAP_SLOTS);
  for (unsigned i = 0;; ++i, ++entry) {
    if (entry->key == key.heap && entry->map == h) {
      return entry->slot;
    }
    if (!entry->key || i + 1 == ZX_TRACE_WAYS) {
      break;
    }
  }
  ZxValue *slot = zx_map_slot(map, key);
  if (slot) {
    *entry = (ZxTraceMapSlot){h, key.heap, slot};
  }
  return slot;
}

static inline int zx_trace_get(const ZxHeap *h, ZxValue key, int optional,
                               uint64_t bits, double *out, ZxTraceMapSlot *slots) {
  if (h->type != ZX_USERDATA || h->items[2].type != ZX_VOID) {
    return 0;
  }
  const ZxValue *slot = zx_trace_map_slot(h, key, slots);
  if (!slot) {
    *out = zx_scalar_constant(bits);
    return optional;
  }
  if (slot->type != ZX_NUMBER) {
    return 0;
  }
  *out = slot->number;
  return 1;
}

static inline int zx_trace_key_store(ZxHeap *h, ZxValue key, double value,
                                     ZxTraceWrite *undo, ZxTraceMapSlot *slots) {
  if (key.type == ZX_NUMBER) {
    return zx_trace_store(h, key.number, value, undo);
  }
  if (h->type != ZX_USERDATA) {
    return 0;
  }
  ZxValue *slot = zx_trace_map_slot(h, key, slots);
  if (!slot || slot->type != ZX_NUMBER) {
    return 0;
  }
  *undo = (ZxTraceWrite){slot, slot->number, NULL};
  slot->number = value;
  return 1;
}

static inline void zx_trace_restore(ZxTraceWrite undo) {
  if (undo.appended) {
    ZxHeap *h = undo.appended;
    if (h->type == ZX_USERDATA) {
      zx_map_undo_insert(h);
    } else {
      h->items[--h->length] = (ZxValue){0};
    }
  } else if (undo.slot) {
    undo.slot->number = undo.previous;
  }
}

typedef struct {
  unsigned source, key;
  /* ZX_TRACE_GLOBAL only: the module slot the path value loaded. */
  uint32_t module, slot;
} ZxTraceBinding;

static inline int zx_trace_bindings(ZxRuntime *r, ZxFrame *frame,
                                    const ZxTraceBinding *path, unsigned count) {
  if (count > ZX_TRACE_BINDINGS) {
    return 0;
  }
  for (unsigned i = 1; i <= count; ++i) {
    const ZxTraceBinding *b = path + i - 1;
    if (b->source == ZX_TRACE_CAP) {
      ZxHeap *closure = frame->closure.heap;
      if (b->key >= closure->length || closure->items[b->key].type != ZX_CELL) {
        return 0;
      }
    } else if (b->source == ZX_TRACE_GLOBAL) {
      ZxValue *g = zx_global(r, b->module, b->slot);
      if (!g) {
        return 0;
      }
    } else if (b->source == ZX_TRACE_TEXT) {
      if (b->key >= r->program.string_count) {
        return 0;
      }
    } else {
      return 0;
    }
  }
  return 1;
}
#endif
