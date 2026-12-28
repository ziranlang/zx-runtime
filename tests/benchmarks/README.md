# Checked image loading

`checked-load.c` measures eager `zx_load` and disposal separately, without
initializing or executing the image. File reading is outside the measured span.
The Python driver extracts the exact `assets/app.zx` when supplied an APK and
records its SHA-256. It saves the archive, executable, raw CSV and summary under
the explicitly supplied output directory. Keep private app images outside Git.

Build the portable archive with `make -j1`, then run through `desktop_run`:

```sh
python3 tests/benchmarks/checked-load.py app.apk --output /tmp/load-before --loader-cc clang --loader-revision f0d5d8c --iterations 41
python3 tests/benchmarks/checked-load.py app.apk --output /tmp/load-after --loader-cc clang --iterations 41
python3 tests/benchmarks/compare-checked-load.py /tmp/load-before/checked-load /tmp/load-after/checked-load /tmp/load-before/input.zx --output /tmp/load-compare --rounds 10 --iterations 61
```

The revision option recompiles only the original loader translation unit,
leaving all other archive members identical. No source checkout or SDK build
is performed. Alternating comparisons reverse process order each round and
omit each process's first load from steady medians. CPU time is also recorded
to distinguish preemption. The first load remains in each raw CSV. Do not
compare profiled/counting binaries as normal timings. `--profile` instruments
the loader with gprof; `--count-reallocations` separately counts realloc calls.

## Recorded desktop comparison

Baseline: runtime `f0d5d8c`; candidate: result-type scratch reuse and two private
SSA boolean fields narrowed from int to byte (record size 28 to 24 bytes).
Both loaders used native x86-64 Clang 19.1.7 `-O2`, with the same remaining
archive members built by GCC 14.2. Each load performs full checked eager
decoding, with no execution.
The provided Diary image is 6,886,264 bytes with 3,671 functions; SHA-256 is
`0a31e42ac44f0bbd275ed54b2ca909c757cfa3efdeeb6d61936843fc98c440c3`.

| Image | Samples per version | Before median | After median | Change |
| --- | ---: | ---: | ---: | ---: |
| Supplied Diary image | 400 | 18.360581 ms | 17.660474 ms | 3.81% faster |
| Diary independent repeat | 600 | 17.7322695 ms | 17.042979 ms | 3.89% faster |
| Saved React C gallery | 400 | 0.966552 ms | 0.973312 ms | 0.70% slower |
| Saved MUI Lua gallery | 400 | 4.829721 ms | 4.822291 ms | 0.15% faster |

Diary disposal medians increased 0.365031 to 0.380351 ms in the first run and
0.340326 to 0.345621 ms in the repeat. These are small desktop measurements,
not Moto measurements or a claim of improved total Android launch latency.
The existing Moto logs locate the problem: roughly 52 ms acquiring the asset,
250 ms validating/decoding, and 0.5 ms binding native bodies.

Separate counting runs reduced Diary realloc calls from 19,396 to 11,562 per
load (40.4% fewer). The gprof baseline attributed most time to body decoding;
temporary result-type allocation was repeated for every function. The shared
buffer is rewritten by each emitted instruction, retained only during loading,
and freed after the function table. No public ABI or wire format changes.

The saved summaries are in `results/`. Original raw CSVs and baseline archives
were captured under `/tmp/ziran-checked-load-bb240d91/`; they are disposable
reproduction artifacts. A previously saved Python gallery was rejected by the
baseline reader and was not included in timing comparisons.

Verification: `make -j1 check`, `python3 tests/result_types.py --sanitize`, and
`python3 tests/checked_diagnostics.py BASELINE_ARCHIVE --image SAVED_IMAGE`.
The latter compared 2,027 valid/corrupt cases with identical acceptance and exact
diagnostics. The focused fixture alternates large/small and scalar/dynamic
functions, checking type metadata and execution in eager and resident modes.
The loader also compiled with NDK 28.2 for API 21 ARM64 and ARMv7.

## Android ARM text conversion

`android-text.c` checks prefix widening, UTF-8 encoding, mixed blocks, isolated
surrogates, embedded zeros and output guards. Compile with NDK 28.2 at API 24
using the flags in its header and `-mfpu=neon` for ARMv7. Use `-U__ARM_NEON`
for the portable comparison. Each process warms up with a full pass, then
measures 4,194,304 units per size using thread CPU time. Widening measures the
copy of an already validated ASCII prefix, excluding allocation and decoding.

Moto e6 play ARMv7, nanoseconds per unit in execution order. Clock speed varied
between runs. The AArch64 build was cross-compiled only.

| Units | Widen C | Widen ARM | Widen ARM | Widen C | Encode C | Encode ARM | Encode ARM | Encode C |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 11.45 | 9.55 | 5.00 | 6.00 | 40.09 | 30.53 | 16.02 | 21.05 |
| 8 | 4.35 | 1.25 | 0.94 | 2.37 | 19.72 | 6.98 | 5.23 | 10.33 |
| 16 | 4.00 | 0.83 | 0.63 | 2.12 | 17.49 | 2.09 | 1.56 | 9.17 |
| 4096 | 3.71 | 0.42 | 0.32 | 1.94 | 15.28 | 0.97 | 0.72 | 8.01 |
