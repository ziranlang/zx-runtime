# Changelog

## [Unreleased]

- The rules for Python dictionaries are gone from the runner; `ziran/python/dictionary` has them. `TEXT_HASH` and `TABLE_CHANGES` are new.
- `Temporal` is gone from the runner; `ziran/javascript/temporal` supplies it.
- `Date` is gone from the runner; `ziran/javascript/date` supplies it. `LOCAL_TIME` can give one part, such as the zone.
- Naming the local time zone no longer leaks memory.
- Iterator helpers, `Iterator.from` and disposal of iterators are gone from the runner; `ziran/javascript` has them.
- A program can read standard input again after an earlier end of input.
- `STATE_SET` and `STATE_GET` give an object a hidden state that only one module can read.
- A call that is too deep throws a `RangeError` instead of a string.
- The handler of `HANDLE_CALL` can make calls after a stack overflow.
- Promise and disposal rules are gone from the runner; `ziran/javascript` has them. `zx_await` waits for awaitables only.
- A program can end a delay early by settling its awaitable; the delay no longer keeps the program alive.
- An awaitable keeps the parent that applied where it was made, for code such as Lua that sets none.
- Async bodies or fibers that start each other without end throw a RangeError after 10,000 levels.
- `BOXED_IS` also answers for big integers and symbols; any other kind is an error.
- Standalone ZX01 loader, interpreter and host interfaces, with a headless archive build. `portable.mk` lists its sources.
- An access outside linear memory traps: the program ends with a named error and no handler runs. On 64-bit hosts reserved address space catches it, so compiled code needs no extra check.
- A memory request that cannot fit returns zero instead of ending the program.
- A numeric module slot starts at zero.
- The built-in Lua runtime is gone; Lua support belongs in `ziran/lua`. Missing native bindings report `CompatibilityModuleUnavailable`.
- New builtins: `RESULT_TYPE`, `HANDLE_CALL`, `FIBER_*`, `GC_*`, frame and function reflection, and `ITEMS_*`, `UNITS_*` and `OWN_KEYS`.
- Every language can make and settle results that arrive later: `AWAITABLE_*`, `JOB_ENQUEUE` and `TASK_FINISH`.
- Numeric builtins and the power operator return the same bits on every host. `zx_numeric_shape`, `zx_numeric_start` and `zx_numeric_apply` are public.
- `zx_join_strings`, `zx_same_value` and `zx_string_units` are public.
- Frontend callbacks belong to each runtime through `runtime->frontend`, which native ABI checks include.
- Builtin slots 139–141 are retired without renumbering.
- A function body is checked on its first call even when a launch record trusts the image.
- A function refused on its first call stays refused, on every thread; a second call could write outside its memory.
- Images list linked namespace exports in UTF-16 order; rebuild JavaScript images with the matching compiler.
- Obsolete features, alternate encodings, malformed framing and `convert` mode 9 are rejected.
- Loading allocates less, and ordinary array reads, writes and numeric table scans are faster.
- Repeated functions and loops run faster: calls stay in one loop, and line markers and constants cost no step of their own.
- C programs that print no longer clear 2 MB of memory at startup.
- Errors thrown from native methods no longer leak memory, and protected calls restore the caller's error context.
- Fixed: a rare wrong result when memory was cleaned up during `finally`.
- An error thrown in `finally` replaces the error or result before it.
- Fixed: rare wrong results when memory was cleaned up while creating errors or reading typed array, `match`, `Intl` and `Temporal` arguments.
