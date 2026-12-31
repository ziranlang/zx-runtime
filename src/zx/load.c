#include "heap.h"
#include "image.h"
#include "opcodes.h"
#include "runtime.h"
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  const unsigned char *data;
  size_t length, at;
} Reader;

static void *alloc(size_t n, size_t width) {
  if (width && n > SIZE_MAX / width) {
    zx_error("image size overflow");
  }
  void *p = calloc(n ? n : 1, width);
  if (!p) {
    zx_error("out of memory");
  }
  return p;
}

/* What is known about the age of an image that this runner refuses. */
typedef enum { IMAGE_OLDER, IMAGE_NEWER, IMAGE_UNCLEAR } ImageAge;

/* Says what the person who opens the app can do. The exact fault follows, and the
 * file is only called older when it uses something that has been retired: any other
 * fault can mean real damage. */
static _Noreturn void refuse_image(ImageAge age, const char *format, ...) {
  static const char *const advice[] = {
      [IMAGE_OLDER] =
          "this app was built with an older Ziran. Update the app, or build "
          "it again with ziran build",
      [IMAGE_NEWER] = "this app was built with a newer Ziran, or its file is damaged. "
                      "Update Ziran, or get the app again",
      [IMAGE_UNCLEAR] =
          "this app's file is damaged, or it was built with another Ziran. "
          "Update the app, or build it again with ziran build",
  };
  char fault[256];
  va_list arguments;
  va_start(arguments, format);
  vsnprintf(fault, sizeof fault, format, arguments);
  va_end(arguments);
  zx_error("%s (%s)", advice[age], fault);
}

static void check_magic(const unsigned char *bytes, size_t size) {
  if (zx_image_has_magic(bytes, size)) {
    return;
  }
  if (size < 4 || memcmp(bytes, ZX_IMAGE_MAGIC, 2)) {
    zx_error("this file is not a Ziran app (expected a ZX01 image)");
  }
  if (!memcmp(bytes, ZX_IMAGE_MAGIC, 4)) {
    refuse_image(IMAGE_UNCLEAR, "truncated ZX image");
  }
  refuse_image(IMAGE_UNCLEAR, "expected a ZX01 image, rebuild from source");
}

static uint32_t word(Reader *r) {
  if (r->length - r->at < 4) {
    refuse_image(IMAGE_UNCLEAR, "truncated ZX image");
  }
  const unsigned char *p = r->data + r->at;
  r->at += 4;
  return zx_image_word(p);
}

#include "read01.h"

void zx_load(ZxRuntime *r, const unsigned char *bytes, size_t size) {
  zx_load_image(r, bytes, size, NULL, NULL);
}

void zx_load_with_layout(ZxRuntime *r, const unsigned char *bytes, size_t size,
                         ZxImageLayout *layout) {
  zx_load_image(r, bytes, size, layout, NULL);
}

void zx_load_image(ZxRuntime *r, const unsigned char *bytes, size_t size,
                   ZxImageLayout *layout, const ZxImageBindings *bindings) {
  if (r->heap_count || r->program.modules) {
    zx_error("runtime already has a program");
  }
  Reader in = {bytes, size, 0};
  if (layout) {
    *layout = (ZxImageLayout){0};
  }
  check_magic(bytes, size);
  trusted01 = 0;
  load01(r, &in, layout, bindings, DECODE_ALL01);
}

static void load_resident(ZxRuntime *r, const unsigned char *bytes, size_t size,
                          const ZxImageBindings *bindings, int trusted, int lazy) {
  if (r->heap_count || r->program.modules) {
    zx_error("runtime already has a program");
  }
  check_magic(bytes, size);
  Reader in = {bytes, size, 0};
  r->program.mapped = bytes;
  r->program.mapped_size = size;
  trusted01 = trusted;
  load01(r, &in, NULL, bindings, lazy);
  /* Trust covers only the eager header pass. A body decodes on its first
     call, and a launch record may vouch for an image whose unused bodies
     were never decoded, so every body decode runs its checks. */
  trusted01 = 0;
}

void zx_load_static(ZxRuntime *r, const unsigned char *bytes, size_t size) {
  load_resident(r, bytes, size, NULL, 0, DECODE_ALL01);
}

void zx_load_indexed_providers(ZxRuntime *r, const unsigned char *bytes, size_t size) {
  load_resident(r, bytes, size, NULL, 0, DECODE_INDEXED01);
}

void zx_load_providers(ZxRuntime *r, const unsigned char *bytes, size_t size) {
  load_resident(r, bytes, size, NULL, 0, DECODE_PROVIDERS01);
}

void zx_load_resident(ZxRuntime *r, const unsigned char *bytes, size_t size,
                      const ZxImageBindings *bindings) {
  load_resident(r, bytes, size, bindings, 0, DECODE_INITIALIZERS01);
}

void zx_load_resident_trusted(ZxRuntime *r, const unsigned char *bytes, size_t size,
                              const ZxImageBindings *bindings) {
  /* An earlier launch has checked the initializers. They decode on their first call. */
  load_resident(r, bytes, size, bindings, 1, DECODE_INDEXED01);
}

#ifndef ZX_PORTABLE
#include "../platform/image_file.h"
#endif

/* Decodes an undecoded resident-image function before its first call runs
   it. The gate keeps concurrent first calls from decoding twice: the winner
   decodes under its own protection frame so a failure releases the gate, and
   waiters spin only for the short, guest-code-free decode. A function returns
   from here decoded or not at all: after a failure each waiter decodes it
   again and reports the failure itself. */
