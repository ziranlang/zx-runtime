#ifndef ZX_PLATFORM_LAUNCH_ARGS_H
#define ZX_PLATFORM_LAUNCH_ARGS_H
#include <string.h>

typedef struct {
  const char *name, *arguments;
  int list, consumed;
} ZxLaunchArgs;

/* Leave host options and guest arguments untouched. */
static inline ZxLaunchArgs zx_launch_args(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--exports")) {
    return (ZxLaunchArgs){NULL, NULL, 1, 1};
  }
  if (argc > 1 && !strcmp(argv[1], "--call")) {
    if (argc < 5) {
      return (ZxLaunchArgs){NULL, NULL, 0, -1};
    }
    return (ZxLaunchArgs){argv[2], argv[3], 0, 3};
  }
  return (ZxLaunchArgs){0};
}
#endif
