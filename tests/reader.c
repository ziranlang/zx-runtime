#include "zx/image.h"
#include "zx/launch.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void wait_us(unsigned delay) {
  nanosleep(&(struct timespec){0, (long)delay * 1000}, NULL);
}

static void binding(void *host, const ZxRuntime *runtime, uint32_t op, uint32_t name) {
  (void)host;
  (void)runtime;
  (void)op;
  (void)name;
}

int main(int argc, char **argv) {
  if (argc != 2 && argc != 3) {
    return 2;
  }
  FILE *file = fopen(argv[1], "rb");
  if (!file || fseek(file, 0, SEEK_END)) {
    return 2;
  }
  long size = ftell(file);
  if (size < 0 || fseek(file, 0, SEEK_SET)) {
    return 2;
  }
  unsigned char *bytes = malloc((size_t)size + 1);
  if (!bytes || fread(bytes, 1, size, file) != (size_t)size || fclose(file)) {
    return 2;
  }
  ZxRuntime runtime = {0};
  if (argc == 3 && !strcmp(argv[2], "--static")) {
    zx_load_static(&runtime, bytes, size);
    assert(runtime.program.mapped == bytes && !runtime.program.reader);
    ZxRuntime owned = {0};
    ZxImageLayout layout;
    zx_load_with_layout(&owned, bytes, size, &layout);
    assert(!owned.program.mapped);
    assert(runtime.program.resource_count == owned.program.resource_count);
    for (uint32_t i = 0; i < runtime.program.resource_count; i++) {
      const ZxResource *view = &runtime.program.resources[i];
      const ZxResource *copy = &owned.program.resources[i];
      assert(view->bytes == bytes + layout.resource_payloads[i]);
      assert(view->bytes != copy->bytes && view->length == copy->length);
      assert(!memcmp(view->bytes, copy->bytes, view->length));
    }
    unsigned char *added = malloc(1);
    assert(added);
    uint32_t index = zx_resource_append(&runtime, "text/plain", added, 1);
    assert(index == runtime.program.borrowed_resources);
    assert(!owned.program.borrowed_resources);
    free(layout.module_offsets);
    free(layout.function_offsets);
    free(layout.resource_payloads);
    zx_dispose(&owned);
  } else if (argc == 3 && !strcmp(argv[2], "--indexed-decode")) {
    zx_load_indexed_providers(&runtime, bytes, size);
    for (uint32_t i = 0; i < runtime.program.function_count; i++) {
      ZxFunction *fn = &runtime.program.functions[i];
      assert(fn->body && !fn->length && !fn->code);
      zx_ready_function(&runtime, i);
      assert(!fn->body && fn->code);
    }
  } else if (argc == 3 && !strcmp(argv[2], "--borrowed")) {
    char message[512];
    if (!zx_protected_load_borrowed(&runtime, bytes, size, message, sizeof message)) {
      fprintf(stderr, "%s\n", message);
      zx_dispose(&runtime);
      free(bytes);
      return 1;
    }
  } else if (argc == 3 && !strncmp(argv[2], "--resident", 10)) {
    ZxImageBindings bindings = {NULL, binding};
    /* --resident-trusted-decode is a later launch whose digest was recorded:
       header checks are skipped, body checks must still run. */
    if (!strcmp(argv[2], "--resident-trusted-decode")) {
      zx_load_resident_trusted(&runtime, bytes, size, NULL);
    } else {
      zx_load_resident(&runtime, bytes, size,
                       !strcmp(argv[2], "--resident-bindings") ? &bindings : NULL);
    }
    if (!strcmp(argv[2], "--resident-decode") ||
        !strcmp(argv[2], "--resident-trusted-decode")) {
      for (uint32_t i = 0; i < runtime.program.function_count; i++) {
        if (!runtime.program.functions[i].decoded) {
          zx_lazy_function(&runtime, i);
        }
      }
    }
  } else {
    zx_load(&runtime, bytes, size);
  }
  if (argc == 3 && !strcmp(argv[2], "--run")) {
    zx_start(&runtime);
    zx_launch_drain(&runtime, wait_us, NULL, NULL);
  }
  zx_dispose(&runtime);
  free(bytes);
  return 0;
}
