# Changelog

## [Unreleased]

- Implement RESULT_TYPE. Native call contexts start with their frame, string
  constants and modules, so compiled code reads them in place. Entering a
  function stores its frame fields one by one and clears its registers inline.

- Implement HANDLE_CALL. The handler runs before the failing frames unwind
  and receives the unchanged exception through the ordinary value call, so
  the frontend hook table no longer has a handler entry. Root the body,
  handler and arguments during a protected call and restore the caller's
  native position after a failure. A lost or unstorable exception
  diagnostic now stops with a named error instead of the text "error".

- Implement FIBER_NEW, FIBER_RESUME, FIBER_YIELD, FIBER_STATE and
  FIBER_CURRENT over the ZxFiber stacks async functions use. The running
  fibers are collector roots, since each holds its resumer's frames while it
  runs; a finished fiber's stack is released at once. await inside such a
  fiber is a named error, and the reflection builtins read a suspended
  fiber's frames.

- Read and update existing ordinary array elements directly in GET and SET.
  Preserve property handling for holes, growth, descriptors and special keys.

- Restore the pinned decimal headers and the ZX specification that defines
  the property and object operations used by the standalone runtime.

- Compute every typed numeric builtin and the power operator with the
  portable libm in ziran/math, so native, AOT and WebAssembly engines return
  the same bits on every host. Export zx_numeric_shape, zx_numeric_start and
  zx_numeric_apply, the engine's numeric dispatch, for hosts outside the
  engine such as the browser script runtime.

- Restore the ZX specification revision used by the SDK so standalone builds
  have the reflection and collector builtins and the matching descriptor tests.
  Check that reused call frames retain live arguments and release stale roots.

- Implement GC_COLLECT, GC_COUNT and GC_AUTOMATIC. With automatic collection
  off, `zx_collect` leaves both safepoint limits unreachable until it is
  turned on again; the runtime gains a `collection_paused` flag.

- Implement the neutral reflection builtins FRAME_AT, FUNCTION_INFO,
  FUNCTION_LINES, CAPTURE, SET_CAPTURE, FRAME_LOCAL and SET_FRAME_LOCAL. They
  read the running execution's frames, a function's source records,
  captures and scoped locals, with no change to the runtime's layout.

- Remove the retired Lua table value tag, native ABI entry and scan regression.
  Give ordinary arrays and records stable value identities for module storage.

- Release lazy-decoder operand and graph scratch on checked-reader rejection,
  reset partial function state, and preserve the diagnostic on repeated attempts.

- Run the neutral item and unit builtins ITEMS_APPEND, ITEMS_SPLICE,
  ITEMS_RANGE, ITEMS_FIND, UNITS_FIND and OWN_KEYS on arrays and strings as
  stored, and the memory operations UNITS and UNIT_DATA that move 16-bit
  code units between strings and linear memory. Export zx_join_strings and
  zx_same_value, the JOIN and SAME_VALUE bodies, for host bindings.

- Keep bound native-method argument vectors on the runtime scratch stack so a
  throw from the method unwinds them instead of leaking a heap copy.

- Reuse dead temporaries and disjoint shared-SSA homes during checked decoding;
  retain only live entry slots and place homes above scratch. Preserve alias lifetimes,
  parallel edge copies and scope-exit clearing without changing wire bytes.

- Remove the built-in Lua runtime, standard-library natives, table semantics,
  debug hooks and Lua tracing. Compatibility support belongs in ziran/lua.
  Missing native bindings report CompatibilityModuleUnavailable.

- Batch numeric table scans across verified calls and branches. Recheck live
  bindings and bounds on entry and replay the last accepted iteration to
  preserve register values at early exits.

- Read canonical compact block prefixes and ASCII/UTF-16 text through the
  shared ZX01 helpers in eager, declaration and resident binding walks.
  Preserve exact code units and reject obsolete features and alternate encodings.

- Reuse checked-loader CFG and reachability scratch across functions and
  propagate scalar call metadata through a reverse-edge queue. Preserve eager
  and resident validation, shared SSA re-emission and cold binding discovery.

- Decode compact ZX01 instructions directly from bounded function records.
  Use the same reader for eager loads, resident calls, declarations and
  binding discovery. Reject obsolete feature words and malformed framing.

- Derive fixed numeric input counts from the shared scalar operations.
  Keep variadic reductions outside the fixed-input query.

- Reject extra operands on the zero-argument random primitive before requesting
  bytes from the host.

- Pin the shared math core to `bc165e28` so standalone `parseInt` handles
  base-4 and base-32 digits with exact rounding.

- Reject undocumented ZX01 `convert` mode 9 during eager and resident decode.
  Equal-width bit reinterpretation continues to use `bits`.

- Restore the caller’s error context after a protected call into another
  runtime, on both normal return and error.

- Scope frontend callbacks to each runtime. Replace process-wide registration
  with `runtime->frontend` and include the field in native ABI checks.

- Export the portable archive source list in `portable.mk` so SDK and
  standalone builds can share the same host boundary.

- Map typed numeric selectors to the shared math core in one table. Validate
  each reduction operand as it is consumed and check the numeric API in `make check`.

- Reuse checked-decoder result-type scratch across functions and compact private
  SSA flags. Preserve eager validation and diagnostics while reducing allocation
  traffic and measured loading time for the same packaged Android image.

- Use the shared builtin validity check from zx-spec `7b3f7ca` for both
  image decoding and direct calls.

- Retire builtin slots 139–141 without renumbering. Remove the three
  Object methods from constructor metadata, dispatch and execution.
- Consume the flattened zx-spec headers, image contract and conformance tests
  from revision `96c1927`. Host includes remain under `zx/`.

- Delegate numeric selectors and radix rounding to the pinned math core. Require
  numeric operands and exact scalar arities; compatibility modules own Math
  namespaces, coercion and defaults. Preserve explicit receiver calls through
  bound and proxy wrappers. Add public numeric API rejection and behavior checks.

- Enumerate linked namespace bindings in image order. Rebuild JavaScript images with the matching compiler to encode UTF-16 export order.

- Extracted the portable ZX01 loader, interpreter and host interfaces with their Git history. Added a standalone headless archive build and fixture comparison against pinned zx-spec sources.
- Remove the Lua bxor fast path and require exact loader parity with the corrected ZX01 guarded selector fixtures.
