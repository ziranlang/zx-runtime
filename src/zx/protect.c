#include "heap.h"
#include "image.h"
#include "memory.h"
#include "opcodes.h"
#include "typed.h"
#ifdef ZIRAN_POSIX_RUNNER
#include "execution_profile.h"
#endif
#include <setjmp.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

/* Protected calls catch runtime errors and thrown values. The runtime state
   that calls push (frames, depth, value stack and roots) is restored to the
   point of the protected call before the error is returned. */

typedef struct ZxProtection ZxProtection;

/* What a protected call gives back to the code after it. */
typedef struct {
  ZxFrame *frame;
  unsigned native;
  int receiver;
  uint32_t memory_stack;
  ZxStackChunk *stack;
  size_t used;
} ZxPlace;

struct ZxProtection {
  ZxProtection *parent;
  jmp_buf jump;
  ZxValue handler;
  void (*failed)(ZxRuntime *, ZxValue); /* Sees an error before its frames go. */
  int extended; /* A handler in this chain got its extra calls. */
  int decoding;
  ZxPlace place;
#ifdef ZX_RESUMABLE
  const ZxRest *rest; /* All that is left to do after the call, if that is known. */
#endif
};

enum { HANDLER_CALLS = 32, HANDLER_STACK = 64 * 1024 };

typedef struct {
  ZxValue value;
  char *message;
  int has_value;
} ZxPendingError;

static _Thread_local ZxProtection *protection;
static _Thread_local ZxPendingError pending;
static _Thread_local ZxRuntime *current;

/* Losing a diagnostic is a failure, never a replacement exception. */
static const char *pending_message(void) {
  if (!pending.message) {
    fputs("ziran: RuntimeErrorStateUnavailable: no pending exception diagnostic\n",
          stderr);
    zx_exit(1);
  }
  return pending.message;
}

void zx_raise_runtime(ZxRuntime *r) {
  current = r;
}

static void locate(char *out, size_t size, const char *message) {
  char where[512];
  if (zx_location(current, 0, where, sizeof where)) {
    snprintf(out, size, "%s %s", where, message);
  } else {
    snprintf(out, size, "%s", message);
  }
}

/* The explicitly supplied handler runs before failing frames unwind.
   The engine calls it with one unchanged exception value. */
static _Noreturn void handle(ZxValue error) {
  ZxProtection *target = protection;
  (void)zx_was_last(current);
  ZxValue handler = target->handler;
  target->handler = zx_void();
  /* Close to the depth limit the handler still gets calls of its own, and the
     stack for them. A chain of protected calls gets them once, so handlers
     cannot nest without end. */
  int deep = current->depth > ZX_CALL_DEPTH - HANDLER_CALLS;
  if (!target->extended && (deep || !zx_stack_spare(current, HANDLER_STACK))) {
    target->extended = 1;
    current->depth = deep ? ZX_CALL_DEPTH - HANDLER_CALLS : current->depth;
    current->stack_extra = HANDLER_STACK;
    current->stack_room = 0;
  }
  ZxValue live[] = {handler, error};
  ZxRoots roots = {current->roots, live, 2};
  current->roots = &roots;
  pending.value = zx_call_values(current, live[0], &live[1], 1);
  pending.has_value = 1;
  longjmp(target->jump, 1);
}

void zx_raise_message(const char *message) {
  if (!protection) {
    return;
  }
  /* Concurrent image readers keep diagnostics in thread-local pending. Only
     the enclosing guest call records a trace when the error reaches it. */
  if (current && !protection->decoding) {
    zx_trace_note(current, zx_void());
  }
  char located[2048];
  locate(located, sizeof located, message);
  if (protection->handler.type == ZX_FUNCTION && current) {
    handle(zx_bridge_string(current, located, strlen(located)));
  }
  free(pending.message);
  size_t length = strlen(located) + 1;
  pending.message = malloc(length);
  if (!pending.message) {
    fputs("ziran: RuntimeErrorStorageUnavailable: cannot store exception diagnostic\n",
          stderr);
    zx_exit(1);
  }
  memcpy(pending.message, located, length);
  pending.has_value = 0;
  longjmp(protection->jump, 1);
}

#ifdef __ANDROID__
/* One entry a line. The log cuts entries at about 4 KB, so longer lines take several,
   split between characters. */
