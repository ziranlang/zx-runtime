#ifndef ZIRAN_ZX_HEAP_H
#define ZIRAN_ZX_HEAP_H
#include "runtime.h"
#include "frontend.h"
#include <stdlib.h>
#include <string.h>

/* Widen an already validated ASCII span, including embedded zeros. */
void zx_copy_ascii(const char *src, size_t n, uint16_t *dst);

/* Values of ZxHeap.builtin that are not builtin function numbers. */
enum { ZX_HEAP_CLOSURE = -1, ZX_HEAP_NATIVE = -2, ZX_HEAP_BYTES = 1 };

/* Weak index shared by immutable text and byte strings. The hash only
   chooses a candidate. Check the representation, length and full contents
   on every hit. Collection clears all slots before reclaiming strings. */
enum { ZX_SHORT_TEXT_LIMIT = 32 };

static inline ZxHeap **zx_short_text_slot(ZxRuntime *r, const char *bytes,
                                          const uint16_t *units, size_t n) {
  unsigned hash = (unsigned)n;
  if (n) {
    hash = hash * 31 + (bytes ? (unsigned char)bytes[0] : units[0]);
    hash = hash * 31 + (bytes ? (unsigned char)bytes[n / 2] : units[n / 2]);
    hash = hash * 31 + (bytes ? (unsigned char)bytes[n - 1] : units[n - 1]);
  }
  /* Mix the high bits too. Case changes can cancel in the low bits. */
  uint32_t mixed = (uint32_t)hash * UINT32_C(2654435761);
  size_t slots = sizeof r->short_ascii / sizeof *r->short_ascii;
  return &r->short_ascii[((uint64_t)mixed * slots) >> 32];
}

/* A boxed local is stored only in the frame; captures receive a normal cell. */
enum { ZX_BOXED_LOCAL = -1 };

/* Include shared local cells while excluding scalar scratch tags, array
   holes and null. Never interpret the bits of a number as a GC pointer. */
static inline int zx_is_reference(ZxValue v) {
  return v.type == ZX_BOXED_LOCAL || (v.type >= ZX_STRING && v.type != ZX_NULL);
}

static inline ZxValue *zx_frame_register(ZxFrame *frame, uint32_t index) {
  if (index >= frame->nregisters) {
    zx_error("bad register");
  }
  return &frame->registers[index];
}

static inline ZxValue *zx_frame_local_slot(ZxFrame *frame, uint32_t index) {
  if (index >= frame->nlocals) {
    zx_error("bad local");
  }
  return &frame->locals[index];
}

static inline ZxValue *zx_frame_local(ZxFrame *frame, uint32_t index) {
  ZxValue *slot = zx_frame_local_slot(frame, index);
  return slot->type == ZX_BOXED_LOCAL ? slot->heap->items : slot;
}

/* A closure and its cells can outlive the frame that created them. Resolve
   the current cell on every access, including after a debug hook or yield. */
static inline ZxValue *zx_frame_capture(ZxFrame *frame, uint32_t index) {
  ZxHeap *closure = frame->closure.heap;
  if (index >= closure->length || closure->items[index].type != ZX_CELL) {
    zx_error("bad capture");
  }
  return closure->items[index].heap->items;
}

/* The start of every native call context. Emitted bodies read constants,
   module slots, captures and the source line through these fields in place,
   so the emitter mirrors this layout and asserts it. */
typedef struct ZxNativeContext {
  ZxFrame frame;
  const ZxValue *strings;
  const ZxModule *modules;
  const ZxTexts *texts;
  ZxRuntime *runtime;
} ZxNativeContext;

static inline ZxValue *zx_module_slot(ZxRuntime *r, uint32_t module, uint32_t slot) {
  if (module >= r->program.module_count || slot >= r->program.modules[module].slots) {
    zx_error("bad global");
  }
  return &r->program.modules[module].globals[slot];
}

/* These operations occur in the innermost loop of both execution engines.
   Keep ordinary numeric values in registers. Complex operators and coercions
   still use the runtime's shared implementation. */
