/* In place of pattern.c and PCRE2, in a program that uses no patterns. Only an
 * image that it opens after all can call these. */
#include "runtime.h"

static _Noreturn void missing(void) {
  zx_error("this program was built without text patterns (PCRE2), which the image it "
           "opened needs");
}

ZxValue zx_pattern_compile(ZxRuntime *r, const ZxValue *args, size_t n) {
  (void)r;
  (void)args;
  (void)n;
  missing();
}

ZxValue zx_pattern_match(ZxRuntime *r, const ZxValue *args, size_t n) {
  (void)r;
  (void)args;
  (void)n;
  missing();
}
