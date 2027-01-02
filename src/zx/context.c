/* sigaction, anonymous mappings and stack bounds, also under a strict -std=c11. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#include "context.h"
#include "memory.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#elif !defined(__EMSCRIPTEN__)
#include <pthread.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <sys/mman.h>
#ifdef __linux__
#include <sys/auxv.h>
#include <sys/resource.h>
#endif
#include <unistd.h>
#endif

/* Stacks grow by touched pages; huge pages would fill them at once. */
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif
#ifndef MAP_STACK
#define MAP_STACK 0
#endif
#ifdef ZX_MEMORY_GUARDED
#include <stdatomic.h>
#ifndef _WIN32
#include <pthread.h>
#include <signal.h>
#endif
#endif

/*
 * Stack switching for fibers without ucontext, which Android's libc
 * lacks. zx_context_switch saves the callee-saved registers on the current
 * stack, stores the stack pointer in *save and resumes the stack LOAD by
 * restoring the registers it holds. A new context starts with zeroed
 * registers and returns into ENTRY, which must never return.
 */

/* Mach-O prefixes C symbols and does not use ELF function metadata. */
#ifdef __APPLE__
#define ZX_SWITCH_BEGIN ".globl _zx_context_switch\n.p2align 2\n_zx_context_switch:\n"
#define ZX_SWITCH_END ""
#else
#define ZX_SWITCH_BEGIN                                                                \
  ".globl zx_context_switch\n.type zx_context_switch, %function\nzx_context_switch:\n"
#define ZX_SWITCH_END ".size zx_context_switch, .-zx_context_switch\n"
#endif

#if defined(_WIN32)

typedef struct {
  void *fiber;
  void (*entry)(void);
} WindowsContext;

static _Thread_local WindowsContext thread_context;
static _Thread_local WindowsContext *active_context;

static void CALLBACK windows_entry(void *data) {
  WindowsContext *context = data;
  context->entry();
  abort();
}

void zx_context_create(ZxContext *context, size_t size, size_t guard,
                       void (*entry)(void)) {
  (void)guard;
  WindowsContext *created = malloc(sizeof *created);
  if (!created) {
    zx_error("cannot allocate a coroutine continuation");
  }
  created->entry = entry;
  created->fiber =
      CreateFiberEx(0, size, FIBER_FLAG_FLOAT_SWITCH, windows_entry, created);
  if (!created->fiber) {
    free(created);
    zx_error("cannot allocate a coroutine fiber");
  }
  context->saved = created;
}

void zx_context_switch(void **save, void *load) {
  if (!active_context) {
    thread_context.fiber = IsThreadAFiber()
                               ? GetCurrentFiber()
                               : ConvertThreadToFiberEx(NULL, FIBER_FLAG_FLOAT_SWITCH);
    if (!thread_context.fiber) {
      zx_error("cannot initialize the thread's coroutine context");
    }
    active_context = &thread_context;
  }
  *save = active_context;
  active_context = load;
  SwitchToFiber(active_context->fiber);
}

void zx_context_dispose(ZxContext *context, size_t size) {
  (void)size;
  WindowsContext *owned = context->saved;
  if (owned) {
    DeleteFiber(owned->fiber);
    free(owned);
  }
}

#elif defined(ZX_NO_WAITS)

/* Without Asyncify a web build has no second stack. */
void zx_context_create(ZxContext *context, size_t size, size_t guard,
                       void (*entry)(void)) {
  (void)context;
  (void)size;
  (void)guard;
  (void)entry;
  zx_error("this web build cannot run coroutines or wait (ZIRAN_WEB_WAITS=0)");
}

void zx_context_switch(void **save, void *load) {
  (void)save;
  (void)load;
}

void zx_context_dispose(ZxContext *context, size_t size) {
  (void)context;
  (void)size;
}

#elif defined(__EMSCRIPTEN__)
#include <emscripten/fiber.h>

