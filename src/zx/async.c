#include "context.h"
#include "frontend.h"
#include "heap.h"
#include "runtime.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Promises, async tasks and awaited values.

 * Calling a function compiled with the ZX_RESULT_ASYNC result byte returns a
 * promise and starts its body immediately. Tasks run on their own C stacks
 * like stackful fibers. AWAIT queues a continuation even for plain values
 * and settled promises. zx_async_pump runs runnable tasks on the
 * host's stack until every task waits or finishes. The collector reaches
 * suspended frames through zx_async_mark.

 * Promise userdata traces its settlement value. Waiting tasks and C
 * continuations attach to its waiter list. Retain promises until their
 * continuations observe settlement so a host pointer can never dangle. */

enum { PROMISE_PENDING, PROMISE_FULFILLED, PROMISE_REJECTED };

enum { TASK_RUNNING, TASK_RUNNABLE, TASK_SUSPENDED, TASK_DEFERRED, TASK_DONE };

/* Reuse a parent/child pair only within one pump. */
enum { IDLE_FIBERS = 2 };

/* Errors on their way through async functions whose first frames are remembered. */
enum { TRACED_ERRORS = 4 };

typedef struct Task Task;
typedef struct Waiter Waiter;
typedef struct Promise Promise;
typedef struct Hook Hook;
typedef struct Async Async;

struct Waiter {
  Waiter *next;
  Task *task;                                /* resumed when settled */
  void (*callback)(void *, ZxValue, int ok); /* C continuation */
  void *host;
};

struct Promise {
  ZxValue value;
  Waiter *waiters;
  uint32_t slot; /* One-based index into the runtime's retained promises. */
  uint32_t home; /* One-based module whose parent applied where it was made. */
  int state, handled, reported;
};

struct Task {
  struct Task *next, *previous, *ready_next;
  ZxRuntime *runtime;
  ZxValue promise, function, awaiting, context, realm;
  ZxValue finish; /* Settles the result of a body that ended without an error. */
  int state, async_body;
#ifdef ZX_RESUMABLE
  /* The task that its call waits for until that has started, and the other way round;
     see start_below(). */
  struct Task *starts, *starter;
  unsigned nesting;
  int started;
#endif
  int reaction; /* The arguments are an awaitable, two functions and their
                   state. */
  ZxFiber fiber;
  size_t count;
  ZxValue arguments[];
};

struct Hook {
  Hook *next;
  void (*advance)(void *);
  void *host;
  void (*dispose)(void *);
};

typedef struct Delay {
  struct Delay *next;
  double deadline;
  ZxValue promise;
} Delay;

struct Async {
  Delay *delays, *last_delay;
  ZxValue context;
  ZxValue parents; /* By module: where its code looks up members of awaitables. */
  Task *tasks, *ready, *tail;
  ZxFiber idle[IDLE_FIBERS];
  unsigned idle_count;
  Hook *hooks;
  ZxHeap **retained;
  size_t retained_count, retained_capacity;
  ZxValue *rejected; /* Promises whose error nobody had asked for when it came. */
  size_t rejected_count, rejected_capacity;
  ZxValue traced[TRACED_ERRORS];
  ZxTrace traces[TRACED_ERRORS];
  unsigned traced_next;
  int pumping;
};

static _Thread_local Task *task_current;

static Async *state(ZxRuntime *r) {
  if (!r->async) {
    r->async = calloc(1, sizeof(Async));
    if (!r->async) {
      zx_error("out of memory");
    }
  }
  return r->async;
}

/* The task list owns suspended frames. The separate FIFO contains each
 * runnable continuation once, in the order it became ready. */
static void enqueue_task(Async *async, Task *task) {
  task->state = TASK_RUNNABLE;
  task->ready_next = NULL;
  if (async->tail) {
    async->tail->ready_next = task;
  } else {
    async->ready = task;
  }
  async->tail = task;
}

void zx_async_mark(ZxRuntime *r, void (*mark)(ZxValue)) {
  Async *async = r->async;
  if (!async) {
    return;
  }
  mark(async->context);
  mark(async->parents);
  for (Delay *delay = async->delays; delay; delay = delay->next) {
    mark(delay->promise);
  }
  for (Task *task = async->tasks; task; task = task->next) {
    mark(task->context);
    mark(task->realm);
    mark(task->promise);
    mark(task->function);
    mark(task->finish);
    for (size_t i = 0; i < task->count; i++) {
      mark(task->arguments[i]);
    }
    mark(task->awaiting);
    zx_fiber_mark(&task->fiber, mark);
  }
  for (size_t i = 0; i < async->rejected_count; i++) {
    mark(async->rejected[i]);
  }
  for (size_t i = 0; i < TRACED_ERRORS; i++) {
    mark(async->traced[i]);
  }
  for (size_t i = 0; i < async->retained_count; i++) {
    mark((ZxValue){ZX_USERDATA, .heap = async->retained[i]});
  }
}