static inline ZxValue zx_literal_number(uint64_t bits) {
  double number;
  memcpy(&number, &bits, sizeof number);
  return (ZxValue){ZX_NUMBER, .number = number};
}

static inline int zx_condition(ZxValue value) {
  return value.type == ZX_BOOLEAN ? value.number != 0 : zx_truth(value);
}

/* Identity, two numbers, two strings and two BigInts. Other operands are an
 * error: a language's conversions belong to the function an image names. */
ZxValue zx_binary_plain(ZxRuntime *, unsigned, ZxValue, ZxValue);

/* Whether an operation needs no function for these operands: two numbers,
 * identity, and joining or ordering two strings. */
static inline int zx_arith_direct(unsigned op, ZxValue a, ZxValue b) {
  return (a.type == ZX_NUMBER && b.type == ZX_NUMBER) || op == 6 || op == 7 ||
         (a.type == ZX_STRING && b.type == ZX_STRING &&
          (op == 0 || (op >= 8 && op <= 11)));
}

static inline ZxValue zx_eval_binary(ZxRuntime *r, unsigned op, ZxValue a, ZxValue b) {
  if (a.type == ZX_NUMBER && b.type == ZX_NUMBER) {
    double x = a.number, y = b.number;
    switch (op) {
    case 0:
      return (ZxValue){ZX_NUMBER, .number = x + y};
    case 1:
      return (ZxValue){ZX_NUMBER, .number = x - y};
    case 2:
      return (ZxValue){ZX_NUMBER, .number = x * y};
    case 3:
      return (ZxValue){ZX_NUMBER, .number = x / y};
    case 6:
      return (ZxValue){ZX_BOOLEAN, .number = x == y};
    case 7:
      return (ZxValue){ZX_BOOLEAN, .number = x != y};
    case 8:
      return (ZxValue){ZX_BOOLEAN, .number = x < y};
    case 9:
      return (ZxValue){ZX_BOOLEAN, .number = x <= y};
    case 10:
      return (ZxValue){ZX_BOOLEAN, .number = x > y};
    case 11:
      return (ZxValue){ZX_BOOLEAN, .number = x >= y};
    }
  }
  /* Values with different tags, and nothing at all, compare without their contents. */
  if ((op == 6 || op == 7) &&
      (a.type != b.type || a.type == ZX_VOID || a.type == ZX_NULL)) {
    return (ZxValue){ZX_BOOLEAN, .number = (a.type == b.type) == (op == 6)};
  }
  return zx_binary_plain(r, op, a, b);
}

/* Large live graphs can otherwise allow several more copies of their size
   in temporary values. On 32-bit hosts allow at most 32 MiB of fresh growth
   after sweeping. Bytes allocated during the sweep are already on the clock.
   Keep the arithmetic wide until the limit fits the host counter. */
static inline size_t zx_collection_budget(uint64_t live, size_t during_sweep,
                                          size_t maximum) {
  uint64_t budget = 1024 * 1024 + 4 * live;
  if (maximum <= UINT32_MAX) {
    uint64_t ceiling = (uint64_t)during_sweep + 32 * 1024 * 1024;
    if (budget > ceiling) {
      budget = ceiling;
    }
  }
  return budget > maximum ? maximum : (size_t)budget;
}

/* Generated code checks the same two heap limits at every allocation site.
 * Keep a single copy of that check in compact native builds. */
