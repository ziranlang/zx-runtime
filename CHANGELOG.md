# Changelog

## [Unreleased]
- Reuse completed calls in pure recursive word functions while preserving call depth limits.
- Preserve negated conditions used after a branch. Pass block arguments directly to their final registers and combine literal frame sizes with stack entry.
- Skip empty liveness words when allocating shared registers. Run common word arithmetic and checked byte and pointer reads directly in loop batches. Check fixed-width memory accesses with one end comparison and reject oversized ranges before addition.
- Skip clearing dead numeric and boolean registers at scope exits while releasing possible heap references.
- Run consecutive 64-bit integer operations together. Compare loaded words directly with integer constants or array indices when the loaded value and predicate have no later readers.
- Bind step handlers once on x86-64 ELF, combine constant additions with jumps and carry pointers between adjacent loads. Handle signed byte indexing directly and skip overwritten array strides. Use byte-wide dispatch tables on Android ARM. Combine register moves and forward jumps. Avoid wide reads after separate tag and payload writes on x86-64 ELF.
- Check call targets and resource bounds in the same instruction pass. Resolve operand slots directly and read full results only when decoding needs their flags. Avoid a third decoding pass for functions with shared values. Plan bulk memory operations once and skip reference bookkeeping for plain byte copies. Write shared results directly to their registers. Combine address addition and checked loads in one interpreter step. Run jumps and adjacent register moves together. Batch word loads with array indexing, bound checks, sentinel tests and trailing register moves. Skip temporary address writes for fixed-offset word loads when the address has no later readers.
- Load text literals in blocks and skip copying the text table for images without binary literals.
- Search integer arrays and reverse numeric arrays in vector blocks on Linux x86-64 and ARM NEON. Search floating-point arrays with AVX or 256-byte AVX-512 batches on Linux x86-64.
- Preserve large flattened array indices on 32-bit hosts and identify DataView spans explicitly.
- Repeated functions combine constant-offset word loads and branches on globals into fewer interpreter steps.
- Provider discovery can read verified images without decoding unrelated functions or module initializers.
- Linux batches unsigned arithmetic, sums periodic branches directly and preserves floating-point addition order.
- Hosts can forbid synchronous atomic waits per agent, including immediate waits. Isolated heaps support timed waits.
- Hosts can distinguish fixed private buffers from shared or resizable storage even after detachment.
- Linux x86-64 and Android ARM use relative dispatch tables. Android ARM batches register moves, arithmetic, call arguments, stack clearing and garbage collection.
- Search UTF-16 in both directions with ARM NEON or x86 SSE2, retaining AVX-512BW on Linux x86-64. Android ARM and Linux x86-64 also vectorize ASCII conversion. x86-64 converts runs of two-byte UTF-8 in both directions.
- Functions whose branches copy many values no longer write past a buffer while the image loads.
- Joining large byte strings can reuse an imported buffer after checking every byte.
- On x86-64, allocation clears headers with SSE2 and AVX-512 collection skips runs of scalar roots. Allocation skips untouched slots and collection returns unused slots in one pass. Garbage collection reuses page marks across shared snapshots, skips rescanning fully live record pages and avoids repeated thread-local lookups on Android.
- Large dense array slices avoid clearing storage before copying and can append one item without growing.
- Native hosts can read embedded resources in place while keeping full startup validation. Resources added later are freed when the app closes.
- Concurrent first calls keep image decoding errors separate until the caller handles them.
- Numeric views expose their original offset and list iteration preserves values across conversions.
- Desktop builds can fetch only the required files from large source repositories.
- Native hosts share JSON argument validation and result encoding for ZX libraries.

- Listing the fields of plain records allocates less memory during repeated renders.

- Native fibers use Mach-O symbols on Apple silicon and Intel Macs.

- `window_state` of the runtime tells the services that the window goes to the background or comes back.
- The end of a scope also frees the values that several blocks shared, so a big list goes as soon as nothing reads it.
- `Object.keys`, `for`-`in` and property descriptors ask the host about its objects, and `zx_list_iterator` walks a list of the host as it changes.
- `Array.from`, spread and typed arrays walk maps, sets, texts and all iterators also where an image has no parent for them. Before, `Array.from(map.keys())` was empty in small programs.
- `LOCALE` keeps its last answers and the last date formatter: a date in a named language takes 19 µs instead of 285.
- 32-bit Android phones read local dates before 1901 and after 2038.
- `LOCALE` reads every installed ICU from version 68 on. Without ICU a program keeps its dates and time zones.
- An object of the host keeps the fields that a program gives it, and `DELETE` asks the host too.
- `PROPERTY_DEFINE` on an object with its own rules asks that object, also in a program with an HTML page.
- `FUNCTION_WRAP` can give a function its receiver and the function being constructed together.
- `FUNCTION_WRAP` gives a function the plain list of its arguments; the arguments object is made by `ziran/javascript`.
- Code that only some programs need is marked (`parts.h`), so a web build can leave out what its program never reaches. Everywhere else the marks are nothing.
- Built with `ZX_RESUMABLE`, a call that waits keeps its frames beside the C stack and needs no stack of its own (`waiting.h`). Other builds are unchanged.
- An error that is caught and thrown again is reported with the place where it was thrown first. Hosts can take the trace of an error as a text (`zx_trace_of`, `zx_trace_text`).
- `Object.groupBy`, `defineProperties`, `seal`, `isSealed`, `isFrozen`, `getOwnPropertyDescriptors`, `getOwnPropertyNames` and `getOwnPropertySymbols` are functions of `ziran/javascript`, no longer of the runner.
- Templates are written once, straight into the new text, and short parts of a text are copied without a loop.
- A short template or joined text comes together without copying its parts twice.
- Hosts can translate functions, replace running code, handle locale data and supply frontend callbacks per runtime.
- Source lines, traces and uncaught async errors improve diagnostics. Deep calls raise recoverable errors.
- Object shapes, array access, typed arrays, maps, sets, numbers and text joins take less time and memory.
- Shared language modules own JavaScript prototypes, collections, promises, dates, patterns, Python dictionaries and Lua support.
- Typed operations, hidden state, result types, iteration, captures, disposal and fibers are available to frontends.
- Async hosts can detect stalled work and settle pending results across calls. Programs can reread stdin after EOF.
- The standalone ZX01 loader checks lazy functions and rejects invalid encodings and obsolete features.
- Linear memory traps on invalid access and returns zero for impossible allocations. Numeric slots start at zero.
- Fixed cleanup of live values, native errors and exceptions raised in finally blocks.