void zx_log_bytes(int stream, const char *bytes, size_t length) {
  static const int levels[] = {ANDROID_LOG_INFO, ANDROID_LOG_ERROR, ANDROID_LOG_WARN};

  static _Thread_local struct {
    char text[4000];
    size_t used;
  } lines[3], *line;

  line = &lines[stream - 1];
  for (size_t i = 0; i < length; i++) {
    int ends = bytes[i] == '\n', starts = ((unsigned char)bytes[i] & 0xc0) != 0x80;
    if (ends || (starts && line->used + 4 >= sizeof line->text)) {
      line->text[line->used] = 0;
      line->used = 0;
      __android_log_write(levels[stream - 1], "Ziran", line->text);
    }
    if (!ends && line->used + 1 < sizeof line->text) {
      line->text[line->used++] = bytes[i];
    }
  }
}
#endif

static void report(const char *message, int with_location, const ZxTrace *trace) {
  char located[2048];
  if (with_location) {
    locate(located, sizeof located, message);
  } else {
    snprintf(located, sizeof located, "%s", message);
  }
#ifdef __ANDROID__
  __android_log_write(ANDROID_LOG_ERROR, "Ziran", located);
#endif
  fprintf(stderr, "ziran: %s\n", located);
  if (trace) {
    zx_report_trace(current, trace);
  } else {
    zx_report_traceback(current);
  }
}

void zx_report_error(const char *message) {
  report(message, 1, NULL);
}

/* A declared read met a value that violates its declaration. Name the read
   (its field or index, from the register the unbox consumed), the value's
   real type and the declared type, with the module, line and function. Zero
   cost until an unbox fails; a caught error leaks nothing here. */
void zx_report_unbox(ZxRuntime *r, ZxFrame *frame, const ZxInstruction *code,
                     uint32_t pc, unsigned type, uint32_t source, ZxValue value) {
  current = r;
  static const char *const names[] = {"undefined", "number",   "boolean",  "string",
                                      "array",     "object",   "function", "null",
                                      "cell",      "userdata", "table",    "promise"};
  const char *actual =
      value.type == ZX_WORD ? "integer"
      : value.type >= 0 && value.type < (int)(sizeof names / sizeof *names)
          ? names[value.type]
          : "value";
  char field[112];
  field[0] = 0;
  if (code && frame) {
    for (uint32_t j = pc; j-- > 0 && pc - j <= 8;) {
      const ZxInstruction *op = &code[j];
      if (op->op == ZX_OP_GET && op->count >= 3 && op->args[0] == source) {
        ZxValue key = *zx_frame_register(frame, op->args[2]);
        if (key.type == ZX_STRING) {
          char *text = zx_to_utf8(r, key);
          snprintf(field, sizeof field, "%s", text);
          free(text);
        } else if (key.type == ZX_NUMBER) {
          snprintf(field, sizeof field, "[%g]", key.number);
        }
        break;
      }
    }
  }
  char head[256], where[128];
  head[0] = 0;
  if (frame && frame->closure.type == ZX_FUNCTION &&
      frame->closure.heap->builtin == ZX_HEAP_CLOSURE) {
    ZxFunction *f = &r->program.functions[frame->closure.heap->function];
    char *module =
        zx_to_utf8(r, r->program.strings[r->program.modules[f->module].source]);
    char *name = zx_to_utf8(r, r->program.strings[f->name]);
    if (frame->line) {
      snprintf(head, sizeof head, "%s:%u: in %s: ", module, frame->line, name);
    } else {
      snprintf(head, sizeof head, "%s: in %s: ", module, name);
    }
    free(module);
    free(name);
  }
  if (field[0]) {
    snprintf(where, sizeof where, "%s is a %s", field, actual);
  } else {
    snprintf(where, sizeof where, "%s value", actual);
  }
  zx_error("unbox type mismatch: %s%s, declared %s", head, where,
           type == ZX01_BOOL ? "boolean" : "number");
}

static const char *value_kind(ZxValue value) {
  switch (value.type) {
  case ZX_VOID:
    return "undefined";
  case ZX_NULL:
    return "null";
  case ZX_BOOLEAN:
    return "boolean";
  case ZX_ARRAY:
    return "array";
  case ZX_FUNCTION:
    return "function";
  default:
    return "object";
  }
}

/* One per language in a program is usual. */
enum { MOST_DESCRIBERS = 64 };

