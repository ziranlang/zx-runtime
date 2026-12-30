#ifndef ZIRAN_ZX_ROOTS_H
#define ZIRAN_ZX_ROOTS_H

/* ZX_MEMORY_ROOTS, for a program that collects objects in its own linear memory: the
   words in one range of addresses that the running program still holds outside of its
   blocks. They are in the registers of interpreted functions, in the registers and
   stack frames of compiled ones, on the shadow stacks of all fibers and in module
   slots. A register of compiled code tells no type, so the result can hold a number
   that only looks like an address, never the other way around. */

#include "context.h"
#include "memory.h"
#include "opcodes.h"
#include <stddef.h>

#ifndef ZX_ROOTS_UNKNOWN
typedef struct {
  const ZxMemory *memory;
  uint32_t low, room; /* The range of addresses. */
  uint32_t to, capacity, count, last;
} RootSearch;

static inline void root_found(RootSearch *s, uint32_t address) {
  if (address - s->low >= s->room || address == s->last) {
    return;
  }
  if (s->count < s->capacity) {
    memcpy(s->memory->base + s->to + (size_t)s->count * 4, &address, 4);
  }
  s->count++;
  s->last = address;
}

/* Reads the words from FROM up to END. An address can be a word, the pointer that
   compiled code made of it, or the number of a tagged value. */
#if defined(__has_attribute)
#if __has_attribute(no_sanitize)
__attribute__((no_sanitize("address")))
#endif
#endif
static void
root_range(RootSearch *s, uintptr_t from, uintptr_t end) {
  uintptr_t base = (uintptr_t)s->memory->base;
  for (from = (from + 7) & ~(uintptr_t)7; from + 8 <= end; from += 8) {
    const uint32_t *half = (const uint32_t *)from;
    root_found(s, half[0]);
    root_found(s, half[1]);
#if UINTPTR_MAX > UINT32_MAX
    uint64_t word = (uint64_t)half[0] | (uint64_t)half[1] << 32;
    if (word - base <= UINT32_MAX) {
      root_found(s, (uint32_t)(word - base));
      continue;
    }
    double number;
    memcpy(&number, half, 8);
    if (number >= s->low && number <= UINT32_MAX) {
      root_found(s, (uint32_t)number);
    }
#else
    root_found(s, half[0] - (uint32_t)base);
    root_found(s, half[1] - (uint32_t)base);
    double number;
    memcpy(&number, half, 8);
    if (number >= s->low && number <= UINT32_MAX) {
      root_found(s, (uint32_t)number);
    }
#endif
  }
}

/* The value stack and the shadow stack of an execution that began at BASE. */
static void root_execution(RootSearch *s, const ZxRuntime *r, const ZxFrame *frame,
                           const ZxStackChunk *base, const ZxStackChunk *stack,
                           uint32_t memory_stack, uint32_t memory_limit,
                           uint32_t memory_bytes) {
  for (const ZxStackChunk *chunk = stack ? base : NULL; chunk; chunk = chunk->next) {
    uintptr_t start = (uintptr_t)chunk->values,
              end = (uintptr_t)(chunk->values + chunk->used);
    /* Callers lie below their callees in a chunk. Inspect only the ordinary
       interpreter's register windows. Keep the full scan for everything else. */
    for (const ZxFrame *f = frame; f; f = f->parent) {
      uintptr_t at = (uintptr_t)f->registers;
      if (!f->root_pc || at < start || at >= end ||
          f->nregisters > (end - at) / sizeof(ZxValue)) {
        continue;
      }
      const ZxFunction *fn = r->program.functions + f->closure.heap->function;
      if (fn->registers != f->nregisters) {
        continue;
      }
      uint64_t *live = zx_call_roots(fn, f->root_pc - 1);
      if (!live) {
        continue;
      }
      root_range(s, at + f->nregisters * sizeof(ZxValue), end);
      for (uint32_t i = 0; i < f->nregisters; i++) {
        if ((live[i / 64] >> (i % 64)) & 1) {
          root_range(s, (uintptr_t)(f->registers + i),
                     (uintptr_t)(f->registers + i + 1));
        }
      }
      free(live);
      end = at;
    }
    root_range(s, start, end);
    if (chunk == stack) {
      break;
    }
  }
  if (memory_limit) {
    uintptr_t memory = (uintptr_t)s->memory->base;
    uint32_t bytes = memory_bytes ? memory_bytes : ZX_MEMORY_STACK;
    root_range(s, memory + memory_stack, memory + memory_limit - ZX_MEMORY_RED + bytes);
  }
}

static uintptr_t root_stack_end(const ZxFiber *fiber) {
  if (fiber) {
    return (uintptr_t)fiber->context.stack + ZX_FIBER_STACK_BYTES;
  }
  uintptr_t low = 0, high = 0;
  zx_context_stack(&low, &high);
  return high;
}

/* The space between two ordinary interpreter activations at a direct call
   holds dispatch scratch, including spills from previous instructions. The
   caller's arguments and all live registers are on the value stack. Never
   cross a native, provider or indirect call. Compiled code can enter typed
   functions without frames, after installing the linear memory globals. */
