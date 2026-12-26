#ifndef ZIRAN_ZX_LAUNCH_H
#define ZIRAN_ZX_LAUNCH_H

#include "runtime.h"

/* A library is initialized only when called. Listing its public interface
 * never executes guest code. The host owns the runtime and event loop. */
ZxValue zx_launch_exports(ZxRuntime *);
void zx_launch_call(ZxRuntime *, ZxValue name, ZxValue arguments);
ZxValue zx_launch_result(ZxRuntime *);

/* Drain a command-line launch. The host supplies sleep and optional page callbacks.
 * A negative timer delay means there is no host timer. */
void zx_launch_drain(ZxRuntime *, void (*wait_us)(unsigned),
                     double (*timers_ms)(ZxRuntime *, int), int (*active)(ZxRuntime *));

#endif