static ZxValue promise_value(ZxValue promise) {
  return ((Promise *)promise.heap->data)->value;
}

static void promise_finalize(void *data) {
  Promise *promise = data;
  Waiter *waiter = promise->waiters;
  while (waiter) {
    Waiter *next = waiter->next;
    free(waiter);
    waiter = next;
  }
  free(promise);
}

static void promise_trace(void *data, void (*mark)(ZxValue)) {
  Promise *promise = data;
  mark(promise->value);
}

const ZxClass zx_promise_class = {"Promise", promise_finalize, promise_trace, NULL};

static uint32_t parent_module(ZxRuntime *, ZxValue function);

static ZxValue new_promise(ZxRuntime *r, ZxValue function) {
  Promise *promise = calloc(1, sizeof *promise);
  if (!promise) {
    zx_error("out of memory");
  }
  promise->home = parent_module(r, function);
  return zx_userdata(r, &zx_promise_class, promise, zx_void());
}

ZxValue zx_promise_new(ZxRuntime *r) {
  return new_promise(r, zx_void());
}

static Promise *promise_record(ZxValue value) {
  return zx_userdata_data(value, &zx_promise_class);
}

/* The host queues rejection reporting until its microtask checkpoint. An
 * observer installed before then suppresses reporting. Later observers cause
 * a single rejectionhandled notification instead. */
int zx_promise_notify_unhandled(ZxValue promise) {
  Promise *record = promise_record(promise);
  if (!record || record->state != PROMISE_REJECTED || record->handled ||
      record->reported) {
    return 0;
  }
  record->reported = 1;
  return 1;
}

void zx_promise_rejection_default(ZxRuntime *r, ZxValue promise) {
  Async *async = state(r);
  if (async->rejected_count == async->rejected_capacity) {
    size_t capacity = async->rejected_capacity ? async->rejected_capacity * 2 : 8;
    ZxValue *more = capacity > SIZE_MAX / sizeof *more
                        ? NULL
                        : realloc(async->rejected, capacity * sizeof *more);
    if (!more) {
      zx_error("out of memory");
    }
    async->rejected = more;
    async->rejected_capacity = capacity;
  }
  async->rejected[async->rejected_count++] = promise;
}

static int same_error(ZxValue a, ZxValue b) {
  return a.type == b.type && a.type != ZX_VOID &&
         (a.type == ZX_NUMBER || a.type == ZX_BOOLEAN ? a.number == b.number
                                                      : a.heap == b.heap);
}

static const ZxTrace *trace_of(const Async *async, ZxValue error) {
  for (size_t i = 0; i < TRACED_ERRORS; i++) {
    if (same_error(async->traced[i], error)) {
      return async->traces + i;
    }
  }
  return NULL;
}

/* An error that leaves an async body. One that came from an awaited promise keeps the
 * frames of the body where it started. */
static void trace_error(ZxRuntime *r, ZxValue error) {
  Async *async = r->async;
  if (!trace_of(async, error)) {
    unsigned at = async->traced_next++ % TRACED_ERRORS;
    async->traced[at] = error;
    const ZxTrace *first = zx_trace_of(r, error);
    if (first) {
      async->traces[at] = *first;
    } else {
      zx_trace_take(r, async->traces + at);
    }
  }
}

const ZxTrace *zx_async_trace(const ZxRuntime *r, ZxValue error) {
  return r->async ? trace_of(r->async, error) : NULL;
}

/* The jobs have run: an error that nobody asked for by now is lost. */
static int report_rejections(ZxRuntime *r) {
  Async *async = r->async;
  int reported = 0;
  if (!async->rejected_count) {
    return 0;
  }
  /* Reporting can run code of the program, and that can lose errors of its own. */
  ZxValue lost = zx_array(r, async->rejected, async->rejected_count);
  ZxRoots roots = {r->roots, &lost, 1};
  r->roots = &roots;
  async->rejected_count = 0;
  for (size_t i = 0; i < lost.heap->length; i++) {
    ZxValue promise = lost.heap->items[i];
    if (!zx_promise_notify_unhandled(promise)) {
      continue;
    }
    reported = 1;
    int ends = r->program.view < 0;
    if (ends) {
      async->pumping = 0;
    }
    ZxValue error = zx_promise_value(promise);
    zx_report_lost(r, error, trace_of(async, error), ends);
  }
  r->roots = roots.parent;
  if (!async->rejected_count) {
    for (size_t i = 0; i < TRACED_ERRORS; i++) {
      async->traced[i] = zx_void();
    }
  }
  return reported;
}

static void observe_promise(ZxRuntime *r, ZxValue promise, Promise *record) {
  if (!record || record->handled) {
    return;
  }
  record->handled = 1;
  if (record->reported && r->promise_rejection) {
    r->promise_rejection(r, promise, 1);
  }
}