/* Each fiber preserves both its C stack and its Wasm call frames. The caller
   context belongs to the resume site, just like the saved native stack pointer. */
typedef struct {
  emscripten_fiber_t fiber;
  void (*entry)(void);
  unsigned char *frames;
} WebContext;

enum { WEB_FRAME_STACK = 2 << 20 };

static WebContext *web_context(void) {
  WebContext *context = calloc(1, sizeof *context);
  if (context) {
    context->frames = malloc(WEB_FRAME_STACK);
  }
  if (!context || !context->frames) {
    free(context);
    zx_error("cannot allocate a coroutine continuation");
  }
  return context;
}

static void web_entry(void *data) {
  WebContext *context = data;
  context->entry();
  abort();
}

static void *context_make(void *stack, size_t size, void (*entry)(void)) {
  WebContext *context = web_context();
  context->entry = entry;
  emscripten_fiber_init(&context->fiber, web_entry, context, stack, size,
                        context->frames, WEB_FRAME_STACK);
  return context;
}

void zx_context_switch(void **save, void *load) {
  if (!*save) {
    WebContext *caller = web_context();
    emscripten_fiber_init_from_current_context(&caller->fiber, caller->frames,
                                               WEB_FRAME_STACK);
    *save = caller;
  }
  WebContext *old = *save, *next = load;
  emscripten_fiber_swap(&old->fiber, &next->fiber);
}

void zx_context_dispose_caller(void *data) {
  WebContext *context = data;
  if (context) {
    free(context->frames);
    free(context);
  }
}

#elif defined(__i386__)

__asm__(".text\n" ZX_SWITCH_BEGIN "  movl 4(%esp), %eax\n"
        "  movl 8(%esp), %edx\n"
        "  pushl %ebp\n"
        "  pushl %ebx\n"
        "  pushl %esi\n"
        "  pushl %edi\n"
        "  movl %esp, (%eax)\n"
        "  movl %edx, %esp\n"
        "  popl %edi\n"
        "  popl %esi\n"
        "  popl %ebx\n"
        "  popl %ebp\n"
        "  ret\n" ZX_SWITCH_END);

static void *context_make(void *stack, size_t size, void (*entry)(void)) {
  uintptr_t top = ((uintptr_t)stack + size) & ~(uintptr_t)15;
  /* Four saved registers, entry point and a dummy return address. */
  uintptr_t *sp = (uintptr_t *)top - 6;
  memset(sp, 0, 6 * sizeof *sp);
  sp[4] = (uintptr_t)entry;
  return sp;
}

#elif defined(__x86_64__)

#ifdef __ZIRAN__
/* Ziran writes the instructions below for this. */
void zx_context_switch(void **save, void *load) {
  __builtin_switch_stack(save, load);
}
#else
__asm__(".text\n" ZX_SWITCH_BEGIN "  pushq %rbp\n"
        "  pushq %rbx\n"
        "  pushq %r12\n"
        "  pushq %r13\n"
        "  pushq %r14\n"
        "  pushq %r15\n"
#ifdef __ILP32__
        "  movl %esp, (%edi)\n"
        "  movl %esi, %esp\n"
#else
        "  movq %rsp, (%rdi)\n"
        "  movq %rsi, %rsp\n"
#endif
        "  popq %r15\n"
        "  popq %r14\n"
        "  popq %r13\n"
        "  popq %r12\n"
        "  popq %rbx\n"
        "  popq %rbp\n"
        "  ret\n" ZX_SWITCH_END);
#endif

static void *context_make(void *stack, size_t size, void (*entry)(void)) {
  uintptr_t top = ((uintptr_t)stack + size) & ~(uintptr_t)15;
  uint64_t *sp = (uint64_t *)top;
  *--sp = 0;
  *--sp = (uint64_t)(uintptr_t)entry;
  for (int i = 0; i < 6; i++) {
    *--sp = 0;
  }
  return sp;
}