void zx_error_text_add(ZxRuntime *r, ZxValue fn) {
  ZxHeap *known = r->describers.type == ZX_ARRAY ? r->describers.heap : NULL;
  size_t count = known ? known->length : 0;
  ZxValue all[MOST_DESCRIBERS];
  for (size_t i = 0; i < count; i++) {
    all[i] = known->items[i];
    if (all[i].heap == fn.heap) {
      return;
    }
  }
  if (count == MOST_DESCRIBERS) {
    zx_error("too many functions that describe errors");
  }
  all[count++] = fn;
  r->describers = zx_array(r, all, count);
}

/* The program's own words for ERROR, or void. They cannot fail: an error on the way
   counts as no answer, and one that nothing catches meanwhile is not described. */
static ZxValue described(ZxRuntime *r, ZxValue error) {
  ZxValue describers = r->describers, text = zx_void();
  if (describers.type == ZX_VOID || r->trapped) {
    return text;
  }
  ZxValue live[] = {describers, error};
  ZxRoots roots = {r->roots, live, 2};
  r->roots = &roots;
  r->describers = zx_void();
  for (uint32_t i = 0; i < describers.heap->length; i++) {
    if (zx_reserved_call(r, describers.heap->items[i], &error, 1, &text) &&
        text.type == ZX_STRING) {
      break;
    }
    text = zx_void();
  }
  r->describers = describers;
  r->roots = roots.parent;
  return text;
}

ZxValue zx_error_words(ZxRuntime *r, ZxValue error) {
  ZxValue words = described(r, error);
  if (words.type == ZX_STRING) {
    return words;
  }
  if (error.type == ZX_NUMBER ||
      (error.type == ZX_OBJECT && ZX_ERROR_CONSTRUCTOR(error.heap->builtin))) {
    return zx_text(r, error);
  }
  return error;
}

static void report_uncaught(ZxRuntime *r, ZxValue error, const ZxTrace *trace) {
  error = zx_error_words(r, error);
  if (error.type == ZX_STRING) {
    char *text = zx_to_utf8(r, error);
    report(text, 0, trace);
    free(text);
    return;
  }
  char text[64];
  snprintf(text, sizeof text, "uncaught %s value", value_kind(error));
  report(text, 0, trace);
}

void zx_report_lost(ZxRuntime *r, ZxValue error, const ZxTrace *trace, int ends) {
  if (ends && protection) {
    zx_throw(r, error); /* The host has its own way to end a program. */
  }
  ZxRuntime *saved = current;
  current = r;
  /* Describing the error can run code that notes other traces. */
  ZxTrace kept = trace ? *trace : (ZxTrace){0};
  report_uncaught(r, error, kept.count ? &kept : NULL);
  if (ends) {
    zx_exit(1);
  }
  current = saved;
}

_Noreturn void zx_throw(ZxRuntime *r, ZxValue error) {
  if (!protection) {
    current = r;
    const ZxTrace *first = zx_trace_of(r, error);
    ZxTrace kept = first ? *first : (ZxTrace){0};
    report_uncaught(r, error, first ? &kept : NULL);
    zx_exit(1);
  }
  zx_trace_note(r, error);
  if (protection->failed) {
    protection->failed(r, error);
  }
  if (protection->handler.type == ZX_FUNCTION) {
    current = r;
    handle(error);
  }
  pending.value = error;
  pending.has_value = 1;
  longjmp(protection->jump, 1);
}

/* A trapped program keeps this depth, so the call paths need no extra test:
   each one already refuses a depth past its limit. */
enum { TRAPPED_DEPTH = 1 << 30 };

static void keep_message(const char *located) {
  size_t length = strlen(located) + 1;
  char *copy = malloc(length);
  if (!copy) {
    fputs("ziran: RuntimeErrorStorageUnavailable: cannot store exception diagnostic\n",
          stderr);
    zx_exit(1);
  }
  memcpy(copy, located, length);
  free(pending.message);
  pending.message = copy;
  pending.has_value = 0;
}

_Noreturn void zx_trap(ZxRuntime *r, const char *message) {
  char located[2048];
  current = r;
  r->trapped = 1;
  locate(located, sizeof located, message);
  keep_message(located);
  zx_trap_continue(r);
}

_Noreturn void zx_trap_continue(ZxRuntime *r) {
  current = r;
  if (pending.has_value || !pending.message) {
    keep_message("the program has trapped");
  }
  if (!protection) {
    report(pending.message, 0, NULL);
    zx_exit(1);
  }
  longjmp(protection->jump, 1);
}