/* A promise needs one GC root regardless of its number of listeners. */
static void retain(ZxRuntime *r, ZxValue value, Promise *record) {
  if (record->slot) {
    return;
  }
  Async *async = state(r);
  if (async->retained_count == async->retained_capacity) {
    size_t capacity = async->retained_capacity ? async->retained_capacity * 2 : 8;
    if (capacity > UINT32_MAX || capacity > SIZE_MAX / sizeof *async->retained) {
      zx_error("too many pending promises");
    }
    ZxHeap **kept = realloc(async->retained, capacity * sizeof *kept);
    if (!kept) {
      zx_error("out of memory");
    }
    async->retained = kept;
    async->retained_capacity = capacity;
  }
  async->retained[async->retained_count++] = value.heap;
  record->slot = (uint32_t)async->retained_count;
}

/* Publish before invoking any callbacks. */
static Waiter *publish(ZxRuntime *r, ZxValue promise, ZxValue value, int ok,
                       Waiter *next) {
  Promise *record = promise_record(promise);
  record->state = ok ? PROMISE_FULFILLED : PROMISE_REJECTED;
  record->value = value;
  if (!ok && !record->handled) {
    if (r->promise_rejection) {
      r->promise_rejection(r, promise, 0);
    } else {
      zx_promise_rejection_default(r, promise);
    }
  }
  if (record->slot) {
    Async *async = r->async;
    ZxHeap *last = async->retained[--async->retained_count];
    async->retained[record->slot - 1] = last;
    ((Promise *)last->data)->slot = record->slot;
    record->slot = 0;
    if (!async->retained_count && async->retained_capacity > 64) {
      free(async->retained);
      async->retained = NULL;
      async->retained_capacity = 0;
    }
  }
  /* Waiters are pushed at the head. Publish them in registration order. */
  Waiter *head = record->waiters;
  record->waiters = NULL;
  while (head) {
    Waiter *rest = head->next;
    head->next = next;
    next = head;
    head = rest;
  }
  return next;
}

/* Settles with exactly this value and makes the waiters runnable. */
static void settle_exact(ZxRuntime *r, ZxValue promise, ZxValue value, int ok) {
  Waiter *waiters = publish(r, promise, value, ok, NULL);
  ZxRoots roots = {r->roots, &value, 1};
  r->roots = &roots;
  while (waiters) {
    Waiter *next = waiters->next;
    if (waiters->task) {
      enqueue_task(r->async, waiters->task);
    } else if (waiters->callback) {
      waiters->callback(waiters->host, value, ok);
    }
    free(waiters);
    waiters = next;
  }
  r->roots = roots.parent;
}

int zx_awaitable_settle(ZxRuntime *r, ZxValue awaitable, ZxValue value, int failed) {
  Promise *record = promise_record(awaitable);
  if (!record || record->state != PROMISE_PENDING) {
    return 0;
  }
  settle_exact(r, awaitable, value, !failed);
  return 1;
}

ZxValue zx_promise_resolve(ZxRuntime *r, ZxValue promise, ZxValue value) {
  zx_awaitable_settle(r, promise, value, 0);
  return promise;
}

ZxValue zx_promise_reject(ZxRuntime *r, ZxValue promise, ZxValue error) {
  zx_awaitable_settle(r, promise, error, 1);
  return promise;
}

int zx_promise_settled(ZxValue promise) {
  Promise *record = promise_record(promise);
  return record && record->state >= PROMISE_FULFILLED;
}

int zx_promise_rejected(ZxValue promise) {
  Promise *record = promise_record(promise);
  return record && record->state == PROMISE_REJECTED;
}

ZxValue zx_promise_value(ZxValue promise) {
  return promise_value(promise);
}

void zx_promise_then(ZxRuntime *r, ZxValue promise,
                     void (*callback)(void *, ZxValue, int ok), void *host) {
  Promise *record = promise_record(promise);
  if (!record) {
    zx_error("promise_then requires a promise");
  }
  observe_promise(r, promise, record);
  if (record->state >= PROMISE_FULFILLED) {
    callback(host, promise_value(promise), record->state == PROMISE_FULFILLED);
    return;
  }
  Waiter *waiter = calloc(1, sizeof *waiter);
  if (!waiter) {
    zx_error("out of memory");
  }
  waiter->callback = callback;
  waiter->host = host;
  waiter->next = record->waiters;
  record->waiters = waiter;
  retain(r, promise, record);
}

ZxValue zx_async_context(ZxRuntime *r) {
  Async *async = r->async;
  return async ? async->context : zx_void();
}

void zx_async_parents_exchange(ZxRuntime *r, ZxValue *kept) {
  if (r->async || kept->type != ZX_VOID) {
    Async *async = state(r);
    ZxValue parents = async->parents;
    async->parents = *kept;
    *kept = parents;
  }
}