#elif defined(__aarch64__)

__asm__(".text\n" ZX_SWITCH_BEGIN "  sub sp, sp, #176\n"
        "  stp x19, x20, [sp, #0]\n"
        "  stp x21, x22, [sp, #16]\n"
        "  stp x23, x24, [sp, #32]\n"
        "  stp x25, x26, [sp, #48]\n"
        "  stp x27, x28, [sp, #64]\n"
        "  stp x29, x30, [sp, #80]\n"
        "  stp d8, d9, [sp, #96]\n"
        "  stp d10, d11, [sp, #112]\n"
        "  stp d12, d13, [sp, #128]\n"
        "  stp d14, d15, [sp, #144]\n"
        "  mov x2, sp\n"
        "  str x2, [x0]\n"
        "  mov sp, x1\n"
        "  ldp x19, x20, [sp, #0]\n"
        "  ldp x21, x22, [sp, #16]\n"
        "  ldp x23, x24, [sp, #32]\n"
        "  ldp x25, x26, [sp, #48]\n"
        "  ldp x27, x28, [sp, #64]\n"
        "  ldp x29, x30, [sp, #80]\n"
        "  ldp d8, d9, [sp, #96]\n"
        "  ldp d10, d11, [sp, #112]\n"
        "  ldp d12, d13, [sp, #128]\n"
        "  ldp d14, d15, [sp, #144]\n"
        "  add sp, sp, #176\n"
        "  ret\n" ZX_SWITCH_END);

static void *context_make(void *stack, size_t size, void (*entry)(void)) {
  uintptr_t top = ((uintptr_t)stack + size) & ~(uintptr_t)15;
  uint64_t *sp = (uint64_t *)(top - 176);
  memset(sp, 0, 176);
  sp[11] = (uint64_t)(uintptr_t)entry;
  return sp;
}

#elif defined(__arm__)

/* Save d8-d15 when the target can use FP registers, including softfp.
 * Pure software floating point has only the ten core register slots. */
#if defined(__ARM_FP) && __ARM_FP
#define ZX_ARM_SAVE_FP "  vpush {d8-d15}\n"
#define ZX_ARM_LOAD_FP "  vpop {d8-d15}\n"

enum { ARM_CONTEXT_WORDS = 10 + 16 };
#else
#define ZX_ARM_SAVE_FP ""
#define ZX_ARM_LOAD_FP ""

enum { ARM_CONTEXT_WORDS = 10 };
#endif

__asm__(".text\n"
        ".syntax unified\n"
        ".arm\n" ZX_SWITCH_BEGIN "  push {r4-r12, lr}\n" ZX_ARM_SAVE_FP
        "  str sp, [r0]\n"
        "  mov sp, r1\n" ZX_ARM_LOAD_FP "  pop {r4-r12, lr}\n"
        "  bx lr\n" ZX_SWITCH_END);

static void *context_make(void *stack, size_t size, void (*entry)(void)) {
  uintptr_t top = ((uintptr_t)stack + size) & ~(uintptr_t)7;
  uint32_t *sp = (uint32_t *)top - ARM_CONTEXT_WORDS;
  memset(sp, 0, ARM_CONTEXT_WORDS * sizeof *sp);
  sp[ARM_CONTEXT_WORDS - 1] = (uint32_t)(uintptr_t)entry;
  return sp;
}

#else
#error "Stackful fibers need a context switch for this architecture"
#endif

#if !defined(__EMSCRIPTEN__) || defined(ZX_NO_WAITS)
void zx_context_dispose_caller(void *context) {
  (void)context;
}
#endif

