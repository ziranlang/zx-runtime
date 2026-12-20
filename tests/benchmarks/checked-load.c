/* Measure only eager checked loading/disposal of an already resident image. */
#define _POSIX_C_SOURCE 200809L
#include "zx/runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#ifdef ZX_LOAD_COUNT_REALLOCATIONS
static size_t reallocations;
void *__real_realloc(void *, size_t);

void *__wrap_realloc(void *pointer, size_t bytes) {
  ++reallocations;
  return __real_realloc(pointer, bytes);
}
#endif

static double milliseconds(clockid_t clock) {
  struct timespec time;
  if (clock_gettime(clock, &time)) {
    exit(2);
  }
  return time.tv_sec * 1000.0 + time.tv_nsec / 1000000.0;
}

int main(int argc, char **argv) {
  if (argc != 3) {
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
  if (!bytes || fread(bytes, 1, (size_t)size, file) != (size_t)size || fclose(file)) {
    return 2;
  }
  long iterations = strtol(argv[2], NULL, 10);
  if (iterations < 1 || iterations > 10000) {
    return 2;
  }
  puts("iteration,load_wall_ms,load_cpu_ms,dispose_wall_ms,functions");
  for (long i = 0; i < iterations; ++i) {
    ZxRuntime runtime = {0};
    double cpu = milliseconds(CLOCK_PROCESS_CPUTIME_ID);
    double start = milliseconds(CLOCK_MONOTONIC);
    zx_load(&runtime, bytes, (size_t)size);
    double end = milliseconds(CLOCK_MONOTONIC);
    double used = milliseconds(CLOCK_PROCESS_CPUTIME_ID) - cpu;
    uint32_t functions = runtime.program.function_count;
    zx_dispose(&runtime);
    double disposed = milliseconds(CLOCK_MONOTONIC);
    printf("%ld,%.6f,%.6f,%.6f,%u\n", i, end - start, used, disposed - end, functions);
  }
  free(bytes);
#ifdef ZX_LOAD_COUNT_REALLOCATIONS
  fprintf(stderr, "reallocations_per_load=%.0f\n", (double)reallocations / iterations);
#endif
  return 0;
}