int zx_context_call(ZxRuntime *r, ZxValue context, ZxValue callback,
                    const ZxValue *args, size_t count, ZxValue *result) {
  if (context.type == ZX_VOID && !r->async) {
    return zx_protected_call(r, callback, args, count, result);
  }
  Async *async = state(r);
  ZxValue caller = async->context;
  ZxRoots roots = {r->roots, &caller, 1};
  r->roots = &roots;
  async->context = context;
  int ok = zx_protected_call(r, callback, args, count, result);
  async->context = caller;
  r->roots = roots.parent;
  return ok;
}

/* Snapshot on rebinding, never on scheduling. Replace an existing entry so
   recursively queued jobs cannot retain all their ancestors' stores. */
static ZxValue context_binding(ZxRuntime *r, int id, const ZxValue *args,
                               size_t count) {
  if (!count || args[0].type != ZX_OBJECT) {
    zx_error("async context requires an object key");
  }
  ZxValue context = zx_async_context(r);
  size_t length = context.type == ZX_ARRAY ? context.heap->length : 0;
  size_t index = 0;
  while (index < length && context.heap->items[index].heap != args[0].heap) {
    index += 2;
  }
  if (id == ZX_BUILTIN_ASYNC_GET) {
    return index < length ? context.heap->items[index + 1] : zx_void();
  }
  if (count != 4 || args[2].type != ZX_FUNCTION || args[3].type != ZX_ARRAY) {
    zx_error("async context requires a callback and an argument array");
  }
  ZxValue next = zx_array(r, length ? context.heap->items : NULL, length);
  zx_set(r, next, zx_number(index), args[0]);
  zx_set(r, next, zx_number(index + 1), args[1]);
  ZxValue result;
  if (!zx_context_call(r, next, args[2], args[3].heap->items, args[3].heap->length,
                       &result)) {
    zx_throw(r, result);
  }
  return result;
}

double zx_async_time(void) {
  struct timespec t;
#ifdef ZX_PORTABLE
  timespec_get(&t, TIME_UTC);
#else
  clock_gettime(CLOCK_MONOTONIC, &t);
#endif
  return (double)t.tv_sec * 1000 + t.tv_nsec / 1000000.0;
}

/* Keep deadlines in order, including registration order for ties. The
 * common case of appending equal-duration timers takes constant time. */
static ZxValue delay_promise(ZxRuntime *r, double milliseconds) {
  Async *async = state(r);
  Delay *delay = calloc(1, sizeof *delay);
  if (!delay) {
    zx_error("out of memory");
  }
  delay->deadline = zx_async_time() + milliseconds;
  delay->promise = zx_promise_new(r);
  if (async->last_delay && async->last_delay->deadline <= delay->deadline) {
    async->last_delay->next = delay;
    async->last_delay = delay;
  } else {
    Delay **position = &async->delays;
    while (*position && (*position)->deadline <= delay->deadline) {
      position = &(*position)->next;
    }
    delay->next = *position;
    *position = delay;
    if (!delay->next) {
      async->last_delay = delay;
    }
  }
  return delay->promise;
}

static void drop_first_delay(Async *async) {
  Delay *delay = async->delays;
  async->delays = delay->next;
  if (!async->delays) {
    async->last_delay = NULL;
  }
  free(delay);
}

/* The next delay to wait for. The program ends a delay early when it settles the
 * awaitable itself; such a delay no longer counts. */
static Delay *first_delay(Async *async) {
  while (async->delays && zx_promise_settled(async->delays->promise)) {
    drop_first_delay(async);
  }
  return async->delays;
}

ZxValue zx_promise_builtin(ZxRuntime *r, int id, const ZxValue *args, size_t count) {
  if (id == ZX_BUILTIN_DELAY) {
    if (count != 1 || args[0].type != ZX_NUMBER ||
        !(args[0].number >= 0 && args[0].number <= 2147483647)) {
      zx_error("invalid promise delay");
    }
    return delay_promise(r, args[0].number);
  }
  if (id == ZX_BUILTIN_ASYNC_GET || id == ZX_BUILTIN_ASYNC_RUN) {
    return context_binding(r, id, args, count);
  }
  if (id == ZX_BUILTIN_TASK_AWAITABLE) {
    return task_current && task_current->runtime == r ? task_current->promise
                                                      : zx_void();
  }
  ZxValue input = count ? args[0] : zx_void();
  if (!promise_record(input)) {
    return zx_void();
  }
  const char *status = !zx_promise_settled(input)   ? "pending"
                       : zx_promise_rejected(input) ? "rejected"
                                                    : "fulfilled";
  ZxValue result[] = {zx_utf8(r, status), promise_value(input)};
  return zx_array(r, result, 2);
}