#if !defined(_WIN32) && !defined(ZX_NO_WAITS)
void zx_context_create(ZxContext *context, size_t size, size_t guard,
                       void (*entry)(void)) {
#ifdef __EMSCRIPTEN__
  (void)guard;
  /* Compiled code forms addresses in a frame with OR, which needs this alignment;
     malloc promises only 8 bytes. */
  void *stack = aligned_alloc(16, size);
  if (!stack) {
    zx_error("cannot allocate a coroutine stack");
  }
#else
  void *stack = mmap(NULL, size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1, 0);
  if (stack == MAP_FAILED) {
    zx_error("cannot allocate a coroutine stack");
  }
  if (mprotect(stack, guard, PROT_NONE)) {
    munmap(stack, size);
    zx_error("cannot guard a coroutine stack");
  }
#endif
  context->stack = stack;
  context->saved = context_make(stack, size, entry);
}

void zx_context_dispose(ZxContext *context, size_t size) {
  if (context->stack) {
#ifdef __EMSCRIPTEN__
    (void)size;
    zx_context_dispose_caller(context->saved);
    free(context->stack);
#else
    munmap(context->stack, size);
#endif
  }
}
#endif

#ifndef __wasm__
void zx_context_stack(uintptr_t *low, uintptr_t *high) {
  *low = *high = 0;
#if defined(_WIN32)
  ULONG_PTR bottom = 0, top = 0;
  GetCurrentThreadStackLimits(&bottom, &top);
  *low = bottom;
  *high = top;
#elif defined(__APPLE__)
  pthread_t self = pthread_self();
  *high = (uintptr_t)pthread_get_stackaddr_np(self);
  *low = *high - pthread_get_stacksize_np(self);
#elif defined(__linux__)
  if (getpid() == gettid()) {
    /* The kernel grows the main stack down to its limit, from the program's name
       at its top. */
    struct rlimit limit;
    uintptr_t top = getauxval(AT_EXECFN);
    if (top && !getrlimit(RLIMIT_STACK, &limit)) {
      uintptr_t most = (uintptr_t)64 << 20;
      *high = top;
      *low = top - (limit.rlim_cur < most ? (uintptr_t)limit.rlim_cur : most);
    }
    return;
  }
  pthread_attr_t attributes;
  if (!pthread_getattr_np(pthread_self(), &attributes)) {
    void *stack = NULL;
    size_t size = 0;
    if (!pthread_attr_getstack(&attributes, &stack, &size)) {
      *low = (uintptr_t)stack;
      *high = *low + size;
    }
    pthread_attr_destroy(&attributes);
  }
#endif
}
#endif

#ifdef ZX_MEMORY_GUARDED
/*
 * Linear memory reserves the whole range that a 32-bit address plus the
 * widest access can reach. Pages past the array stay inaccessible, so an
 * access outside it faults at the instruction that made it. The handler
 * recognizes faults inside a reservation and ends that program; it hands
 * every other fault to the handler that was installed before.
 */
enum { MEMORY_GUARD = 65536 };

#define MEMORY_SPAN ((size_t)0x100000000 + MEMORY_GUARD)

typedef struct Reservation {
  struct Reservation *next;
  _Atomic(uintptr_t) base;
  _Atomic(ZxMemory *) memory;
  atomic_int used;
} Reservation;

/* Entries are reused and never freed, so the handler can always walk them. */
static _Atomic(Reservation *) reservations;

static ZxMemory *reservation_owner(uintptr_t at) {
  for (Reservation *e = atomic_load(&reservations); e; e = e->next) {
    uintptr_t base = atomic_load(&e->base);
    if (base && at - base < MEMORY_SPAN) {
      return atomic_load(&e->memory);
    }
  }
  return NULL;
}

#ifdef _WIN32
/* Runs on the faulting stack, whose alignment depends on the instruction. */
static __attribute__((force_align_arg_pointer, noreturn)) void
fault_trap(ZxMemory *memory) {
  zx_memory_trap(memory);
}

/* Continue as if the faulting instruction had called fault_trap. A trap must
   not unwind the frames of the exception dispatcher itself. */
