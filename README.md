# ZX runtime

This repository builds the portable ZX01 loader and execution engine as
`build/libzx.a`. Hosts use `src/zx/runtime.h` and `src/zx/launch.h` and supply
context switching through `src/zx/context.h`. The headless test executable
links the included context implementation separately. Compile hosts with
`-Isrc -I.deps/spec/src` to include `zx/runtime.h` and the restored ZX01 headers.

`portable.mk` defines `ZX_PORTABLE` relative to the source root. Integrators
can include this fragment without importing build rules or overriding compiler
flags. Track the fragment as an archive prerequisite so removing a source
also rebuilds the archive.

Use a C11 compiler (for thread-local storage and atomics), ar, make, Python 3
and curl. Run these commands from the repository root.

```sh
make restore
make -j1
make check
```

`dependencies.json` pins the public zx-spec and seven module repositories by
commit and file digest. Restore downloads archives and writes only the listed
files under ignored dependency directories. For offline use with existing Git
objects, use `make restore CACHE_REPO=/path/to/sdk` with `spec/zx-spec` and
`modules/<name>` present. The build and tests need no SDK or language compiler.

Restore preserves the public package layout under `.deps/spec`, including
`src/*.h`, `docs/image.md` and `tests/conformance.py`.

`make check` builds the pinned specification validator, compares every generated
fixture with the portable loader and executes the reference vector. Any mismatch fails the check.
The only accepted guarded selector is ITER_VALUE (17).

The archive retains language compatibility behavior including Lua operations,
prototype handling and conversions. Language neutrality remains incomplete.
The SDK selects its runtime revision through a Git submodule pin.

When shared SSA definitions require re-emission, the checked reader records
last uses by wire operation and reuses dead temporary slots. Only entry values
used after entry retain fixed slots. Shared definitions with disjoint CFG live
regions share persistent homes, including across backward serialized edges;
the regions include every predecessor path from each use to its definition.
Shared values use persistent homes even in their defining block;
boxing aliases extend the existing slot's lifetime. Destinations never reuse
an input during the same operation. After measuring scratch space, including
parallel edge-copy snapshots, one final replay places persistent homes above
that range. Scope-exit clearing remains confined to scratch slots. This changes
frame assignment only; the image encoding and dominance checks are unchanged.
`tests/decoder_graph.py --sanitize` checks alias lifetimes, disjoint shared
regions, backward serialized dominators, repeated loads and eager/cold decoding.
It also reuses the retired-guard rejection fixture to check repeated failed
decodes release scratch and leave the function ready for another attempt.
Use `--archive FILE --build-dir DIR` to check a current integration archive
with test outputs in an existing managed temporary directory.

Numeric call selectors accept tagged numbers with explicit arities. They use
the pinned value-free math core; the caller's compatibility module supplies
coercion, defaults, namespace metadata and source-language exceptional cases.
After building the archive, run `python3 tests/numeric_api.py` to check that
boundary, including invalid inputs, raw numeric power and signed-zero reductions.

## Host integration

`zx_launch_drain` in `src/zx/launch.h` runs pending tasks until a command finishes. Supply a sleep callback in microseconds and, where applicable, the host timer and active-page callbacks. POSIX hosts share the file mapping adapter in `src/platform/posix/image.h`. It is separate from the portable archive.

## Origin

`commit-map` records the source and extracted revisions, including 474 through
[ziran/ziran at 6796d423c](https://git.waozi.xyz/ziran/ziran/src/commit/6796d423ca10232585ce8df62dbaafc870b80c7f).
The subsequent SDK commit `0458c60ad` removes the Lua bxor fast path.
The initial extraction preserves the paths and bytes of 90 tracked files.
Specification files, Android hosts, UI and compiler sources are excluded.