static void resume_task(ZxRuntime *, Task *);

static Task *add_task(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  Async *async = state(r);
  if (n > (SIZE_MAX - sizeof(Task)) / sizeof(ZxValue)) {
    zx_error("out of memory");
  }
  Task *task = calloc(1, sizeof *task + n * sizeof *args);
  if (!task) {
    zx_error("out of memory");
  }
  task->runtime = r;
  task->context = async->context;
  task->realm = r->active_realm;
  task->function = fn;
  task->count = n;
  if (n) {
    memcpy(task->arguments, args, n * sizeof *args);
  }
  task->next = async->tasks;
  if (task->next) {
    task->next->previous = task;
  }
  async->tasks = task;
  return task;
}

#ifdef ZX_RESUMABLE
/* Beyond so many calls an async function that starts another one first leaves the C
   stack, and goes on when the other one waits or has ended. So the depth of the C stack
   does not limit how many start each other, but this number does. */
enum { START_BELOW = ZX_CALL_DEPTH / 4, STARTS = 8000 };

static void start_below(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n,
                        int last) {
  Task *caller = task_current;
  if (r->depth < START_BELOW || !caller || caller->runtime != r ||
      !zx_fiber_is_running(&caller->fiber) ||
      !zx_fiber_can_leave(r, &caller->fiber, last)) {
    return;
  }
  if (caller->nesting >= STARTS) {
    zx_depth_error(r);
  }
  zx_fiber_check_leave(r, &caller->fiber, last);
  Task *task = add_task(r, fn, args, n);
  task->nesting = caller->nesting + 1;
  task->async_body = 1;
  caller->starts = task;
  task->promise = new_promise(r, fn);
  caller->awaiting = task->promise;
  caller->started = 1;
  task->starter = caller;
  zx_fiber_leave(r, &caller->fiber);
}
#endif

static ZxValue create_task(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n,
                           int async_body) {
#ifdef ZX_RESUMABLE
  int last = zx_was_last(r);
  if (async_body) {
    start_below(r, fn, args, n, last);
  }
#endif
  if (async_body) {
    zx_fiber_check_nesting(r);
  }
  Task *task = add_task(r, fn, args, n);
  ZxValue promise = task->promise = new_promise(r, fn);
  task->async_body = async_body;
  if (async_body) {
    resume_task(r, task);
  } else {
    enqueue_task(r->async, task);
  }
  return promise;
}

ZxValue zx_async_call(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  return create_task(r, fn, args, n, 0);
}

ZxValue zx_async_start(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t n) {
  return create_task(r, fn, args, n, 1);
}

static void run_reaction(Task *);

static int own_code(const Task *task) {
  return task->function.heap->builtin != ZX_HEAP_NATIVE;
}

/* The body has ended. In a program that has trapped nothing more happens. */
static void end_task(Task *task, int ok, ZxValue result) {
  ZxRuntime *r = task->runtime;
  if (r->trapped) {
    return;
  }
  if (ok && task->finish.type == ZX_FUNCTION) {
    ZxValue args[] = {task->promise, result};
    ZxRoots roots = {r->roots, args, 2};
    r->roots = &roots;
    ok = zx_protected_call(r, task->finish, args, 2, &result);
    if (!ok && !r->trapped) {
      zx_awaitable_settle(r, task->promise, result, 1);
    }
    r->roots = roots.parent;
    if (r->trapped) {
      return;
    }
  } else {
    zx_awaitable_settle(r, task->promise, result, !ok);
  }
  task->state = TASK_DONE;
}

#ifdef ZX_RESUMABLE
/* Until the task waits or has ended. It goes on with the outcome of what it waited
   for. */
static void run_task(ZxRuntime *r, Task *task) {
  if (task->reaction) {
    run_reaction(task);
    task->state = TASK_DONE;
    return;
  }
  ZxFiber *fiber = &task->fiber;
  /* The body enters without scheduling the async function again. */
  int body = own_code(task), how;
  void (*failed)(ZxRuntime *, ZxValue) = body ? trace_error : NULL;
  ZxValue value = task->awaiting;
  if (fiber->started) {
    /* A call that has started a task gets its promise, any other what became of it. */
    const Promise *promise = task->started ? NULL : promise_record(value);
    task->started = 0;
    int ok = !promise || promise->state == PROMISE_FULFILLED;
    value = promise ? promise->value : value;
    task->awaiting = zx_void();
    how = zx_fiber_go(r, fiber, ok, failed, &value);
  } else {
    how = zx_fiber_start(r, fiber, task->function, task->arguments, task->count, body,
                         failed, &value);
  }
  if (how != ZX_FIBER_WAITS) {
    fiber->started = 0;
    end_task(task, how == ZX_FIBER_RETURNED, value);
  }
}