void zx_lazy_function(ZxRuntime *r, uint32_t index) {
  ZxProgram *p = &r->program;
  if (!p->reader) {
    return;
  }
  ZxFunction *f = &p->functions[index];
  for (;;) {
    uint32_t state = 0;
    if (__atomic_compare_exchange_n(&f->decode_gate, &state, 1, 0, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE)) {
      ZxFunction before = *f;
      if (!zx_protected_lazy_decode(r, index)) {
        /* The last checks run on the decoded code. Forget it, so that the next
           call decodes from the start. */
        free(f->code);
        free(f->code_lines);
        free(f->types);
        f->code = NULL;
        f->code_lines = NULL;
        f->types = NULL;
        f->length = before.length;
        f->registers = before.registers;
        f->locals = before.locals;
        f->decoded = before.decoded;
        f->packed_operands = before.packed_operands;
        f->captures = before.captures;
        f->result = before.result;
        __atomic_store_n(&f->decode_gate, 0, __ATOMIC_RELEASE);
        zx_reraise();
      }
      __atomic_store_n(&f->body, 0, __ATOMIC_RELEASE);
      __atomic_store_n(&f->decode_gate, 2, __ATOMIC_RELEASE);
      return;
    }
    if (state == 2) {
      return;
    }
#if defined(_WIN32)
    Sleep(0);
#elif !defined(__EMSCRIPTEN__) && !defined(ZX_PORTABLE)
    sched_yield();
#endif
  }
}

/* The raw first-call decode, run under the gate by zx_lazy_function. */
void zx_decode_function(ZxRuntime *r, uint32_t index) {
  if (!r->steps || !r->steps->restore_body || !r->steps->restore_body(r, index)) {
    decode_function01(r, index);
  }
}

/* Frees the retained decode tables and releases the resident mapping. */
void zx_image_release(ZxProgram *p) {
  if (p->reader) {
    ZxImageReader *reader = p->reader;
    free_scratch01(&reader->scratch);
    free(reader->binding_bits);
    for (uint32_t i = 0; i < reader->sig_count; i++) {
      free(reader->sig[i].parameters);
      free(reader->sig[i].signature);
    }
    free(reader->sig);
    free(reader->imports);
    free(reader->blobs);
    free(reader);
    p->reader = NULL;
  }
  if (p->mapped && p->release_image) {
    p->release_image(p->mapped, p->mapped_size);
  }
  p->mapped = NULL;
  p->mapped_size = 0;
  p->release_image = NULL;
}

int zx_image_is_library(const ZxRuntime *r) {
  const ZxProgram *p = &r->program;
  const ZxModule *root = &p->modules[p->root];
  if (p->entry >= 0 || p->view >= 0 || !root->export_count) {
    return 0;
  }
  const ZxExport *item = root->exports;
  if (root->export_count != 1 || !equal01(p->strings[item->name], "default")) {
    return 1;
  }
  /* A script can reserve a default result slot even when it returns nothing.
   * Only an assignment publishes that slot as a library value. */
  const ZxFunction *init = &p->functions[root->init];
  for (uint32_t i = 0; i < init->length; i++) {
    const ZxInstruction *op = &init->code[i];
    if (op->op == ZX_OP_GLOBAL_SET && op->args[0] == p->root &&
        op->args[1] == item->slot) {
      return 1;
    }
  }
  return 0;
}

void zx_initialize(ZxRuntime *r) {
  if (r->initialized) {
    return;
  }
  r->initialized = 1;
  /* Initializers can append modules (runtime loading compiles new chunks
   * into the running program), so only the modules present now initialize
   * here; appended chunks run through their own closures instead. */
  uint32_t count = r->program.module_count;
  for (uint32_t i = 0; i < count; i++) {
    ZxValue fn = zx_closure(r, r->program.modules[i].init, NULL, 0);
    zx_call(r, fn, NULL, 0);
  }
}

ZxValue zx_export(ZxRuntime *r, const char *module_id, const char *name) {
  zx_initialize(r);
  for (uint32_t i = 0; i < r->program.module_count; i++) {
    ZxModule *m = &r->program.modules[i];
    char *id = zx_to_utf8(r, r->program.strings[m->id]);
    int match = !strcmp(id, module_id);
    free(id);
    if (!match) {
      continue;
    }
    for (uint32_t j = 0; j < m->export_count; j++) {
      ZxExport *e = &m->exports[j];
      char *export_name = zx_to_utf8(r, r->program.strings[e->name]);
      match = !strcmp(export_name, name);
      free(export_name);
      if (match) {
        return *zx_global(r, i, e->slot);
      }
    }
    zx_error("module %s has no export %s", module_id, name);
  }
  zx_error("module not found: %s", module_id);
}

ZxValue zx_start(ZxRuntime *r) {
  zx_initialize(r);
  ZxProgram *p = &r->program;
  if (p->entry >= 0) {
    r->root = zx_call(r, *zx_global(r, p->root, (uint32_t)p->entry), NULL, 0);
  } else if (p->view >= 0) {
    r->root = *zx_global(r, p->root, (uint32_t)p->view);
    if (r->root.type == ZX_FUNCTION) {
      r->root = zx_call(r, r->root, NULL, 0);
    }
  }
  return r->root;
}
