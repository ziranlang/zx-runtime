#include "context.h"
#include "heap.h"
#include "memory.h"
#ifdef ZIRAN_POSIX_RUNNER
#include "execution_profile.h"
#endif

/* How many fibers can run inside each other. Every one has a stack of its own,
   so endless recursion would take memory until none is left. The stacks of 32-bit
   programs share one small address space. */
#if UINTPTR_MAX > UINT32_MAX
enum { ZX_FIBER_NESTING = 10000 };
#else
enum { ZX_FIBER_NESTING = 512 };
#endif

enum { STACK_GUARD = 1 << 14 };

/* Only the pages that calls touch take memory. A 64-bit address space has room to
   give every fiber as much as a main program usually has. */
#ifndef ZX_FIBER_STACK_BYTES
#if UINTPTR_MAX > UINT32_MAX
#define ZX_FIBER_STACK_BYTES (8u << 20)
#else
#define ZX_FIBER_STACK_BYTES (2u << 20)
#endif
#endif

#if ZX_FIBER_STACK_BYTES < 65536
#error "ZX_FIBER_STACK_BYTES must include space for the stack guard and execution"
#endif

void *zx_protection_swap(void *next);

static void swap_execution(ZxRuntime *r, ZxFiber *fiber) {
  ZxFrame *frame = r->frame;
  ZxStackChunk *stack = r->stack, *base = r->stack_base;
  ZxRoots *roots = r->roots;
  unsigned depth = r->depth;
#ifndef ZX_RESUMABLE /* Else both share the C stack. */
  uintptr_t stack_floor = r->stack_floor;
  size_t stack_room = r->stack_room, stack_extra = r->stack_extra;
  r->stack_floor = fiber->stack_floor;
  r->stack_room = fiber->stack_room;
  r->stack_extra = fiber->stack_extra;
  fiber->stack_floor = stack_floor;
  fiber->stack_room = stack_room;
  fiber->stack_extra = stack_extra;
#endif
  ZxMemory *m = &r->memory;
  uint32_t memory_stack = m->stack, memory_limit = m->stack_limit;
  uint32_t memory_bytes = m->stack_bytes;
  r->frame = fiber->frame;
  r->stack = fiber->stack;
  r->stack_base = fiber->base;
  r->roots = fiber->roots;
  r->depth = fiber->depth;
  m->stack = fiber->memory_stack;
  m->stack_limit = fiber->memory_limit;
  m->stack_bytes = fiber->memory_bytes;
  fiber->frame = frame;
  fiber->stack = stack;
  fiber->base = base;
  fiber->roots = roots;
  fiber->depth = depth;
  fiber->memory_stack = memory_stack;
  fiber->memory_limit = memory_limit;
  fiber->memory_bytes = memory_bytes;
  fiber->protection = zx_protection_swap(fiber->protection);
#ifdef ZIRAN_POSIX_RUNNER
  ZxModuleTrace *trace = zx_module_trace(r);
  if (trace) {
    fiber->profile_span = zx_module_switch(trace, fiber->profile_span);
  }
#endif
}

#ifndef ZX_RESUMABLE
struct ZxThreadCall {
  void (*function)(void *);
  void *argument;
};

#endif

static _Thread_local ZxFiber *running;

void zx_call_on_thread_stack(void (*function)(void *), void *argument);

int zx_stack_measure(ZxRuntime *r) {
  uintptr_t low = 0, high = 0;
#ifndef ZX_RESUMABLE
  if (running && running->context.stack) {
    low = (uintptr_t)running->context.stack + STACK_GUARD;
    high = (uintptr_t)running->context.stack + ZX_FIBER_STACK_BYTES;
  }
#endif
  if (!high) {
    zx_context_stack(&low, &high);
  }
  return zx_stack_between(r, low, high);
}

#include "roots.h"

/* A fiber that shares the C stack of its caller takes as much of it as so many calls,
   and does not begin without room for some more. */
enum { FIBER_DEPTH = 1, FIBER_CALLS = 32 };