/* The function that waits leaves its C functions here. */
static _Noreturn void suspend(ZxRuntime *r, Task *task) {
  zx_fiber_leave(r, &task->fiber);
}
#else
static void task_entry(void) {
  for (;;) {
    Task *task = task_current;
    if (task->reaction) {
      run_reaction(task);
      task->state = TASK_DONE;
      zx_fiber_yield(&task->fiber);
      continue;
    }
    ZxValue result;
    /* Enter the body without scheduling the async function again. */
    int ok = own_code(task) ? zx_protected_body_call(task->runtime, task->function,
                                                     task->arguments, task->count,
                                                     trace_error, &result)
                            : zx_protected_call(task->runtime, task->function,
                                                task->arguments, task->count, &result);
    end_task(task, ok, result);
    /* The resumer continues a trap. Otherwise the task has been freed when this goes
       on, and the next pass reads the new owner. */
    zx_fiber_yield(&task->fiber);
  }
}

static void suspend(ZxRuntime *r, Task *task) {
  (void)r;
  zx_fiber_yield(&task->fiber);
}
#endif

/* Runs the task until it waits or has ended, and then frees it. Returns the task that
   is to run next, if one waits for this. */
static Task *run_turn(ZxRuntime *r, Task *task) {
  Async *async = r->async;
  if (zx_fiber_unused(&task->fiber) && async->idle_count) {
    zx_fiber_move(&task->fiber, &async->idle[--async->idle_count]);
  }
  Task *previous = task_current;
  task->state = TASK_RUNNING;
  task_current = task;
  ZxValue live[] = {async->context, r->active_realm};
  ZxRoots roots = {r->roots, live, 2};
  r->roots = &roots;
  zx_realm_enter(r, task->realm);
  async->context = task->context;
#ifdef ZX_RESUMABLE
  zx_fiber_enter(r, &task->fiber);
  run_task(r, task);
  zx_fiber_exit(r, &task->fiber);
#else
  zx_fiber_resume(r, &task->fiber, task_entry);
#endif
  task->context = async->context;
  async->context = live[0];
  task->realm = r->active_realm;
  zx_realm_enter(r, live[1]);
  r->roots = roots.parent;
  task_current = previous;
  if (r->trapped) {
    zx_trap_continue(r);
  }
#ifdef ZX_RESUMABLE
  Task *next = task->starts;
  task->starts = NULL;
  if (!next) {
    next = task->starter;
    task->starter = NULL;
  }
#else
  Task *next = NULL;
#endif
  if (task->state == TASK_DONE) {
    if (task->previous) {
      task->previous->next = task->next;
    } else {
      async->tasks = task->next;
    }
    if (task->next) {
      task->next->previous = task->previous;
    }
    if (async->idle_count < IDLE_FIBERS) {
      zx_fiber_move(&async->idle[async->idle_count++], &task->fiber);
    } else {
      zx_fiber_dispose(&task->fiber);
    }
    free(task);
  }
  return next;
}

static void resume_task(ZxRuntime *r, Task *task) {
  while (task) {
    task = run_turn(r, task);
  }
}

/* Before anything is noted for the wait: whether the running code can wait. */
static void check_suspend(ZxRuntime *r, Task *task, int last) {
#ifdef ZX_RESUMABLE
  zx_fiber_check_leave(r, &task->fiber, last);
#else
  (void)r;
  (void)task;
  (void)last;
#endif
}

static ZxValue await_value(ZxRuntime *r, ZxValue value, int last) {
  if (zx_fiber_value_running()) {
    zx_error("await is not available inside a fiber");
  }
  Promise *record = promise_record(value);
  if (!record) {
    return value;
  }
  observe_promise(r, value, record);
  if (record->state == PROMISE_FULFILLED) {
    return promise_value(value);
  }
  if (record->state == PROMISE_REJECTED) {
    zx_throw(r, promise_value(value));
  }
  Task *task = task_current;
  if (!task || task->runtime != r) {
    zx_error("await requires a pending promise inside an async function");
  }
  check_suspend(r, task, last);
  Waiter *waiter = calloc(1, sizeof *waiter);
  if (!waiter) {
    zx_error("out of memory");
  }
  waiter->task = task;
  waiter->next = record->waiters;
  record->waiters = waiter;
  task->awaiting = value;
  task->state = TASK_SUSPENDED;
  suspend(r, task);
  task->awaiting = zx_void();
  if (record->state == PROMISE_REJECTED) {
    zx_throw(r, promise_value(value));
  }
  return promise_value(value);
}

/* A running body always lets the queue continue first, even for a value that is
 * there already. */