_Noreturn void zx_memory_trap(ZxMemory *memory) {
  ZxRuntime *r = (ZxRuntime *)(void *)((char *)memory - offsetof(ZxRuntime, memory));
  zx_trap(r, memory->refused ? "trap: the system refused the address space of C memory"
                             : "trap: memory access out of range");
}

_Noreturn void zx_memory_stack_error(ZxMemory *memory) {
  ZxRuntime *r = (ZxRuntime *)(void *)((char *)memory - offsetof(ZxRuntime, memory));
  zx_throw_error(r, ZX_BUILTIN_RANGE_ERROR,
                 "stack overflow (C frames exceed the shadow stack)");
}

/* What calls leave free, for the C code that the last one can reach. */
enum { STACK_RESERVE = 256 * 1024 };

int zx_stack_between(ZxRuntime *r, uintptr_t low, uintptr_t high) {
  if (high <= low) {
    high = UINTPTR_MAX;
  } else {
    size_t reserve = (high - low) / 4;
    reserve = reserve < STACK_RESERVE ? reserve : STACK_RESERVE;
    low += reserve - (r->stack_extra < reserve / 2 ? r->stack_extra : reserve / 2);
  }
  r->stack_floor = low;
  r->stack_room = high - low;
  return zx_stack_end() > low;
}

#ifdef __wasm__
/* The linker gives the bounds of the only stack that no fiber brings. */
void zx_context_stack(uintptr_t *low, uintptr_t *high) {
  extern char __stack_low[], __stack_high[];
  *low = (uintptr_t)__stack_low;
  *high = (uintptr_t)__stack_high;
}

#ifdef ZX_NO_ASYNC
int zx_stack_measure(ZxRuntime *r) {
  uintptr_t low, high;
  zx_context_stack(&low, &high);
  return zx_stack_between(r, low, high);
}
#endif
#endif

_Noreturn void zx_depth_error(ZxRuntime *r) {
  if (r->trapped) {
    zx_trap_continue(r);
  }
  static const char message[] = "stack overflow (function call depth exceeded)";
  /* Making the error can read a property that runs program code. A call from
     there is one level deeper and gets the text alone. */
  if (r->depth > ZX_CALL_DEPTH + 1) {
    zx_error(message);
  }
  r->depth = ZX_CALL_DEPTH + 1;
  zx_throw_error(r, ZX_BUILTIN_RANGE_ERROR, message);
}

void *zx_protection_swap(void *next) {
  ZxProtection *previous = protection;
  protection = next;
  return previous;
}

static int protected_call(ZxRuntime *, ZxValue, const ZxValue *, size_t, ZxValue, int,
                          void (*)(ZxRuntime *, ZxValue), const ZxRest *, ZxValue *);

int zx_protected_call(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t count,
                      ZxValue *result) {
  return protected_call(r, fn, args, count, zx_void(), 0, NULL, NULL, result);
}

int zx_protected_rest(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t count,
                      ZxValue handler, ZxRest *rest, ZxValue *result) {
  return protected_call(r, fn, args, count, handler, 0, NULL, rest, result);
}

/* Close to the limits the call still gets calls and stack of its own, as a handler
   does. Only for code that cannot come back here without end. */
int zx_reserved_call(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t count,
                     ZxValue *result) {
  unsigned depth = r->depth;
  size_t extra = r->stack_extra;
  if (depth > ZX_CALL_DEPTH - HANDLER_CALLS) {
    r->depth = ZX_CALL_DEPTH - HANDLER_CALLS;
  }
  if (extra < HANDLER_STACK && !zx_stack_spare(r, HANDLER_STACK)) {
    r->stack_extra = HANDLER_STACK;
    r->stack_room = 0;
  }
  int done = protected_call(r, fn, args, count, zx_void(), 0, NULL, NULL, result);
  if (r->stack_extra != extra) {
    r->stack_extra = extra;
    r->stack_room = 0;
  }
  if (!r->trapped) {
    r->depth = depth;
  }
  return done;
}

/* A guest that called back into the program hosting it can end that program.
   Its host code must not continue when the guest's own call returns. */
static void below_trapped(ZxRuntime *below, const ZxRuntime *r) {
  if (below && below != r && below->trapped && below->frame) {
    zx_trap_continue(below);
  }
}