/* Call before starting or resuming a fiber, while nothing has changed yet. */
void zx_fiber_check_nesting(ZxRuntime *r) {
  int deep = running && running->nesting >= ZX_FIBER_NESTING;
#ifdef ZX_RESUMABLE
  /* Its calls count as calls of the running code, and it needs some of its own. */
  deep = deep || r->depth + FIBER_CALLS > ZX_CALL_DEPTH;
#endif
  if (deep) {
    zx_depth_error(r);
  }
}

int zx_fiber_is_running(const ZxFiber *fiber) {
  return running == fiber;
}

#ifdef ZX_RESUMABLE
void zx_fiber_enter(ZxRuntime *r, ZxFiber *fiber) {
  unsigned depth = r->depth;
  if (!fiber->memory) {
    fiber->memory = &r->memory;
    fiber->memory_bytes = ZX_MEMORY_FIBER_STACK;
  }
  fiber->nesting = running ? running->nesting + 1 : 1;
  fiber->outer = running;
  swap_execution(r, fiber);
  r->depth = depth + FIBER_DEPTH;
  running = fiber;
}

void zx_fiber_exit(ZxRuntime *r, ZxFiber *fiber) {
  running = fiber->outer;
  swap_execution(r, fiber);
}

void zx_call_on_thread_stack(void (*function)(void *), void *argument) {
  function(argument);
}
#else
void zx_fiber_resume(ZxRuntime *r, ZxFiber *fiber, void (*entry)(void)) {
  if (!fiber->context.saved) {
    zx_context_create(&fiber->context, ZX_FIBER_STACK_BYTES, STACK_GUARD, entry);
    if (!fiber->memory) {
      fiber->memory = &r->memory;
      fiber->memory_bytes = ZX_MEMORY_FIBER_STACK;
    }
    fiber->next = r->fibers;
    fiber->link = &r->fibers;
    if (fiber->next) {
      fiber->next->link = &fiber->next;
    }
    r->fibers = fiber;
  }
  ZxFiber *parent = running;
  fiber->outer = parent;
  fiber->nesting = parent ? parent->nesting + 1 : 1;
  swap_execution(r, fiber);
  running = fiber;
  zx_context_switch(&fiber->caller, fiber->context.saved);
  while (fiber->thread_call) {
    ZxThreadCall *call = fiber->thread_call;
    running = parent;
    zx_call_on_thread_stack(call->function, call->argument);
    running = fiber;
    fiber->thread_call = NULL;
    zx_context_switch(&fiber->caller, fiber->context.saved);
  }
  running = parent;
  swap_execution(r, fiber);
}

/* Hosts such as Android's Java runtime reject calls made on a fiber stack.
   Run the function on the thread's own stack, then continue the fiber. */
void zx_call_on_thread_stack(void (*function)(void *), void *argument) {
  ZxFiber *fiber = running;
  if (!fiber) {
    function(argument);
    return;
  }
  ZxThreadCall call = {function, argument};
  fiber->thread_call = &call;
  zx_context_switch(&fiber->context.saved, fiber->caller);
}

void zx_fiber_yield(ZxFiber *fiber) {
  zx_context_switch(&fiber->context.saved, fiber->caller);
}
#endif

void zx_fiber_mark(const ZxFiber *fiber, void (*mark)(ZxValue)) {
  for (ZxFrame *frame = fiber->frame; frame; frame = frame->parent) {
    mark(frame->closure);
    for (uint32_t i = 0; i < frame->nlocals; i++) {
      mark(frame->locals[i]);
    }
    for (uint32_t i = 0; i < frame->nregisters; i++) {
      mark(frame->registers[i]);
    }
#ifdef ZX_RESUMABLE
    mark(frame->copied);
#endif
  }
#ifdef ZX_RESUMABLE
  zx_fiber_waiting_mark(fiber, mark);
#endif
  for (ZxRoots *roots = fiber->roots; roots; roots = roots->parent) {
    for (size_t i = 0; i < roots->count; i++) {
      mark(roots->values[i]);
    }
  }
}

void zx_fiber_move(ZxFiber *to, ZxFiber *from) {
  *to = *from;
  *from = (ZxFiber){0};
  if (to->link) {
    *to->link = to;
    if (to->next) {
      to->next->link = &to->next;
    }
  }
}