ZxValue zx_await(ZxRuntime *r, ZxValue value) {
  int last = zx_was_last(r);
  Task *task = task_current;
  Promise *record = promise_record(value);
  if (task && task->runtime == r && task->async_body &&
      (!record || record->state >= PROMISE_FULFILLED)) {
    check_suspend(r, task, last);
    if (record) {
      observe_promise(r, value, record);
    }
    task->awaiting = value;
    enqueue_task(r->async, task);
    suspend(r, task);
    task->awaiting = zx_void();
  }
  return await_value(r, value, last);
}

ZxValue zx_await_then(ZxRuntime *r, ZxValue value,
                      ZxValue (*then)(ZxRuntime *, ZxValue), ZxValue state) {
#ifdef ZX_RESUMABLE
  ZxRest rest = {.kind = ZX_REST_THEN, .value = state, .then = then};
  zx_fiber_rest(r, &task_current->fiber, &rest);
  (void)zx_await(zx_last_call(r), value);
  zx_fiber_drop_rest(&task_current->fiber);
#else
  (void)zx_await(r, value);
#endif
  return then(r, state);
}

/* A reaction to a still-pending promise must not occupy the
 * runnable FIFO before its turn. Register the continuation task as a waiter;
 * publish enqueues it when the promise settles, behind every job queued
 * before settlement. */
static void defer_task(ZxRuntime *r, Task *task, ZxValue source) {
  task->state = TASK_DEFERRED;
  Promise *record = promise_record(source);
  Waiter *waiter = calloc(1, sizeof *waiter);
  if (!waiter) {
    zx_error("out of memory");
  }
  waiter->task = task;
  waiter->next = record->waiters;
  record->waiters = waiter;
  retain(r, source, record);
}

/* An error that leaves a reaction belongs to an awaitable nobody has. */
static void run_reaction(Task *task) {
  ZxRuntime *r = task->runtime;
  ZxValue *args = task->arguments, result;
  ZxValue call[] = {args[3], promise_value(args[0])};
  if (!zx_protected_call(r, args[zx_promise_rejected(args[0]) ? 2 : 1], call, 2,
                         &result)) {
    settle_exact(r, zx_promise_new(r), result, 0);
  }
}

void zx_awaitable_react(ZxRuntime *r, ZxValue awaitable, ZxValue done, ZxValue failed,
                        ZxValue context) {
  observe_promise(r, awaitable, promise_record(awaitable));
  ZxValue reaction[] = {awaitable, done, failed, context};
  Task *task = add_task(r, zx_void(), reaction, 4);
  task->reaction = 1;
  if (zx_promise_settled(awaitable)) {
    enqueue_task(r->async, task);
  } else {
    defer_task(r, task, awaitable);
  }
}

void zx_task_finish(ZxRuntime *r, ZxValue function) {
  if (!task_current || task_current->runtime != r || !task_current->async_body) {
    zx_error("a finish function requires a running body");
  }
  task_current->finish = function;
}

/* The slot of the module that FN belongs to, or NULL for a host function. */
static ZxValue *parent_slot(ZxRuntime *r, ZxValue fn) {
  Async *async = r->async;
  if (fn.type != ZX_FUNCTION || fn.heap->builtin != ZX_HEAP_CLOSURE) {
    return NULL;
  }
  uint32_t module = r->program.functions[fn.heap->function].module;
  while (module >= async->parents.heap->length) { /* A host added modules. */
    zx_array_push(r, async->parents, zx_void());
  }
  return &async->parents.heap->items[module];
}

/* One-based index of the module that decides where FUNCTION looks up members of
 * awaitables: its own, or the nearest caller with a setting. Zero if none. */
static uint32_t parent_module(ZxRuntime *r, ZxValue function) {
  Async *async = r->async;
  if (!async || async->parents.type == ZX_VOID) {
    return 0;
  }
  const ZxFrame *frame = r->frame;
  for (;;) {
    ZxValue *slot = parent_slot(r, function);
    if (slot && slot->type != ZX_VOID) {
      return (uint32_t)(slot - async->parents.heap->items) + 1;
    }
    if (!frame) {
      return 0;
    }
    function = frame->closure;
    frame = frame->parent;
  }
}

void zx_awaitable_parent_set(ZxRuntime *r, ZxValue parent) {
  Async *async = state(r);
  if (async->parents.type == ZX_VOID && r->program.module_count) {
    ZxValue *unset = calloc(r->program.module_count, sizeof *unset);
    if (!unset) {
      zx_error("out of memory");
    }
    async->parents = zx_array(r, unset, r->program.module_count);
    free(unset);
  }
  ZxValue *slot = r->frame && async->parents.type != ZX_VOID
                      ? parent_slot(r, r->frame->closure)
                      : NULL;
  if (!slot) {
    zx_error("only a module's own code can set where it looks up members");
  }
  *slot = parent;
}

/* A module without its own setting looks where its caller looks, so a helper
 * shows an awaitable to each language as that language sees it. A program part
 * that has no setting at all, like Lua, sees it as the code that made it does. */