static LONG CALLBACK memory_fault(EXCEPTION_POINTERS *fault) {
  const EXCEPTION_RECORD *record = fault->ExceptionRecord;
  ZxMemory *memory = record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
                             record->NumberParameters > 1
                         ? reservation_owner(record->ExceptionInformation[1])
                         : NULL;
  if (!memory) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  CONTEXT *context = fault->ContextRecord;
  context->Rsp -= sizeof(DWORD64);
  *(DWORD64 *)context->Rsp = context->Rip;
  context->Rcx = (uintptr_t)memory;
  context->Rip = (uintptr_t)fault_trap;
  return EXCEPTION_CONTINUE_EXECUTION;
}

static BOOL CALLBACK install_handler(INIT_ONCE *once, void *parameter, void **result) {
  (void)once;
  (void)parameter;
  (void)result;
  return AddVectoredExceptionHandler(1, memory_fault) != NULL;
}

static int span_open(void **base) {
  static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
  if (!InitOnceExecuteOnce(&once, install_handler, NULL, NULL)) {
    return 0;
  }
  *base = VirtualAlloc(NULL, MEMORY_SPAN, MEM_RESERVE, PAGE_NOACCESS);
  return *base != NULL;
}

static int span_commit(void *base, size_t from, size_t to) {
  return VirtualAlloc((char *)base + from, to - from, MEM_COMMIT, PAGE_READWRITE) !=
         NULL;
}

static void span_close(void *base) {
  VirtualFree(base, 0, MEM_RELEASE);
}
#else
static struct sigaction previous_segv, previous_bus;
static int handler_installed;

static void memory_fault(int number, siginfo_t *info, void *context) {
  /* A positive code means that the processor raised the signal. The fault then
     came from guest code at a load or store, never from the C library, so
     ordinary functions may run here. The signal stays unblocked (SA_NODEFER)
     because a trap does not return. */
  ZxMemory *memory =
      info->si_code > 0 ? reservation_owner((uintptr_t)info->si_addr) : NULL;
  if (memory) {
    zx_memory_trap(memory);
  }
  const struct sigaction *previous = number == SIGBUS ? &previous_bus : &previous_segv;
  if (previous->sa_flags & SA_SIGINFO) {
    previous->sa_sigaction(number, info, context);
  } else if (previous->sa_handler == SIG_DFL || previous->sa_handler == SIG_IGN) {
    /* Returning repeats the access and lets the system end the process. */
    signal(number, SIG_DFL);
  } else {
    previous->sa_handler(number);
  }
}

static void install_handler(void) {
  struct sigaction action = {0};
  action.sa_sigaction = memory_fault;
  action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigemptyset(&action.sa_mask);
  handler_installed = !sigaction(SIGSEGV, &action, &previous_segv) &&
                      !sigaction(SIGBUS, &action, &previous_bus);
}

static int span_open(void **base) {
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, install_handler);
  if (!handler_installed) {
    return 0;
  }
  *base = mmap(NULL, MEMORY_SPAN, PROT_NONE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  return *base != MAP_FAILED;
}

static int span_commit(void *base, size_t from, size_t to) {
  return !mprotect((char *)base + from, to - from, PROT_READ | PROT_WRITE);
}

static void span_close(void *base) {
  munmap(base, MEMORY_SPAN);
}
#endif

static int reservation_take(ZxMemory *m, uintptr_t base) {
  Reservation *e = atomic_load(&reservations);
  for (; e; e = e->next) {
    int unused = 0;
    if (atomic_compare_exchange_strong(&e->used, &unused, 1)) {
      break;
    }
  }
  if (!e) {
    e = calloc(1, sizeof *e);
    if (!e) {
      return 0;
    }
    atomic_store(&e->used, 1);
    e->next = atomic_load(&reservations);
    while (!atomic_compare_exchange_weak(&reservations, &e->next, e)) {
    }
  }
  atomic_store(&e->memory, m);
  atomic_store(&e->base, base);
  return 1;
}

