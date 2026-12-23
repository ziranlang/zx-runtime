#ifndef ZIRAN_ZX_WAITING_H
#define ZIRAN_ZX_WAITING_H
/* Fibers without a C stack of their own; see context.h. Part of protect.c.

   While a fiber runs, one protected call is below everything else it does. A function
   that waits jumps there and leaves all C functions in between. Its frames stay on the
   value stack, and each protected call on the way leaves a record here. Later the
   innermost function gets its value and runs to its end, then the one that called it,
   and so on, so nothing has to rebuild the C stack. */
#include "context.h"

struct ZxWaiting {
  ZxWaiting *outer;
  ZxPlace place;
  ZxValue handler;
  ZxRest rest;
  int extended;
};

enum { CAUGHT = 1, LEFT };

static void waiting_drop(ZxFiber *f) {
  ZxWaiting *w = f->waiting;
  f->waiting = w->outer;
  free(w);
}

/* Errors now go to the innermost protected call that waits. */
static void waiting_protects(ZxFiber *f, ZxProtection *base,
                             void (*failed)(ZxRuntime *, ZxValue)) {
  const ZxWaiting *w = f->waiting;
  base->handler = w ? w->handler : zx_void();
  base->failed = w ? NULL : failed;
  base->extended = w && w->extended;
}

/* The end of FRAME's values. What a call put above them for its callee is done with. */
static void stack_back(ZxRuntime *r, const ZxFrame *frame) {
  ZxStackChunk *chunk = r->stack_base;
  while (frame->top < chunk->values || frame->top > chunk->values + chunk->capacity) {
    chunk = chunk->next;
  }
  r->stack = chunk;
  chunk->used = (size_t)(frame->top - chunk->values);
}

/* Everything that ends with OK and VALUE, up to the bottom of the fiber or until
   something waits again. */
static int fiber_run(ZxRuntime *r, ZxFiber *f, ZxValue fn, const ZxValue *args,
                     size_t count, int body, int ok,
                     void (*failed)(ZxRuntime *, ZxValue), ZxValue *value) {
  ZxProtection base = {.handler = zx_void()};
  const unsigned depth = r->depth;
  const size_t extra = r->stack_extra;
  const int receiver = zx_native_has_receiver();
  ZxRuntime *const caller = current;
  current = r;
  protection = &base;
  f->base_protection = &base;
  /* What the loop below changes has to be in memory when an error jumps back. */
  volatile int begins = !f->started, throws = !ok;
  if (begins) {
    f->started = 1;
    f->memory_start = r->memory.stack;
  }
  int how = setjmp(base.jump);
  r->roots = NULL;
  r->depth = depth;
  (void)zx_was_last(r);
  if (how) {
    if (r->stack_extra != extra) {
      r->stack_extra = extra;
      r->stack_room = 0;
    }
    zx_native_set_receiver(receiver);
  }
  if (how == LEFT || r->trapped) {
    protection = NULL;
    current = caller;
    return how == LEFT ? ZX_FIBER_WAITS : ZX_FIBER_RAISED;
  }
  if (how == CAUGHT) {
    *value = caught(r);
    if (!f->waiting) {
      const ZxPlace bottom = {.stack = r->stack_base, .memory_stack = f->memory_start};
      place_back(r, &bottom);
      zx_native_set_receiver(receiver);
      protection = NULL;
      current = caller;
      return ZX_FIBER_RAISED;
    }
    place_back(r, &f->waiting->place);
  }
  int good = how != CAUGHT;
  for (;;) {
    ZxWaiting *w = f->waiting;
    waiting_protects(f, &base, failed);
    if (begins) {
      begins = 0;
      zx_last_call(r);
      *value = body ? zx_closure_body_call(r, fn, args, count)
                    : zx_bridge_call(r, fn, args, count);
    } else if (throws) {
      throws = 0;
      zx_throw(r, *value);
    } else if (w && w->place.frame == r->frame) {
      ZxValue next = zx_rest_next(&w->rest, good, *value);
      if (next.type == ZX_FUNCTION) {
        zx_last_call(r);
        *value =
            zx_bridge_call(r, next, &w->rest.value, w->rest.stage == ZX_TRY_CATCHER);
      } else {
        ZxRest rest = w->rest;
        waiting_drop(f);
        waiting_protects(f, &base, failed);
        *value = zx_rest_end(r, &rest, good, *value);
      }
    } else if (r->frame) {
      stack_back(r, r->frame);
      *value = zx_interpret_on(r, r->frame, *value);
    } else {
      break;
    }
    good = 1;
    r->depth = depth;
    r->roots = NULL;
  }
  protection = NULL;
  current = caller;
  return ZX_FIBER_RETURNED;
}

