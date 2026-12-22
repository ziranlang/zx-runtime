#include "zx/image.h"
#include "zx/runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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
  if (argc == 3 && !strncmp(argv[2], "--resident", 10)) {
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
    /* Finish the pending work, as every command-line runner does. */
    while (zx_async_pending(&runtime)) {
      if (!zx_async_pump(&runtime)) {
        double wait = zx_async_delay_ms(&runtime, 20);
        nanosleep(&(struct timespec){0, wait > 0 ? (long)(wait * 1e6) : 0}, NULL);
      }
    }
  }
  zx_dispose(&runtime);
  free(bytes);
  return 0;
}
