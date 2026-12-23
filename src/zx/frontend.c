#include "heap.h"
#include "image.h"
#include <stdio.h>
#include <stdlib.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

/* Resolve source positions from the active closure frame. */
static ZxFunction *closure_function(ZxRuntime *r, ZxFrame *frame) {
  if (frame->closure.type == ZX_FUNCTION &&
      frame->closure.heap->builtin == ZX_HEAP_CLOSURE) {
    return &r->program.functions[frame->closure.heap->function];
  }
  return NULL;
}

/* Plain ziran images report their own frames directly: walk the raw chain
   for the position; frames without closure code carry none. */
static size_t neutral_locate(ZxRuntime *r, unsigned level, char *out, size_t size) {
  ZxFrame *frame = r ? r->frame : NULL;
  for (unsigned i = 0; frame && i < level; i++) {
    frame = frame->parent;
  }
  if (!frame || !frame->line || !closure_function(r, frame)) {
    if (size) {
      *out = 0;
    }
    return 0;
  }
  ZxFunction *f = closure_function(r, frame);
  char *module = zx_to_utf8(r, r->program.strings[r->program.modules[f->module].source]);
  int written = snprintf(out, size, "%s:%u:", module, frame->line);
  free(module);
  return written > 0 ? (size_t)written : 0;
}

static void report_line(const char *line) {
#ifdef __ANDROID__
  __android_log_write(ANDROID_LOG_ERROR, "Ziran", line);
#endif
  fprintf(stderr, "\t%s\n", line);
}

static void report_frame(ZxRuntime *r, uint32_t function, uint32_t line) {
  const ZxFunction *f = r->program.functions + function;
  char located[2048];
  char *module = zx_to_utf8(r, r->program.strings[r->program.modules[f->module].source]);
  char *name = zx_to_utf8(r, r->program.strings[f->name]);
  if (line) {
    snprintf(located, sizeof located, "%s:%u: in %s", module, line, name);
  } else {
    snprintf(located, sizeof located, "%s: in %s (ZX function %u)", module, name,
             function);
  }
  report_line(located);
  free(module);
  free(name);
}

void zx_trace_take(const ZxRuntime *r, ZxTrace *trace) {
  *trace = (ZxTrace){0};
  for (const ZxFrame *frame = r->frame; frame; frame = frame->parent) {
    if (frame->closure.type != ZX_FUNCTION ||
        frame->closure.heap->builtin != ZX_HEAP_CLOSURE) {
      continue;
    }
    if (trace->count == ZX_TRACE_FRAMES) {
      trace->dropped++;
      continue;
    }
    trace->frames[trace->count].function = frame->closure.heap->function;
    trace->frames[trace->count++].line = frame->line;
  }
}

void zx_report_trace(ZxRuntime *r, const ZxTrace *trace) {
  if (!trace->count) {
    return;
  }
  fputs("stack traceback:\n", stderr);
  for (uint32_t i = 0; i < trace->count; i++) {
    report_frame(r, trace->frames[i].function, trace->frames[i].line);
  }
  if (trace->dropped) {
    char more[64];
    snprintf(more, sizeof more, "... %u more", trace->dropped);
    report_line(more);
  }
}

/* Plain ziran images list every closure frame. */
static void neutral_traceback(ZxRuntime *r) {
  if (!r || !r->frame) {
    return;
  }
  int header = 0;
  for (ZxFrame *frame = r->frame; frame; frame = frame->parent) {
    ZxFunction *f = closure_function(r, frame);
    if (!f) {
      continue;
    }
    if (!header) {
      fputs("stack traceback:\n", stderr);
      header = 1;
    }
    report_frame(r, frame->closure.heap->function, frame->line);
  }
}

size_t zx_location(ZxRuntime *r, unsigned level, char *out, size_t size) {
  const ZxFrontend *frontend = r ? r->frontend : NULL;
  return frontend && frontend->locate ? frontend->locate(r, level, out, size)
                                      : neutral_locate(r, level, out, size);
}

void zx_report_traceback(ZxRuntime *r) {
  const ZxFrontend *frontend = r ? r->frontend : NULL;
  if (frontend && frontend->traceback) {
    frontend->traceback(r);
    return;
  }
  neutral_traceback(r);
}

/* Plain ziran callables dispatch through the neutral call: builtins,
   closures, natives and services all carry their own conventions.
   Frontend-source functions cannot occur without a frontend. */
ZxValue zx_bridge_call(ZxRuntime *r, ZxValue fn, const ZxValue *args, size_t count) {
  const ZxFrontend *frontend = r ? r->frontend : NULL;
  if (frontend && frontend->call) {
    return frontend->call(r, fn, args, count);
  }
  return zx_call_values(r, fn, args, count);
}

ZxValue zx_bridge_string(ZxRuntime *r, const char *bytes, size_t length) {
  const ZxFrontend *frontend = r ? r->frontend : NULL;
  if (frontend && frontend->error_string) {
    return frontend->error_string(r, bytes, length);
  }
  return zx_utf8_bytes(r, bytes, length);
}

/* Without a frontend the THROW instruction throws the plain value: no
   source frame runs here, so no position prefix applies. */
void zx_bridge_throw(ZxRuntime *r, ZxValue value) {
  const ZxFrontend *frontend = r ? r->frontend : NULL;
  if (frontend && frontend->throw_value) {
    frontend->throw_value(r, value);
    return;
  }
  zx_throw(r, value);
}