void zx_fiber_dispose(ZxFiber *fiber) {
  if (fiber->memory_limit) {
    zx_memory_stack_free(fiber->memory, fiber->memory_limit);
  }
#ifdef ZX_RESUMABLE
  zx_fiber_waiting_free(fiber);
#else
  zx_context_dispose(&fiber->context, ZX_FIBER_STACK_BYTES);
  zx_context_dispose_caller(fiber->caller);
#endif
  zx_stack_dispose(fiber->base);
  if (fiber->link) {
    *fiber->link = fiber->next;
    if (fiber->next) {
      fiber->next->link = fiber->link;
    }
  }
  *fiber = (ZxFiber){0};
}

/* Fibers as values ----------------------------------------------------------
   FIBER_NEW and the other fiber builtins run a function on its own ZxFiber
   stack, as async functions do, but its resumer drives it directly: a resume
   runs the fiber until it yields or finishes, and one value crosses each
   way. While a fiber runs, its ZxFiber holds the resumer's execution, so the
   running fibers are collector roots. */

enum { FIBER_SUSPENDED, FIBER_RUNNING, FIBER_NORMAL, FIBER_DEAD };

enum { FIBER_YIELDED, FIBER_RETURNED, FIBER_RAISED };

typedef struct ValueFiber {
  ZxFiber fiber;
  ZxRuntime *runtime;
  /* The fiber itself, its body, and the value crossing at a switch. */
  ZxValue self, function, transfer;
  /* The fiber that resumed this one, or NULL for the thread's execution. */
  struct ValueFiber *resumer;
  int state, outcome, started;
  uint32_t number; /* See zx_memory_fiber. */
} ValueFiber;

static _Thread_local ValueFiber *value_current;

static void value_fiber_release(ValueFiber *f) {
  if (f->number && f->runtime->numbered) {
    struct ZxNumberedFiber *entry = &f->runtime->numbered[f->number - 1];
    entry->fiber = NULL;
    entry->next = f->runtime->numbered_free;
    f->runtime->numbered_free = f->number;
    f->number = 0;
  }
  if (f->started || f->fiber.memory_limit) {
    zx_fiber_dispose(&f->fiber);
    f->started = 0;
  }
}

static void value_fiber_finalize(void *data) {
  ValueFiber *f = data;
  value_fiber_release(f);
  free(f);
}

static void value_fiber_trace(void *data, void (*mark)(ZxValue)) {
  ValueFiber *f = data;
  mark(f->function);
  mark(f->transfer);
  if (f->started) {
    zx_fiber_mark(&f->fiber, mark);
  }
}

static const ZxClass value_fiber_class = {"fiber", value_fiber_finalize,
                                          value_fiber_trace, NULL};

static ValueFiber *value_fiber_of(ZxValue value) {
  if (value.type != ZX_USERDATA || value.heap->userdata_class != &value_fiber_class) {
    zx_error("a fiber is required");
  }
  return value.heap->data;
}

/* Only linear offsets are visible to the image. A newly created fiber can
   reserve its shadow stack before any code runs on it. */
ZxValue zx_fiber_value_stack(ZxRuntime *r, ZxValue fiber, ZxValue bytes) {
  if (bytes.type != ZX_NUMBER || !(bytes.number >= 0 && bytes.number <= UINT32_MAX) ||
      (uint32_t)bytes.number != bytes.number) {
    zx_error("invalid stack size");
  }
  uint32_t limit, size;
  if (fiber.type == ZX_VOID && !bytes.number) {
    zx_memory_stack_start(&r->memory);
    limit = r->memory.stack_limit;
    size = r->memory.stack_bytes ? r->memory.stack_bytes : ZX_MEMORY_STACK;
  } else {
    ValueFiber *f = value_fiber_of(fiber);
    ZxFiber *stack = &f->fiber;
    if (f->state != FIBER_SUSPENDED || f->started || stack->memory || !bytes.number) {
      zx_error("stack reservation requires a new fiber and a positive size");
    }
    uint64_t total = (((uint64_t)bytes.number + 15) & ~UINT64_C(15)) + ZX_MEMORY_RED;
    uint32_t block = total <= UINT32_MAX ? zx_memory_alloc(&r->memory, total) : 0;
    if (!block) {
      ZxValue empty[] = {zx_number(0), zx_number(0), zx_number(0)};
      return zx_array(r, empty, 3);
    }
    stack->memory = &r->memory;
    stack->memory_bytes = size = (uint32_t)total;
    stack->memory_limit = limit = block + ZX_MEMORY_RED;
    stack->memory_stack = block + size;
  }
  ZxValue bounds[] = {zx_number(limit), zx_number(size - ZX_MEMORY_RED),
                      zx_number(ZX_MEMORY_RED)};
  return zx_array(r, bounds, 3);
}

