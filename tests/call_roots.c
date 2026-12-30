#include "zx/opcodes.h"
#include "zx/runtime.h"
#include <assert.h>
#include <stdlib.h>

/* At the call, keep the argument, both continuations and a register read on
   the next loop iteration. The previous result and unused temporaries die. */
int main(void) {
  ZxInstruction code[] = {
      {ZX_OP_GLOBAL_SET, 3, (uint32_t[]){0, 0, 65}},
      {ZX_OP_DIRECT, 3, (uint32_t[]){0, 0, 1}},
      {ZX_OP_BRANCH, 2, (uint32_t[]){2, 5}},
      {ZX_OP_BRANCH, 2, (uint32_t[]){0, 0}},
      {ZX_OP_RETURN, 1, (uint32_t[]){3}},
      {ZX_OP_RETURN, 1, (uint32_t[]){4}},
  };
  ZxFunction f = {.decoded = 1, .registers = 70, .length = 6, .code = code};
  uint64_t *live = zx_call_roots(&f, 1);
  assert(live && live[0] == 0x1e && live[1] == 2);
  free(live);

  /* An indirect call reads the function operand too. A register overwritten
     before a back edge no longer carries its old value into the next turn. */
  code[1] = (ZxInstruction){ZX_OP_CALL, 3, (uint32_t[]){65, 6, 1}};
  live = zx_call_roots(&f, 1);
  assert(live && live[0] == 0x5f && !live[1]);
  free(live);
  assert(!zx_call_roots(&f, 2));
  f.debug_scope = (uint32_t[]){0};
  assert(!zx_call_roots(&f, 1));
  return 0;
}
