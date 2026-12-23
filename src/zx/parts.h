#ifndef ZX_PARTS_H
#define ZX_PARTS_H
/* Marks code that only some programs need. A web build knows its program and cuts
 * what that cannot reach out of the engine (tools/web/parts.ts). Everywhere else a mark
 * is nothing, and everything exists.
 *
 * ZX_ONLY_...: the code behind it runs only with this operation, built-in function,
 * method or kind of value. ZX_MAKES_...: the code behind it makes such a value, or a
 * built-in function that the image need not name. ZX_EXISTS and ZX_USES_... ask whether
 * anything does. A program that reaches a missing part stops with an error. */
#ifdef ZX_PARTS
/* A store of a constant stays where it is and is easy to find in the finished code. As
 * it is written here, the compiler does not put two of them together. */
#define ZX_PART_MARK(rule, first, last)                                                \
  ({                                                                                   \
    __asm__ volatile("i32.const 0\n i32.const %0\n i32.store 0" ::"i"(                 \
        0x5a000000 | (rule) << 20 | (first) << 8 | ((last) - (first))));               \
  })
/* No memory has these addresses. The tool puts the answer in place of the load. */
#define ZX_PART_ASK(number) (*(const volatile unsigned char *)(0x5a800000 + (number)))
#define ZX_EXISTS(kind) ZX_PART_ASK(kind)
#define ZX_USES_BUILTIN(id) ZX_PART_ASK(0x1000 + (id))
#define ZX_USES_METHOD(core) ZX_PART_ASK(0x2000 + (core))
/* Not reached unless the condition holds, which asks one of these. */
#define ZX_ONLY_IF(condition) ((condition) ? (void)0 : ZX_PART_MARK(1, 0xffe, 0xffe))
/* C code that takes a built-in function makes it. */
#define zx_builtin(r, id)                                                              \
  (ZX_PART_MARK(5, __builtin_choose_expr(__builtin_constant_p(id), id, 0xfff),         \
                __builtin_choose_expr(__builtin_constant_p(id), id, 0xfff)),           \
   (zx_builtin)(r, id))
#else
#define ZX_PART_MARK(rule, first, last) ((void)0)
#define ZX_EXISTS(kind) 1
#define ZX_USES_BUILTIN(id) 1
#define ZX_USES_METHOD(core) 1
#define ZX_ONLY_IF(condition) ((void)0)
#endif

enum {
  ZX_PART_BIG,
  ZX_PART_SYMBOL,
  ZX_PART_VIEW,   /* Numeric arrays and their buffers. */
  ZX_PART_TABLE,  /* Map, Set and the weak ones. */
  ZX_PART_EXOTIC, /* Objects that delegate their operations. */
  ZX_PART_POWER,  /* x to the power of y. */
  ZX_PART_LIVE,   /* Functions or loops that can get busy enough to translate. */
  ZX_PART_REALM,  /* Programs with standard objects of their own. */
  ZX_PART_HOSTED  /* Values that a page and its program exchange. */
};

#define ZX_ONLY_OPERATION(op) ZX_PART_MARK(0, op, op)
#define ZX_ONLY_BUILTIN(id) ZX_PART_MARK(1, id, id)
#define ZX_ONLY_BUILTINS(first, last) ZX_PART_MARK(1, first, last)
#define ZX_ONLY_METHOD(core) ZX_PART_MARK(2, core, core)
#define ZX_ONLY_METHODS(first, last) ZX_PART_MARK(2, first, last)
#define ZX_ONLY_WITH(kind) ZX_PART_MARK(3, kind, kind)
#define ZX_MAKES(kind) ZX_PART_MARK(7, kind, kind)
#define ZX_MAKES_BUILTIN(id) ZX_PART_MARK(5, id, id)
#define ZX_MAKES_BUILTINS(first, last) ZX_PART_MARK(5, first, last)
#define ZX_MAKES_ANY_BUILTIN() ZX_PART_MARK(5, 0xfff, 0xfff)
#endif
