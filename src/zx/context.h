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

typedef struct ZxThreadCall ZxThreadCall;

/* Holds the suspended execution, or its caller while the fiber runs. */
typedef struct {
  ZxContext context;
  void *caller, *protection;
  ZxFrame *frame;
  ZxStackChunk *stack, *base;
  ZxRoots *roots;
  unsigned depth;
  uintptr_t stack_floor;
  size_t stack_room, stack_extra;
  /* The fiber's own shadow stack in its runtime's linear memory. */
  ZxMemory *memory;
  uint32_t memory_stack, memory_limit, memory_bytes;
  uint32_t profile_span;
  ZxThreadCall *thread_call;
  unsigned nesting;
} ZxFiber;

void zx_fiber_resume(ZxRuntime *, ZxFiber *, void (*entry)(void));
void zx_fiber_yield(ZxFiber *);
void zx_fiber_check_nesting(ZxRuntime *);
void zx_fiber_mark(const ZxFiber *, void (*mark)(ZxValue));
void zx_fiber_dispose(ZxFiber *);
#endif