ZxValue zx_awaitable_parent(ZxRuntime *r, ZxValue awaitable) {
  uint32_t module = parent_module(r, zx_void());
  if (!module) {
    module = promise_record(awaitable)->home;
  }
  Async *async = r->async;
  return module ? async->parents.heap->items[module - 1] : zx_void();
}

/* A host delay of -1 means no other work is scheduled. */
double zx_async_delay_ms(ZxRuntime *r, double host_delay) {
  Async *async = r->async;
  if (async && first_delay(async)) {
    double left = async->delays->deadline - zx_async_time();
    if (host_delay < 0 || left < host_delay) {
      return left > 0 ? left : 0;
    }
  }
  return host_delay;
}

/* Cap the sleep so that other host callbacks still get polled. */
unsigned zx_async_wait_us(ZxRuntime *r) {
  double left = zx_async_delay_ms(r, 20);
  return left > 0 ? (unsigned)(left * 1000 + 0.999) : 0;
}

int zx_async_pending(ZxRuntime *r) {
  Async *async = r->async;
  if (!async || r->trapped) {
    return 0;
  }
  if (async->ready || async->rejected_count || first_delay(async) ||
      (async->hooks && async->tasks)) {
    return 1;
  }
  /* A registered reaction alone cannot make progress or keep the
   * process alive. Settlement moves it to the runnable queue as usual. */
  for (Task *task = async->tasks; task; task = task->next) {
    if (task->state != TASK_DEFERRED) {
      return 1;
    }
  }
  return 0;
}

/* Whether nothing in the program can continue the bodies that still wait. The host
 * asks when it has no work of its own left. */
int zx_async_stuck(ZxRuntime *r) {
  Async *async = r->async;
  return async && !async->ready && !first_delay(async) && !async->hooks;
}

void zx_async_check_root(ZxRuntime *r) {
  Promise *root = promise_record(r->root);
  if (root && root->state < PROMISE_FULFILLED) {
    zx_error("the program waits for something that can no longer happen");
  }
}

void zx_async_advance(ZxRuntime *r, void (*advance)(void *), void *host,
                      void (*dispose)(void *)) {
  Hook *hook = calloc(1, sizeof *hook);
  if (!hook) {
    zx_error("out of memory");
  }
  hook->advance = advance;
  hook->host = host;
  hook->dispose = dispose;
  hook->next = state(r)->hooks;
  state(r)->hooks = hook;
}

int zx_async_ready(ZxRuntime *r) {
  Async *async = r->async;
  return async &&
         (async->ready || async->rejected_count || (async->tasks && async->hooks) ||
          (first_delay(async) && async->delays->deadline <= zx_async_time()));
}

int zx_async_pump(ZxRuntime *r) {
  return zx_async_step(r, SIZE_MAX);
}

int zx_async_step(ZxRuntime *r, size_t limit) {
  Async *async = r->async;
  if (!async || async->pumping) {
    return 0;
  }
  async->pumping = 1;
  int progress = 0;
  while (limit > 0) {
    for (Hook *hook = async->hooks; hook; hook = hook->next) {
      hook->advance(hook->host);
    }
    if (!async->ready && async->rejected_count) {
      progress |= report_rejections(r);
    }
    /* Drain microtasks between consecutive timer callbacks. */
    if (!async->ready && first_delay(async) &&
        async->delays->deadline <= zx_async_time()) {
      /* Take it off first, as its reactions can ask for the next delay. */
      ZxValue promise = async->delays->promise;
      ZxRoots roots = {r->roots, &promise, 1};
      r->roots = &roots;
      drop_first_delay(async);
      zx_promise_resolve(r, promise, zx_void());
      r->roots = roots.parent;
      progress = 1;
      limit--;
      continue;
    }
    Task *runnable = async->ready;
    if (!runnable) {
      break;
    }
    async->ready = runnable->ready_next;
    if (!async->ready) {
      async->tail = NULL;
    }
    progress = 1;
    limit--;
    resume_task(r, runnable);
  }
  while (async->idle_count) {
    zx_fiber_dispose(&async->idle[--async->idle_count]);
  }
  async->pumping = 0;
  return progress;
}

void zx_async_dispose(ZxRuntime *r) {
  Async *async = r->async;
  if (!async) {
    return;
  }
  while (async->delays) {
    Delay *delay = async->delays;
    async->delays = delay->next;
    free(delay);
  }
  while (async->hooks) {
    Hook *hook = async->hooks;
    async->hooks = hook->next;
    if (hook->dispose) {
      hook->dispose(hook->host);
    }
    free(hook);
  }
  while (async->tasks) {
    Task *task = async->tasks;
    async->tasks = task->next;
    zx_fiber_dispose(&task->fiber);
    free(task);
  }
  free(async->retained);
  free(async->rejected);
  free(async);
  r->async = NULL;
}
