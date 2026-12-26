#include "heap.h"
#include "launch.h"

static int zx_string_equal(ZxValue a, ZxValue b) {
  return a.type == ZX_STRING && b.type == ZX_STRING &&
         a.heap->length == b.heap->length &&
         !memcmp(a.heap->text, b.heap->text, a.heap->length * sizeof *a.heap->text);
}

static ZxModule *root_module(ZxRuntime *r) {
  return &r->program.modules[r->program.root];
}

ZxValue zx_launch_exports(ZxRuntime *r) {
  const ZxModule *module = root_module(r);
  ZxValue names = zx_heap_value(r, ZX_ARRAY, module->export_count);
  for (uint32_t i = 0; i < module->export_count; i++) {
    names.heap->items[i] = r->program.strings[module->exports[i].name];
  }
  return names;
}

void zx_launch_call(ZxRuntime *r, ZxValue name, ZxValue arguments) {
  if (name.type != ZX_STRING || arguments.type != ZX_ARRAY) {
    zx_error("expected an export name and a JSON array of arguments");
  }
  ZxValue inputs[] = {name, arguments};
  ZxRoots roots = {r->roots, inputs, 2};
  r->roots = &roots;
  zx_initialize(r);
  const ZxModule *module = root_module(r);
  for (uint32_t i = 0; i < module->export_count; i++) {
    const ZxExport *item = &module->exports[i];
    if (!zx_string_equal(r->program.strings[item->name], name)) {
      continue;
    }
    ZxValue value = *zx_global(r, r->program.root, item->slot);
    if (value.type == ZX_FUNCTION) {
      value = zx_call(r, value, arguments.heap->items, arguments.heap->length);
    } else if (arguments.heap->length) {
      zx_error("this export is not a function");
    }
    r->root = value;
    r->roots = roots.parent;
    return;
  }
  zx_error("unknown root module export");
}

ZxValue zx_launch_result(ZxRuntime *r) {
  if (zx_promise_rejected(r->root)) {
    zx_throw(r, zx_promise_value(r->root));
  }
  return zx_promise_settled(r->root) ? zx_promise_value(r->root) : r->root;
}

void zx_launch_drain(ZxRuntime *r, void (*wait_us)(unsigned),
                     double (*timers_ms)(ZxRuntime *, int),
                     int (*active)(ZxRuntime *)) {
  for (;;) {
    if (zx_async_pending(r) && zx_async_pump(r)) {
      continue;
    }
    if (timers_ms) {
      double delay = timers_ms(r, 1);
      if (delay == 0) {
        continue;
      }
      if (delay > 0) {
        unsigned limit = zx_async_wait_us(r);
        wait_us(delay * 1000 < limit ? (unsigned)(1000 * delay) + 1 : limit);
        continue;
      }
    }
    int pending = zx_async_pending(r);
    /* An active page can still settle promises through host callbacks. */
    if ((!active || !active(r)) && (!pending || zx_async_stuck(r))) {
      zx_async_check_root(r);
      return;
    }
    if (!pending) {
      return;
    }
    wait_us(zx_async_wait_us(r));
  }
}
