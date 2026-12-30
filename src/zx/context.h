#ifndef ZIRAN_ZX_CONTEXT_H
#define ZIRAN_ZX_CONTEXT_H
#include "runtime.h"

/* Port interface, together with the reservation functions of memory.h on hosts
   that define ZX_MEMORY_GUARDED. A new stack starts at entry, which never returns.
   Switch saves the outgoing continuation at *save and resumes load. The two dispose
   functions release the owned stack and any caller-side state respectively. */
void zx_context_switch(void **save, void *load);

typedef struct {
  void *saved;
  void *stack;
} ZxContext;

void zx_context_create(ZxContext *, size_t size, size_t guard, void (*entry)(void));
void zx_context_dispose(ZxContext *, size_t size);
void zx_context_dispose_caller(void *context);

/* The lowest and highest address of the current thread's stack, or two zeros on a
   host that cannot tell. Fibers made by zx_context_create are known already. */
void zx_context_stack(uintptr_t *low, uintptr_t *high);

/* Lets the calls of a program use the C stack from LOW to HIGH, or any if both are 0,
   but for a reserve. Whether the current call fits. */
int zx_stack_between(ZxRuntime *, uintptr_t low, uintptr_t high);

typedef struct ZxThreadCall ZxThreadCall;

#ifdef ZX_RESUMABLE
typedef struct ZxWaiting ZxWaiting;

/* How a fiber stopped: it waits, its function returned, or an error left it. */
enum { ZX_FIBER_WAITS, ZX_FIBER_RETURNED, ZX_FIBER_RAISED };
#endif

/* Holds the suspended execution, or its caller while the fiber runs. */
typedef struct ZxFiber {
  struct ZxFiber *outer; /* The one that runs this one. */
  /* The others of the same runtime that have a stack. */
  struct ZxFiber *next, **link;
#ifdef ZX_RESUMABLE
  /* The protected calls that wait, the innermost first, and the one on the C stack
     below all others while the fiber runs. */
  ZxWaiting *waiting;
  void *base_protection;
  uint32_t memory_start; /* Its shadow stack before the first call. */
  int started;
#else
  ZxContext context;
  void *caller;
  ZxThreadCall *thread_call;
#endif
  void *protection;
  ZxFrame *frame;
  ZxStackChunk *stack, *base;
  ZxRoots *roots;
  unsigned depth;
#ifndef ZX_RESUMABLE
  uintptr_t stack_floor;
  size_t stack_room, stack_extra;
#endif
  /* The fiber's own shadow stack in its runtime's linear memory. */
  ZxMemory *memory;
  uint32_t memory_stack, memory_limit, memory_bytes;
  uint32_t profile_span;
  unsigned nesting;
} ZxFiber;

/* Whether nothing has run in it yet. */
static inline int zx_fiber_unused(const ZxFiber *fiber) {
#ifdef ZX_RESUMABLE
  return !fiber->started;
#else
  return !fiber->context.saved;
#endif
}

#ifdef ZX_RESUMABLE
/* A fiber without a C stack of its own. A function that waits leaves the C functions
   that run it, and its frames on the value stack are all that stays. zx_fiber_go
   later runs the innermost function on, then those that called it.

   Between zx_fiber_enter and zx_fiber_exit the runtime is in the fiber. Start calls
   FN, as the BODY of an async function or like any other call. Go hands *VALUE to the
   function that waits, or throws it there unless OK. FAILED sees an error that nothing
   in the fiber catches, before its frames go. */
void zx_fiber_enter(ZxRuntime *, ZxFiber *);
void zx_fiber_exit(ZxRuntime *, ZxFiber *);
int zx_fiber_start(ZxRuntime *, ZxFiber *, ZxValue fn, const ZxValue *args,
                   size_t count, int body, void (*failed)(ZxRuntime *, ZxValue),
                   ZxValue *value);
int zx_fiber_go(ZxRuntime *, ZxFiber *, int ok, void (*failed)(ZxRuntime *, ZxValue),
                ZxValue *value);
/* Whether no C function below has something to do after its call. LAST is what
   zx_was_last told. */
int zx_fiber_can_leave(const ZxRuntime *, const ZxFiber *, int last);
/* Fails when it has. Comes before anything is noted for the wait. */
void zx_fiber_check_leave(ZxRuntime *, const ZxFiber *, int last);
/* Leaves the C functions up to zx_fiber_start or zx_fiber_go. */
_Noreturn void zx_fiber_leave(ZxRuntime *, ZxFiber *);
/* Goes on with REST when the call that waits next ends. */
void zx_fiber_rest(ZxRuntime *, ZxFiber *, const ZxRest *);
void zx_fiber_drop_rest(ZxFiber *);
void zx_fiber_waiting_mark(const ZxFiber *, void (*mark)(ZxValue));
void zx_fiber_waiting_free(ZxFiber *);
#else
void zx_fiber_resume(ZxRuntime *, ZxFiber *, void (*entry)(void));
void zx_fiber_yield(ZxFiber *);
#endif
void zx_fiber_check_nesting(ZxRuntime *);
int zx_fiber_is_running(const ZxFiber *);
void zx_fiber_mark(const ZxFiber *, void (*mark)(ZxValue));
void zx_fiber_dispose(ZxFiber *);
/* Gives a fiber that does not run another place. The old one holds nothing. */
void zx_fiber_move(ZxFiber *to, ZxFiber *from);
#endif
