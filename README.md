# ZX runtime

This repository builds the portable ZX01 loader and execution engine as
`build/libzx.a`. Hosts use `src/zx/runtime.h` and `src/zx/launch.h` and supply
context switching through `src/zx/context.h`. The headless test executable
links the included context implementation separately.

Use a C11 compiler (for thread-local storage and atomics), ar, make, Python 3
and curl. Run these commands from the repository root.

```sh
make restore
make -j1
make check
python3 tests/check.py --strict
```

`dependencies.json` pins the public zx-spec and seven module repositories by
commit and file digest. Restore downloads archives and writes only the listed
files under ignored dependency directories. For offline use with existing Git
objects, use `make restore CACHE_REPO=/path/to/sdk` with `spec/zx-spec` and
`modules/<name>` present. The build and tests need no SDK or language compiler.

`make check` builds the pinned specification validator, compares every generated
fixture with the portable loader and executes the reference vector. The pinned
validator accepts 54 encodings using retired guards. The runtime follows the
ZX01 document and rejects them. The test reports these disagreements and fails
on any other mismatch. Strict comparison fails on every disagreement.

The archive retains language compatibility behavior including Lua operations,
prototype handling and conversions. Language neutrality remains incomplete.
The SDK has not switched to this repository yet.

## Origin

`commit-map` pairs the 474 source and extracted Git revisions through
[ziran/ziran at 6796d423c](https://git.waozi.xyz/ziran/ziran/src/commit/6796d423ca10232585ce8df62dbaafc870b80c7f).
The initial extraction preserves the paths and bytes of 90 tracked files.
Specification files, Android hosts, UI and compiler sources are excluded.
