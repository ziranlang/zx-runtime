#include "zx/runtime.h"
#include <stdio.h>
#include <stdlib.h>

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
  zx_load(&runtime, bytes, size);
  if (argc == 3) {
    zx_start(&runtime);
  }
  zx_dispose(&runtime);
  free(bytes);
  return 0;
}