#ifdef ZIRAN_COMPACT_NATIVE
static __attribute__((noinline, unused)) void zx_heap_safepoint(ZxRuntime *r) {
#else
static inline void zx_heap_safepoint(ZxRuntime *r) {
#endif
  if (r->heap_count > r->next_collection ||
      (r->next_collection_bytes && r->allocation_bytes >= r->next_collection_bytes)) {
    zx_collect_step(r);
  }
}

static inline uint64_t zx_string_hash(const ZxHeap *string) {
  uint64_t hash = 1469598103934665603ull;
  for (size_t i = 0; i < string->length; i++) {
    hash = (hash ^ string->text[i]) * 1099511628211ull;
  }
  return hash;
}

/* Strings are immutable. Cache low hash bits, never a bucket position, so
   tables, object properties and collections can share the same result. */
static inline uint32_t zx_property_hash(ZxHeap *key) {
  if (!key->property_hash) {
    key->property_hash = (uint32_t)zx_string_hash(key);
  }
  return key->property_hash;
}

/* Temporary argument vectors must survive callbacks, GC and fiber switches. */
typedef struct {
  ZxStackChunk *stack;
  size_t used;
  ZxRoots roots;
} ZxScratch;

static inline ZxValue *zx_scratch_begin(ZxRuntime *r, ZxScratch *scope, size_t n) {
  scope->stack = r->stack;
  scope->used = r->stack ? r->stack->used : 0;
  ZxValue *values = zx_stack_values(r, n);
  scope->roots = (ZxRoots){r->roots, values, n};
  r->roots = &scope->roots;
  return values;
}

static inline void zx_scratch_end(ZxRuntime *r, ZxScratch *scope) {
  r->roots = scope->roots.parent;
  r->stack = scope->stack ? scope->stack : r->stack_base;
  r->stack->used = scope->used;
}

/* Grow an array or record while preserving its initialized prefix. */
void zx_reserve_values(ZxRuntime *, ZxHeap *, size_t needed);
void zx_object_clear_index(ZxHeap *);
ZxValue zx_heap_value(ZxRuntime *, int type, size_t length);
ZxValue zx_native_call(ZxRuntime *, ZxValue function, const ZxValue *args,
                       size_t count);
ZxValue zx_native_method_call(ZxRuntime *, ZxValue function, const ZxValue *args,
                              size_t count);
int zx_native_has_receiver(void);
/* What a public function wrapper holds, or NULL for other functions: its closure, how
   that takes the receiver, and how it takes the arguments after the named ones. */
const ZxValue *zx_wrapped_function(ZxRuntime *, ZxValue function);
void zx_native_set_receiver(int);
ZxValue zx_userdata_get(ZxRuntime *, ZxValue userdata, ZxValue key);
void zx_natives_mark(ZxRuntime *, void (*mark)(ZxValue));
void zx_natives_dispose(ZxRuntime *);
int zx_native_name(const uint16_t *text, size_t length);
void zx_raise_message(const char *message);
void zx_raise_runtime(ZxRuntime *);
/* The caller has validated the builtin ID and materialized its function. */
ZxValue zx_call_builtin(ZxRuntime *, unsigned, const ZxValue *, size_t);

/* In ZxTexts.methods, from this bit on one for each kind of numeric array: its length
   comes from the runner's own getter. */
enum { ZX_VIEW_LENGTH = 1 << 9 };

/* Whether the length of a numeric array is FIXED_WORDS, whatever a program did. */
static inline int zx_view_length_fixed(const ZxRuntime *r, const ZxHeap *view) {
  const ZxViewSpan *span = view->data;
  return view->fixed_words && (r->texts.methods & ZX_VIEW_LENGTH << span->kind) &&
         !*span->detached && view->items[1].type == ZX_VOID &&
         view->items[2].type == ZX_VOID;
}

/* A signature whose every parameter accepts any value (tag 255) needs no
   argument checks: the shared untyped entry below then builds exactly the
   frame zx_native_frame would, without its parameter loop or the by-value
   frame copy. Growth, overflow and argument-count failures still take the
   checked entry from inside the untyped path. */
static inline int zx_untyped_signature(const ZxFunction *f) {
  for (uint32_t i = 0; i < f->arity; i++) {
    if (f->parameters[i] != 255) {
      return 0;
    }
  }
  return 1;
}

/* Compiled code stores a value's tag and payload separately. Read them the
   same way: one wide load over two recent narrower stores stalls. */
static inline ZxValue zx_read_value(const ZxValue *value) {
  ZxValue copy;
  copy.type = value->type;
  copy.word = value->word;
  return copy;
}

/* Clear every byte, including the payload of each void slot. */
static inline void zx_clear_values(ZxValue *values, size_t count) {
#if defined(__OPTIMIZE_SIZE__) && defined(__GNUC__) && !defined(__clang__) &&          \
    defined(__SSE2__) && (defined(__i386__) || defined(__x86_64__))
  /* Size builds can emit repeated string operations for each four-slot block.
     Keep the compiler's unrolled stores in speed builds and for constant clears. */
  if (sizeof *values == 16 && !__builtin_constant_p(count)) {
    if (count) {
      __asm__ volatile("pxor %%xmm0, %%xmm0\n"
                       "1: movdqu %%xmm0, (%0)\n\t"
                       "add $16, %0\n\tdec %1\n\tjnz 1b"
                       : "+&r"(values), "+&r"(count)
                       :
                       : "xmm0", "memory", "cc");
    }
    return;
  }
#endif
#if defined(__clang__) && defined(__x86_64__) && !defined(__OPTIMIZE_SIZE__)
  /* Clang lowers the block and tail loops to separate memset calls. */
  if (count) {
    memset(values, 0, count * sizeof *values);
  }
  return;
#endif
#if defined(__ANDROID__) && defined(__ARM_NEON)
  _Static_assert(sizeof(ZxValue) == 16 && ZX_VOID == 0, "zeroed register layout");
  if (count >= 4) {
    size_t blocks = count / 4;
    count %= 4;
#ifdef __aarch64__
    __asm__ volatile("movi v0.16b, #0\n"
                     "1: stp q0, q0, [%0], #32\n\t"
                     "stp q0, q0, [%0], #32\n\t"
                     "subs %1, %1, #1\n\tb.ne 1b"
                     : "+&r"(values), "+&r"(blocks)
                     :
                     : "v0", "cc", "memory");
#else
    __asm__ volatile("veor q0, q0, q0\n\tveor q1, q1, q1\n"
                     "1: vst1.8 {d0-d3}, [%0]!\n\t"
                     "vst1.8 {d0-d3}, [%0]!\n\t"
                     "subs %1, %1, #1\n\tbne 1b"
                     : "+&r"(values), "+&r"(blocks)
                     :
                     : "q0", "q1", "cc", "memory");
#endif
  }
#else
  for (; count >= 4; count -= 4, values += 4) {
    memset(values, 0, 4 * sizeof *values);
  }
#endif
  for (; count; count--, values++) {
    memset(values, 0, sizeof *values);
  }
}

/* A function can wait for a result only when each C function between it and the bottom
   of its task has nothing left to do. An instruction that ends with a call says so just
   before it, and the called C function takes the word at once. It gives the word on to
   a call that is the last thing it does itself. */
static inline ZxRuntime *zx_last_call(ZxRuntime *r) {
#ifdef ZX_RESUMABLE
  r->last_call = 1;
#endif
  return r;
}

static inline int zx_was_last(ZxRuntime *r) {
#ifdef ZX_RESUMABLE
  int last = r->last_call;
  r->last_call = 0;
  return last;
#else
  (void)r;
  return 0;
#endif
}

/* Gives the word of a last call on after the function that took it did other things. */
static inline ZxRuntime *zx_pass_last(ZxRuntime *r, int last) {
  return last ? zx_last_call(r) : r;
}

#ifdef ZX_RESUMABLE
/* Room for BYTES on the value stack, where a frame outlives the C function that runs
   it. STACK and USED tell where the stack ended before. */
static inline void *zx_stack_record(ZxRuntime *r, size_t bytes, ZxStackChunk **stack,
                                    size_t *used) {
  if (!r->stack) {
    zx_stack_values(r, 0);
  }
  *stack = r->stack;
  *used = r->stack->used;
  return zx_stack_values(r, (bytes + sizeof(ZxValue) - 1) / sizeof(ZxValue));
}

static inline void zx_frame_begin(ZxRuntime *r, ZxFrame *frame, const ZxValue *args,
                                  size_t argc) {
  frame->at = NULL;
  frame->plan = NULL;
  frame->args = args;
  frame->argc = argc;
  frame->top = r->stack->values + r->stack->used;
  frame->copied.type = ZX_VOID;
  frame->entered = (unsigned char)zx_was_last(r);
  frame->waited = 0;
  frame->hosted = 0;
}
#endif

/* Arguments here are already checked or accepted by an untyped signature. The compiler
   passes its compact register count here, while direct execution uses the full set. A
   frame that needs a new chunk or a diagnostic goes through the checked entry point
   before changing the current stack or call depth. */
#if defined(ZIRAN_AOT) && defined(__clang__) && defined(__x86_64__) &&                 \
    !defined(__OPTIMIZE_SIZE__)
/* Keep the frame dimensions in the caller instead of passing three stack arguments. */
__attribute__((always_inline))
#endif
static inline void
zx_enter_untyped(ZxRuntime *r, ZxFrame *frame, ZxValue closure, const ZxValue *args,
                 size_t argc, uint32_t registers, uint32_t locals, uint32_t arity) {
  ZxStackChunk *caller = r->stack, *stack = caller;
  size_t slots = (size_t)registers + locals, used = stack ? stack->used : 0;
  size_t start = used;
  if (stack && slots > stack->capacity - used) {
    /* A call that crosses into the retained next chunk costs no more than one
       that does not. Only a missing or undersized chunk needs an allocation. */
    stack = stack->next;
    start = 0;
  }
  if (!stack || slots > stack->capacity || r->depth >= ZX_CALL_DEPTH || argc < arity ||
      !zx_stack_fits(r, frame)) {
    *frame = zx_native_frame(r, closure, args, argc, registers);
    return;
  }
  r->depth++;
  ZxValue *values = stack->values + start;
  /* Store each field. A compound literal zeroes the whole record first, and
     compilers do that with a slow block clear. zx_debug_enter sets the rest. */
  frame->parent = r->frame;
  frame->closure = closure;
  frame->registers = values;
  frame->locals = values + registers;
  frame->nregisters = registers;
  frame->nlocals = locals;
  frame->line = 0;
  frame->stack = caller;
  frame->stack_used = used;
  frame->native = 0;
  stack->used = start + slots;
  r->stack = stack;
#ifdef ZX_RESUMABLE
  zx_frame_begin(r, frame, args, argc);
#endif
  /* Locals follow the registers. Clear only the slots outside the arguments. */
  if (arity) {
    for (uint32_t i = 0; i < arity; i++) {
      frame->locals[i] = zx_read_value(args + i);
    }
    zx_clear_values(values, registers);
    zx_clear_values(frame->locals + arity, locals - arity);
  } else {
    zx_clear_values(values, slots);
  }
  /* Frame setup cannot raise. Install the diagnostic runtime before debug hooks,
     once the frame inputs no longer need to survive the call. */
  zx_raise_runtime(r);
  zx_debug_enter(r, frame, &r->program.functions[closure.heap->function]);
}

static inline int zx_parameter_matches(unsigned char tag, const ZxValue *arg) {
  return tag == 255 || arg->type == tag ||
         (tag == ZX_OBJECT && arg->type == ZX_USERDATA);
}

/* Validate the caller's values before reusing the in-place frame path. Keep
   errors on the ordinary entry so depth, arity and type diagnostics retain
   their order, including when the stack needs to grow. */
static inline void zx_enter_checked(ZxRuntime *r, ZxFrame *frame, ZxValue closure,
                                    const ZxValue *args, size_t argc,
                                    const ZxFunction *fn) {
  if (argc >= fn->arity) {
    for (uint32_t i = 0; i < fn->arity; i++) {
      if (!zx_parameter_matches(fn->parameters[i], args + i)) {
        *frame = zx_native_frame(r, closure, args, argc, fn->registers);
        return;
      }
    }
  }
  zx_enter_untyped(r, frame, closure, args, argc, fn->registers, fn->locals, fn->arity);
}

/* Entries of each function, and the form its repeated runs use. The runtime roots
 * any borrowed direct closure in its direct_functions array. */
typedef struct ZxSteps ZxSteps;
typedef struct ZxWords ZxWords;

/* A host that can compile functions while a program runs sets this. The loop calls
 * it from time to time as long as some function stays busy. */
extern void (*zx_steps_busy)(ZxRuntime *);
/* How much a function has done in its repeated form. */
double zx_steps_work(const ZxRuntime *, uint32_t function);
/* Whether this run has entered the function, other than in a compiled form. */
int zx_steps_entered(const ZxRuntime *, uint32_t function);
/* Later calls of the function enter COMPILED. Active calls finish as they are. */
void zx_steps_replace(ZxRuntime *, uint32_t function,
                      ZxValue (*compiled)(ZxRuntime *, ZxValue, const ZxValue *,
                                          size_t));

#ifdef ZX_LIVE_CODE
/* A host that translates functions while they run, as in a browser, provides these
 * two. A busy function is being called. */
void zx_live_busy(ZxRuntime *, uint32_t function);
/* A busy function is in the loop that begins at instruction ENTRY. A host that
 * finishes the call returns the register of its result, any other -1. */
int zx_live_loop(ZxRuntime *, ZxFrame *, uint32_t function, uint32_t entry,
                 const ZxValue *args, size_t argc);
/* Runs a call the host has begun from instruction PC to its end. The frame stays the
 * host's, who leaves it. */
ZxValue zx_interpret_rest(ZxRuntime *, ZxFrame *, uint32_t pc, const ZxValue *args,
                          size_t argc);
#endif
#ifdef ZX_RESUMABLE
#ifdef ZX_LIVE_CODE
/* The callee that FUNCTION has waited for is done, and FRAME goes on at instruction
 * ENTRY. A host that runs the call to its end leaves the frame and returns 1. */
int zx_live_on(ZxRuntime *, ZxFrame *, uint32_t function, uint32_t entry,
               ZxValue *result);
#endif
ZxValue zx_interpret_on(ZxRuntime *, ZxFrame *, ZxValue);
#endif

typedef struct {
  ZxWords *words; /* The form without tags, which calls prefer. */
  ZxSteps *steps;
  ZxInstruction *tidied; /* Instructions the steps point at, unless the original. */
  ZxSteps *replaced;     /* Steps of calls that began before compiled code came. */
  ZxWords *replaced_words;
  uint32_t entries;
} ZxStepSite;

struct ZxStepTable {
  uint32_t count;
  /* Machine code of this runtime's functions, and what gives it back to the host. */
  void *code;
  void (*release)(void *);
  /* Whether the host keeps code between launches, and the code it kept. */
  int keeps;
  const void *kept;
  int (*restore_body)(ZxRuntime *, uint32_t);
  ZxStepSite sites[];
};

/* Runs a function that nothing has decoded with the code that the host kept. Returns
   zero, before any effect, when there is none. */
int zx_kept_call(ZxRuntime *, ZxValue closure, const ZxValue *args, size_t argc,
                 ZxValue *result);

static inline void zx_steps_dispose(ZxRuntime *r) {
  for (uint32_t i = 0; r->steps && i < r->steps->count; i++) {
    free(r->steps->sites[i].steps);
    free(r->steps->sites[i].tidied);
    free(r->steps->sites[i].replaced);
    free(r->steps->sites[i].words);
    free(r->steps->sites[i].replaced_words);
  }
  if (r->steps && r->steps->release) {
    r->steps->release(r->steps->code);
  }
  free(r->steps);
  r->steps = NULL;
}

void zx_report_error(const char *message);

void zx_async_mark(ZxRuntime *, void (*mark)(ZxValue));
size_t zx_encode_utf8(const ZxHeap *string, char *out);
#endif