int zx_fiber_start(ZxRuntime *r, ZxFiber *f, ZxValue fn, const ZxValue *args,
                   size_t count, int body, void (*failed)(ZxRuntime *, ZxValue),
                   ZxValue *value) {
  return fiber_run(r, f, fn, args, count, body, 1, failed, value);
}

int zx_fiber_go(ZxRuntime *r, ZxFiber *f, int ok, void (*failed)(ZxRuntime *, ZxValue),
                ZxValue *value) {
  return fiber_run(r, f, zx_void(), NULL, 0, 0, ok, failed, value);
}

int zx_fiber_can_leave(const ZxRuntime *r, const ZxFiber *f, int last) {
  for (ZxProtection *p = protection; last && p != f->base_protection; p = p->parent) {
    last = p->rest != NULL;
  }
  for (ZxFrame *frame = r->frame; last && frame && !frame->waited;
       frame = frame->parent) {
    last = frame->entered;
  }
  return last;
}

void zx_fiber_check_leave(ZxRuntime *r, const ZxFiber *f, int last) {
  if (!zx_fiber_can_leave(r, f, last)) {
    zx_error("a function that the engine itself has called cannot wait");
  }
  /* The arguments can be in a C function that is about to go. */
  for (ZxFrame *frame = r->frame; frame && !frame->waited; frame = frame->parent) {
    frame->waited = 1;
    frame->native = 0; /* The functions of the engine on top of it go. */
    if (frame->argc && (frame->args < frame->registers || frame->args >= frame->top)) {
      frame->copied = zx_array(r, frame->args, frame->argc);
      frame->args = frame->copied.heap->items;
    }
  }
}

static ZxWaiting *waiting_new(void) {
  ZxWaiting *w = malloc(sizeof *w);
  if (!w) {
    zx_error("out of memory");
  }
  return w;
}

_Noreturn void zx_fiber_leave(ZxRuntime *r, ZxFiber *f) {
  ZxProtection *base = f->base_protection;
  ZxWaiting **end = &f->waiting, *older = f->waiting;
  for (ZxProtection *p = protection; p != base; p = p->parent) {
    ZxWaiting *w = waiting_new();
    *w = (ZxWaiting){older, p->place, p->handler, *p->rest, p->extended};
    *end = w;
    end = &w->outer;
  }
  r->roots = NULL;
  longjmp(base->jump, LEFT);
}

void zx_fiber_rest(ZxRuntime *r, ZxFiber *f, const ZxRest *rest) {
  ZxWaiting *w = waiting_new();
  *w = (ZxWaiting){f->waiting, place_now(r), zx_void(), *rest, 0};
  f->waiting = w;
}

void zx_fiber_drop_rest(ZxFiber *f) {
  waiting_drop(f);
}

void zx_fiber_waiting_mark(const ZxFiber *f, void (*mark)(ZxValue)) {
  for (const ZxWaiting *w = f->waiting; w; w = w->outer) {
    mark(w->handler);
    mark(w->rest.value);
    mark(w->rest.catcher);
    mark(w->rest.finisher);
  }
}

void zx_fiber_waiting_free(ZxFiber *f) {
  while (f->waiting) {
    waiting_drop(f);
  }
}

#endif