ZxValue zx_fiber_value_new(ZxRuntime *r, ZxValue function) {
  if (function.type != ZX_FUNCTION) {
    zx_error("a fiber runs a function");
  }
  ValueFiber *f = calloc(1, sizeof *f);
  if (!f) {
    zx_error("out of memory");
  }
  f->runtime = r;
  f->function = function;
  f->transfer = zx_void();
  f->state = FIBER_SUSPENDED;
  ZxValue roots[] = {function};
  ZxRoots rooted = {r->roots, roots, 1};
  r->roots = &rooted;
  f->self = zx_userdata(r, &value_fiber_class, f, zx_void());
  r->roots = rooted.parent;
  return f->self;
}

static void value_fiber_end(ValueFiber *f, int ok, ZxValue result) {
  f->transfer = result;
  f->outcome = ok ? FIBER_RETURNED : FIBER_RAISED;
  f->state = FIBER_DEAD;
}

#ifdef ZX_RESUMABLE
/* The first run calls the body. Each later one hands it what its yield returns. */
static void value_fiber_run(ZxRuntime *r, ValueFiber *f) {
  zx_fiber_enter(r, &f->fiber);
  ZxValue value = f->transfer;
  int how;
  if (f->fiber.started) {
    f->transfer = zx_void();
    how = zx_fiber_go(r, &f->fiber, 1, NULL, &value);
  } else {
    how = zx_fiber_start(r, &f->fiber, f->function, &f->transfer, 1, 0, NULL, &value);
  }
  if (how != ZX_FIBER_WAITS && !r->trapped) {
    value_fiber_end(f, how == ZX_FIBER_RETURNED, value);
  }
  zx_fiber_exit(r, &f->fiber);
}
#else
/* Runs on the fiber's stack: the body once, then the outcome to the resumer.
   A finished fiber is never resumed again, and its stack is released. */
static void value_fiber_entry(void) {
  for (;;) {
    ValueFiber *f = value_current;
    ZxValue argument = f->transfer, result;
    f->transfer = zx_void();
    int ok = zx_protected_call(f->runtime, f->function, &argument, 1, &result);
    if (f->runtime->trapped) {
      zx_fiber_yield(&f->fiber); /* The resumer continues the trap. */
    }
    value_fiber_end(f, ok, result);
    zx_fiber_yield(&f->fiber);
  }
}

static void value_fiber_run(ZxRuntime *r, ValueFiber *f) {
  zx_fiber_resume(r, &f->fiber, value_fiber_entry);
}
#endif

/* Runs F until it yields, returns or raises. */
static void value_fiber_switch(ZxRuntime *r, ValueFiber *f, ZxValue value) {
  if (f->state != FIBER_SUSPENDED) {
    zx_error("only a suspended fiber can be resumed");
  }
  zx_fiber_check_nesting(r);
  ValueFiber *resumer = value_current;
  if (resumer) {
    resumer->state = FIBER_NORMAL;
  }
  f->resumer = resumer;
  f->transfer = value;
  f->state = FIBER_RUNNING;
  f->started = 1;
  value_current = f;
  value_fiber_run(r, f);
  value_current = resumer;
  if (resumer) {
    resumer->state = FIBER_RUNNING;
  }
  f->resumer = NULL;
  if (r->trapped) {
    zx_trap_continue(r);
  }
}

ZxValue zx_fiber_value_resume(ZxRuntime *r, ZxValue fiber, ZxValue value) {
  ValueFiber *f = value_fiber_of(fiber);
  value_fiber_switch(r, f, value);
  ZxValue pair[] = {zx_number(f->outcome), f->transfer};
  f->transfer = zx_void();
  ZxRoots rooted = {r->roots, pair, 2};
  r->roots = &rooted;
  ZxValue result = zx_array(r, pair, 2);
  r->roots = rooted.parent;
  if (f->state == FIBER_DEAD) {
    value_fiber_release(f);
  }
  return result;
}