static ZxPlace place_now(ZxRuntime *r) {
  ZxPlace place = {.frame = r->frame,
                   .native = r->frame ? r->frame->native : 0,
                   .receiver = zx_native_has_receiver(),
                   .memory_stack = r->memory.stack,
                   .stack = r->stack,
                   .used = r->stack ? r->stack->used : 0};
  return place;
}

static void place_back(ZxRuntime *r, const ZxPlace *place) {
  r->frame = place->frame;
  if (place->frame) {
    place->frame->native = place->native;
  }
  zx_memory_stack_restore(&r->memory, place->memory_stack);
  r->stack = place->stack;
  if (place->stack) {
    place->stack->used = place->used;
  }
  zx_native_set_receiver(place->receiver);
}

/* The error that was caught last. */
static ZxValue caught(ZxRuntime *r) {
  if (pending.has_value) {
    ZxValue value = pending.value;
    pending.value = zx_void();
    return value;
  }
  const char *message = pending_message();
  ZxValue value = zx_bridge_string(r, message, strlen(message));
  if (!r->trapped) { /* A fiber's resumer reports the same trap. */
    free(pending.message);
    pending.message = NULL;
    r->thrown = value; /* The text has the place that the message was given. */
  }
  return value;
}

static int protected_call(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t count,
                          ZxValue handler, int body,
                          void (*failed)(ZxRuntime *, ZxValue), const ZxRest *rest,
                          ZxValue *result) {
  int last = zx_was_last(r);
  if (r->trapped) {
    const char *message = "the program has trapped";
    *result = zx_bridge_string(r, message, strlen(message));
    return 0;
  }
  ZxProtection *saved_protection = protection;
  ZxProtection frame = {.parent = saved_protection,
                        .handler = handler,
                        .failed = failed,
                        .extended = saved_protection && saved_protection->extended,
                        .place = place_now(r)};
#ifdef ZX_RESUMABLE
  frame.rest = last ? rest : NULL;
#else
  (void)rest;
#endif
  unsigned saved_depth = r->depth;
  size_t saved_extra = r->stack_extra;
  ZxRoots *saved_roots = r->roots;
  ZxValue live[] = {fn, handler};
  ZxRoots live_roots = {saved_roots, live, 2};
  ZxRoots argument_roots = {&live_roots, (ZxValue *)args, count};
  r->roots = &argument_roots;
  ZxRuntime *saved_current = current;
  current = r;
  protection = &frame;
#ifdef ZIRAN_POSIX_RUNNER
  uint32_t saved_span = zx_module_trace(r) ? zx_module_trace(r)->active : 0;
#endif
#if defined(__wasm__) && !defined(__wasm_exception_handling__)
  /* The call goes through JavaScript here and takes the stack of two. */
  r->depth += r->depth < ZX_CALL_DEPTH;
#endif
  if (!setjmp(frame.jump)) {
    if (last && rest) {
      zx_last_call(r);
    }
    *result = body == 1   ? zx_closure_body_call(r, fn, args, count)
              : body == 2 ? zx_call_values(r, fn, args, count)
                          : zx_bridge_call(r, fn, args, count);
    r->depth = saved_depth;
    r->roots = saved_roots;
    protection = saved_protection;
    current = saved_current;
    below_trapped(saved_current, r);
    return 1;
  }
  protection = saved_protection;
  current = saved_current;
#ifdef ZIRAN_POSIX_RUNNER
  zx_module_unwind(zx_module_trace(r), saved_span);
#endif
  r->depth = saved_depth;
  if (r->stack_extra != saved_extra) {
    r->stack_extra = saved_extra;
    r->stack_room = 0;
  }
  place_back(r, &frame.place);
  r->roots = saved_roots;
  if (r->trapped) {
    /* Only the host's own call reports a trap; guest calls in between do not. */
    if (frame.place.frame) {
      zx_trap_continue(r);
    }
    r->depth = TRAPPED_DEPTH;
  }
  below_trapped(saved_current, r);
  *result = caught(r);
  return 0;
}

#ifdef ZX_RESUMABLE
#include "waiting.h"
#endif

int zx_protected_call_handler(ZxRuntime *r, ZxValue fn, const ZxValue *args,
                              size_t count, ZxValue handler, ZxValue *result) {
  return protected_call(r, fn, args, count, handler, 2, NULL, NULL, result);
}

/* Protects a raw closure-body call; async task bodies start here so their
   result byte does not route the call back through the promise gate. */
int zx_protected_body_call(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t count,
                           void (*failed)(ZxRuntime *, ZxValue), ZxValue *result) {
  return protected_call(r, fn, args, count, zx_void(), 1, failed, NULL, result);
}

