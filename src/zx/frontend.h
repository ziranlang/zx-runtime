#ifndef ZIRAN_ZX_FRONTEND_H
#define ZIRAN_ZX_FRONTEND_H
#include "runtime.h"

/* Explicit modules may supply call and diagnostic callbacks. Without a
   callback, calls and diagnostics use the engine value and frame contracts. */
typedef struct ZxFrontend {
  /* Call a frontend callable and keep every result of its result pack. */
  ZxValue (*call)(ZxRuntime *, ZxValue fn, const ZxValue *args, size_t count);
  /* The frontend string for raw bytes: identity and encoding are policy. */
  ZxValue (*error_string)(ZxRuntime *, const char *bytes, size_t length);
  /* Throw a value across the protected boundary. */
  void (*throw_value)(ZxRuntime *, ZxValue);
  /* Write "module:line:" for the source level above the failure. */
  size_t (*locate)(ZxRuntime *, unsigned level, char *out, size_t size);
  /* The stderr traceback after a report's message line. */
  void (*traceback)(ZxRuntime *);
} ZxFrontend;

/* The neutral entry points the core names; frontend.c dispatches them. */
size_t zx_location(ZxRuntime *, unsigned level, char *out, size_t size);
/* The stderr traceback after a report's message line. */
void zx_report_traceback(ZxRuntime *);
void zx_report_trace(ZxRuntime *, const ZxTrace *);
void zx_trace_take(const ZxRuntime *, ZxTrace *);
/* Notes the frames of an error that something is about to take. */
void zx_trace_note(ZxRuntime *, ZxValue error);
/* Where ERROR was thrown first, if it is the last one noted, or NULL. */
const ZxTrace *zx_trace_of(const ZxRuntime *, ZxValue error);
/* TRACE as a text for the stack of a JavaScript error, in the form that browsers
   and their tools read. */
ZxValue zx_trace_text(ZxRuntime *, const ZxTrace *);
ZxValue zx_bridge_call(ZxRuntime *, ZxValue fn, const ZxValue *, size_t);
ZxValue zx_bridge_string(ZxRuntime *, const char *, size_t);
/* The THROW instruction crosses the protected boundary through here. */
void zx_bridge_throw(ZxRuntime *, ZxValue);
#endif