static void root_host_stack(RootSearch *s, const ZxRuntime *r, const ZxFrame *frame,
                            uintptr_t from, uintptr_t end) {
  /* A provider can reenter the interpreter with a guest address in a
     callee-saved register. Any younger call can spill that register. */
  for (const ZxFrame *f = frame; f; f = f->parent) {
    if (f->native) {
      root_range(s, from, end);
      return;
    }
  }
  if (!s->memory->globals) {
    for (const ZxFrame *child = frame; child && child->parent; child = child->parent) {
      const ZxFrame *parent = child->parent;
      uintptr_t low = (uintptr_t)child, high = (uintptr_t)parent;
      if (!child->root_pc || !parent->root_pc || low < from || high <= low ||
          high > end || high - low < sizeof *child) {
        continue;
      }
      const ZxFunction *f = r->program.functions + parent->closure.heap->function;
      if (!f->decoded || !f->code || parent->root_pc > f->length || f->native ||
          f->result == ZX_RESULT_ASYNC) {
        continue;
      }
      const ZxInstruction *call = f->code + parent->root_pc - 1;
      const ZxFunction *callee = r->program.functions + child->closure.heap->function;
      if (call->op == ZX_OP_DIRECT && call->count >= 2 &&
          call->args[1] == child->closure.heap->function && callee->decoded &&
          !callee->native && callee->result != ZX_RESULT_ASYNC) {
        root_range(s, from, low + sizeof *child);
        from = high;
      }
    }
  }
  root_range(s, from, end);
}

static __attribute__((noinline)) void root_running(RootSearch *s, const ZxRuntime *r,
                                                   uintptr_t end) {
  root_host_stack(s, r, r->frame, zx_stack_end(), end);
}

uint32_t zx_memory_roots(ZxMemory *m, uint32_t bounds, uint32_t to, uint32_t capacity) {
  ZxRuntime *r = (ZxRuntime *)(void *)((char *)m - offsetof(ZxRuntime, memory));
  zx_memory_check(m, bounds, 8);
  if (capacity) {
    zx_memory_check(m, to, (uint64_t)capacity * 4);
  }
  uintptr_t main_end = root_stack_end(NULL);
  if (!main_end) {
    return UINT32_MAX;
  }
  uint32_t low = zx_memory_word(m, bounds), high = zx_memory_word(m, bounds + 4);
  RootSearch search = {m, low, high > low ? high - low : 0, to, capacity, 0, 0};
  /* The registers that a call keeps can hold values of the functions below. */
  uintptr_t kept[12] = {0};
#if defined(__ZIRAN__)
  __builtin_saved_registers(kept);
#elif defined(__x86_64__)
  __asm__ volatile("movq %%rbx, (%0)\n movq %%rbp, 8(%0)\n movq %%r12, 16(%0)\n"
                   " movq %%r13, 24(%0)\n movq %%r14, 32(%0)\n movq %%r15, 40(%0)"
                   :
                   : "r"(kept)
                   : "memory");
#elif defined(__aarch64__)
  __asm__ volatile("stp x19, x20, [%0]\n stp x21, x22, [%0, #16]\n"
                   " stp x23, x24, [%0, #32]\n stp x25, x26, [%0, #48]\n"
                   " stp x27, x28, [%0, #64]\n str x29, [%0, #80]"
                   :
                   : "r"(kept)
                   : "memory");
#elif defined(__arm__)
  __asm__ volatile("str r4, [%0]\n str r5, [%0, #4]\n str r6, [%0, #8]\n"
                   " str r7, [%0, #12]\n str r8, [%0, #16]\n str r9, [%0, #20]\n"
                   " str r10, [%0, #24]\n str r11, [%0, #28]"
                   :
                   : "r"(kept)
                   : "memory");
#else
  __asm__ volatile("movl %%ebx, (%0)\n movl %%esi, 4(%0)\n movl %%edi, 8(%0)\n"
                   " movl %%ebp, 12(%0)"
                   :
                   : "r"(kept)
                   : "memory");
#endif
  root_range(&search, (uintptr_t)kept, (uintptr_t)(kept + 12));
  root_running(&search, r, running ? root_stack_end(running) : main_end);
  root_execution(&search, r, r->frame, r->stack_base, r->stack, m->stack,
                 m->stack_limit, m->stack_bytes);
  /* A fiber that runs holds what waits below it. */
  for (const ZxFiber *f = running; f; f = f->outer) {
    root_host_stack(&search, r, f->frame, (uintptr_t)f->caller,
                    f->outer ? root_stack_end(f->outer) : main_end);
  }
  for (const ZxFiber *f = r->fibers; f; f = f->next) {
    root_execution(&search, r, f->frame, f->base, f->stack, f->memory_stack,
                   f->memory_limit, f->memory_bytes);
    const ZxFiber *active = running;
    while (active && active != f) {
      active = active->outer;
    }
    if (!active) {
      root_host_stack(&search, r, f->frame, (uintptr_t)f->context.saved,
                      root_stack_end(f));
    }
  }
  for (uint32_t i = 0; i < r->program.module_count; i++) {
    const ZxModule *module = r->program.modules + i;
    if (module->globals) {
      root_range(&search, (uintptr_t)module->globals,
                 (uintptr_t)(module->globals + module->slots));
    }
  }
  return search.count;
}
#endif
#endif
