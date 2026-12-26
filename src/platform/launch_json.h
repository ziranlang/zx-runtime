#ifndef ZX_PLATFORM_LAUNCH_JSON_H
#define ZX_PLATFORM_LAUNCH_JSON_H
#include "zx/launch.h"
#include "../../modules/json/host.h"

/* Shared wire format for native hosts. Each host drives its own event loop. */
static inline void zx_launch_call_json(ZxRuntime *r, ZxValue name, ZxValue text) {
  ZiranJsonHostResult args = ziran_json_host_read(r, text);
  if (args.error) {
    zx_error("invalid export argument JSON at %zu: %s", args.offset, args.error);
  }
  zx_launch_call(r, name, args.value);
}

static inline ZxValue zx_launch_json(ZxRuntime *r, ZxValue value) {
  if (value.type == ZX_VOID) {
    return value;
  }
  ZiranJsonHostResult result = ziran_json_host_write(r, value);
  if (result.error) {
    zx_error("cannot encode export result as JSON data: %s", result.error);
  }
  return result.value;
}
#endif