typedef enum { LOAD_EAGER, LOAD_TRUSTED, LOAD_BORROWED } LoadMode;

/* Validate every body before guest initialization, including cold paths.
   Keep only the resident header and initializers. No frame can observe the
   temporary decoded body or its private bindings during this pass. */
static void check_borrowed(ZxRuntime *r, const unsigned char *bytes, size_t size) {
  zx_load_resident(r, bytes, size, NULL);
  for (uint32_t i = 0; i < r->program.function_count; i++) {
    ZxFunction *f = &r->program.functions[i];
    if (!f->body) {
      continue;
    }
    ZxFunction header = *f;
    int valid = zx_protected_lazy_decode(r, i);
    free(f->code);
    free(f->code_lines);
    free(f->types);
    free(f->debug_scope);
    free(f->debug_info);
    *f = header;
    if (!valid) {
      zx_reraise();
    }
  }
}

static int protected_load(ZxRuntime *r, const unsigned char *bytes, size_t size,
                          char *message, size_t message_size, LoadMode mode) {
  ZxProtection frame = {.parent = protection, .handler = zx_void()};
  ZxRuntime *saved_current = current;
  current = r;
  protection = &frame;
#ifdef ZIRAN_POSIX_RUNNER
  uint32_t saved_span = zx_module_trace(r) ? zx_module_trace(r)->active : 0;
#endif
  if (!setjmp(frame.jump)) {
    if (mode == LOAD_BORROWED) {
      check_borrowed(r, bytes, size);
    } else if (mode == LOAD_TRUSTED) {
      /* An installed application whose artifact digest matched install.json:
         the checks were paid at install, never at every launch. */
      zx_load_resident_trusted(r, bytes, size, NULL);
    } else {
      zx_load(r, bytes, size);
    }
    protection = frame.parent;
    current = saved_current;
    return 1;
  }
  protection = frame.parent;
#ifdef ZIRAN_POSIX_RUNNER
  zx_module_unwind(zx_module_trace(r), saved_span);
#endif
  current = saved_current;
  if (message_size) {
    snprintf(message, message_size, "%s", pending_message());
  }
  free(pending.message);
  pending.message = NULL;
  pending.has_value = 0;
  pending.value = zx_void();
  return 0;
}

int zx_protected_load(ZxRuntime *r, const unsigned char *bytes, size_t size,
                      char *message, size_t message_size) {
  return protected_load(r, bytes, size, message, message_size, LOAD_EAGER);
}

int zx_protected_load_borrowed(ZxRuntime *r, const unsigned char *bytes, size_t size,
                               char *message, size_t message_size) {
  return protected_load(r, bytes, size, message, message_size, LOAD_BORROWED);
}

/* Trusted resident load: BYTES must stay valid for the runtime's lifetime
   (see zx_load_resident_trusted). */
int zx_protected_load_trusted(ZxRuntime *r, const unsigned char *bytes, size_t size,
                              char *message, size_t message_size) {
  return protected_load(r, bytes, size, message, message_size, LOAD_TRUSTED);
}

/* Keep the caller's decode context alive across an error so it can release
   scratch before re-raising. The pending message stays for zx_reraise. */
int zx_protected_image_decode(ZxRuntime *r, void (*decode)(void *), void *state) {
  ZxProtection frame = {.parent = protection, .handler = zx_void(), .decoding = 1};
  ZxRuntime *saved_current = current;
  current = r;
  protection = &frame;
  if (!setjmp(frame.jump)) {
    decode(state);
    protection = frame.parent;
    current = saved_current;
    return 1;
  }
  protection = frame.parent;
  current = saved_current;
  return 0;
}

typedef struct {
  ZxRuntime *runtime;
  uint32_t index;
} LazyDecode;

static void decode_lazy(void *state) {
  LazyDecode *decode = state;
  zx_decode_function(decode->runtime, decode->index);
}

int zx_protected_lazy_decode(ZxRuntime *r, uint32_t index) {
  LazyDecode decode = {r, index};
  return zx_protected_image_decode(r, decode_lazy, &decode);
}

/* Re-raises the message of the most recent caught error through the caller's
   own protection, or reports and exits when none is armed. */
void zx_reraise(void) {
  const char *message = pending_message();
  if (!protection) {
    zx_report_error(message);
    zx_exit(1);
  }
  zx_raise_message(message);
}