int zx_memory_reserve(ZxMemory *m) {
  void *base;
  if (m->base) {
    return 1;
  }
  if (!span_open(&base)) {
    return 0;
  }
  if (!reservation_take(m, (uintptr_t)base)) {
    span_close(base);
    return 0;
  }
  m->base = base;
  return 1;
}

/* Fresh pages read as zero. */
int zx_memory_commit(ZxMemory *m, uint32_t size) {
  return zx_memory_reserve(m) && span_commit(m->base, m->size, size);
}

#endif

#ifdef ZX_MEMORY_DISCARD
/* Linux drops the pages at once and reads zeros there later. */
int zx_memory_discard(ZxMemory *m, uint32_t address, uint32_t bytes) {
  unsigned char *block = m->base + address;
  long page = sysconf(_SC_PAGESIZE);
  if (page <= 0 || (page & (page - 1)) || bytes < 2 * (uint64_t)page) {
    return 0;
  }
  size_t head = -(uintptr_t)block & (size_t)(page - 1);
  size_t whole = (bytes - head) & ~(size_t)(page - 1);
  if (madvise(block + head, whole, MADV_DONTNEED)) {
    return 0;
  }
  memset(block, 0, head);
  memset(block + head + whole, 0, bytes - head - whole);
  return 1;
}
#endif

#ifdef ZX_MEMORY_GUARDED
/* Keep both header words mapped. In a free block the high bits of the
   class word count discarded bytes ending at the last page boundary.
   Allocation resets this word, so a second trim only releases new pages. */
int zx_memory_trim(ZxMemory *m, uint32_t pad) {
#ifdef _WIN32
  SYSTEM_INFO info;
  GetSystemInfo(&info);
  uint32_t page = info.dwPageSize;
#else
  long size = sysconf(_SC_PAGESIZE);
  if (size <= 0 || size > UINT32_MAX) {
    return 0;
  }
  uint32_t page = (uint32_t)size;
#endif
  if (page < 32 || (page & (page - 1))) {
    return 0;
  }
#ifdef __GLIBC__
  /* Texts and pictures on their way to the host lived in its own heap. */
  malloc_trim(pad);
#endif
  int released = 0;
  for (uint32_t c = zx_memory_class(page); c < 32; c++) {
    uint32_t capacity = UINT32_C(1) << c;
    uint32_t remaining = m->top / capacity;
    for (uint32_t at = m->bins[c]; at; at = zx_memory_word(m, at - 4)) {
      zx_memory_check(m, at, capacity);
      uint32_t header = zx_memory_word(m, at - 8);
      if (!remaining-- || (header & 31) != c) {
        zx_memory_trap(m);
      }
      uint32_t end = at + capacity;
      uint64_t first = at;
      if (end == m->top) {
        first += pad;
      }
      first = (first + page - 1) & ~(uint64_t)(page - 1);
      end -= end % page;
      uint32_t discarded = header & ~31u;
      if (first + discarded >= end) {
        continue;
      }
      size_t bytes = end - first - discarded;
#ifdef _WIN32
      if (!VirtualAlloc(m->base + first, bytes, MEM_RESET, PAGE_READWRITE)) {
#else
      if (madvise(m->base + first, bytes, MADV_DONTNEED) != 0) {
#endif
        continue;
      }
      zx_memory_set_word(m, at - 8, c | (uint32_t)(end - first));
      released = 1;
    }
  }

  return released;
}

void zx_memory_release(ZxMemory *m) {
  if (!m->base) {
    return;
  }
  for (Reservation *e = atomic_load(&reservations); e; e = e->next) {
    if (atomic_load(&e->base) == (uintptr_t)m->base) {
      atomic_store(&e->base, 0);
      span_close(m->base);
      atomic_store(&e->used, 0);
      break;
    }
  }
  m->base = NULL;
}
#endif