ZxValue zx_fiber_value_yield(ZxRuntime *r, ZxValue value) {
  int last = zx_was_last(r);
  ValueFiber *f = value_current;
  if (!f) {
    zx_error("yield is only available inside a fiber");
  }
#ifdef ZX_RESUMABLE
  zx_fiber_check_leave(r, &f->fiber, last);
#else
  (void)last;
#endif
  f->transfer = value;
  f->outcome = FIBER_YIELDED;
  f->state = FIBER_SUSPENDED;
#ifdef ZX_RESUMABLE
  zx_fiber_leave(r, &f->fiber);
#else
  zx_fiber_yield(&f->fiber);
  ZxValue resumed = f->transfer;
  f->transfer = zx_void();
  return resumed;
#endif
}

#ifdef ZX_NUMBERED_FIBERS
static ZxRuntime *memory_runtime(ZxMemory *m) {
  return (ZxRuntime *)(void *)((char *)m - offsetof(ZxRuntime, memory));
}

/* The memory operations that switch fibers for a program without dynamic values. Each
   does the same as the function above for values. */
uint32_t zx_memory_fiber(ZxMemory *m) {
  ZxRuntime *r = memory_runtime(m);
  ValueFiber *f = value_current;
  if (!f || f->number) {
    return f ? f->number : 0;
  }
  if (!r->numbered_free) {
    uint32_t count = r->numbered_count ? r->numbered_count * 2 : 16;
    void *grown = realloc(r->numbered, count * sizeof *r->numbered);
    if (!grown) {
      zx_error("out of memory");
    }
    r->numbered = grown;
    for (uint32_t i = count; i-- > r->numbered_count;) {
      r->numbered[i] = (struct ZxNumberedFiber){NULL, r->numbered_free};
      r->numbered_free = i + 1;
    }
    r->numbered_count = count;
  }
  f->number = r->numbered_free;
  r->numbered_free = r->numbered[f->number - 1].next;
  r->numbered[f->number - 1].fiber = f;
  return f->number;
}

uint32_t zx_memory_resume(ZxMemory *m, uint32_t number) {
  ZxRuntime *r = memory_runtime(m);
  ValueFiber *f =
      number && number <= r->numbered_count ? r->numbered[number - 1].fiber : NULL;
  if (!f) {
    zx_error("no fiber has the number %u", number);
  }
  value_fiber_switch(r, f, zx_void());
  if (f->state != FIBER_DEAD) {
    f->transfer = zx_void();
    return 1;
  }
  ZxValue result = f->transfer;
  int raised = f->outcome == FIBER_RAISED;
  f->transfer = zx_void();
  value_fiber_release(f);
  if (raised) {
    zx_throw(r, result);
  }
  return 0;
}

void zx_memory_yield(ZxMemory *m) {
  zx_fiber_value_yield(memory_runtime(m), zx_void());
}
#endif

double zx_fiber_value_state(ZxValue fiber) {
  return value_fiber_of(fiber)->state;
}

ZxValue zx_fiber_value_current(void) {
  return value_current ? value_current->self : zx_void();
}

int zx_fiber_value_running(void) {
  return value_current != NULL;
}

ZxFrame *zx_fiber_value_frames(ZxRuntime *r, ZxValue fiber) {
  ValueFiber *f = value_fiber_of(fiber);
  if (f == value_current) {
    return r->frame;
  }
  if (f->state == FIBER_SUSPENDED) {
    return f->started ? f->fiber.frame : NULL;
  }
  if (f->state == FIBER_NORMAL) {
    /* A fiber resuming another keeps its frames in the one it resumed. */
    for (ValueFiber *g = value_current; g; g = g->resumer) {
      if (g->resumer == f) {
        return g->fiber.frame;
      }
    }
  }
  return NULL;
}

void zx_fiber_values_mark(void (*mark)(ZxValue)) {
  for (ValueFiber *f = value_current; f; f = f->resumer) {
    mark(f->self);
  }
}
