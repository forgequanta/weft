# Weft sanitizer entry

`tests/sanitizer/run_sanitizers.sh` is the reproducible ASan+UBSan / TSan /
plain build and run entry. It configures isolated build trees under
`build-sanitizer/<kind>/` (configurable with `--build-root` or
`WEFT_SANITIZER_BUILD_ROOT`), compiles only the requested test/tool target(s)
and the sanitized copy of the Weft sources, and runs them with bounded time.

Sanitizer flags are applied only to `weft_sanitizer_core` and the test/tool
executables (`weft_sanitizer_smoke_*`, `stress_*`); the release
`libweft.so`/`weft_core` targets are never instrumented by this option, even
in a sanitizer build directory. The script only builds the selected smoke or
stress targets; it does not build box64 (`weft-engine` is not a dependency of
those targets), so sanitizer runs never create a concurrent box64 build.

## Commands

```bash
# Clean minimal smoke: ASan+UBSan and TSan (expected PASS on this host)
tests/sanitizer/run_sanitizers.sh
tests/sanitizer/run_sanitizers.sh asan-ubsan
tests/sanitizer/run_sanitizers.sh tsan

# Full stress matrix under ASan+UBSan and TSan
tests/sanitizer/run_sanitizers.sh --stress asan-ubsan --rebuild
tests/sanitizer/run_sanitizers.sh --stress tsan --rebuild

# Ordinary (non-sanitized) build of the same stress/smoke targets
tests/sanitizer/run_sanitizers.sh --stress --plain --rebuild
tests/sanitizer/run_sanitizers.sh --plain --rebuild
```

Equivalent direct CMake/CTest entry (smoke target in a sanitizer build):

```bash
cmake -S . -B build-sanitizer/asan-ubsan \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DWEFT_SANITIZER=asan-ubsan
cmake --build build-sanitizer/asan-ubsan \
  --target weft_sanitizer_smoke_concurrency_lifecycle -j
ctest --test-dir build-sanitizer/asan-ubsan --output-on-failure \
  -R weft_sanitizer_smoke_concurrency_lifecycle
```

CTest in a sanitizer build also registers `stress_*` fixtures. The stress
matrix is expected to pass under ASan+UBSan, TSan and plain builds; the
engine-dependent real-box64 fixtures listed below report an explicit SKIP
under TSan instead of a false pass.

## Stress matrix coverage

Pure Weft / mock-engine fixtures link `weft_sanitizer_core` directly and run
the production code instrumented by ASan+UBSan / TSan:

- concurrent hostfunc register/resolve/dispatch/unregister of distinct
  entries: `stress_callback_hostfunc_concurrent`,
  `stress_bridge_registry_lifecycle`, `stress_callback_lifecycle`;
- bridge transparency and unregister visibility (scalar, double, struct,
  inout, dl_api ops pin): `stress_callback_bridge_contract`;
- persistent host threadpool across repeated `weft_load`/`weft_unload`
  cycles: `stress_runtime_threadpool_reload`;
- signal fastpath/lock-order/legal lifecycle concurrency: `stress_signal_fastpath`,
  `stress_signal_lock_deadlock`, `stress_signal_unload_race`;
- fork/atfork/atexit state reset and child teardown:
  `stress_exit_fork_atexit_core`;
- loader legal lifecycle, final close-failure stub retention, unrelated and
  non-final close, LINKMAP/fixup failure and resolver-call failure rollback,
  and concurrent distinct-library open/resolve/call/close using a strong mock
  engine: `stress_loader_mock_lifecycle`;
- stack/ABI boundaries and large arguments: `stress_abi_large_stack_args`,
  `stress_stack_engine_stack_bounds`.

Real-engine fixtures run under ASan+UBSan and plain builds against the
unsanitized `build/libweft.so` + `build/libweft-engine.so` by default.
`stress_exit_cleanup`, `stress_loader_engine_unload` and
`stress_loader_old_stub` honor `WEFT_LIBWEFT` as an override path for
`libweft.so`; `stress_abi_engine_reentrant` honors `WEFT_ENGINE_PATH` as an
override path for `libweft-engine.so`. Under TSan they print an explicit
`[SKIP]` because the unsanitized box64 engine/JIT/signal runtime cannot
coexist with the TSan runtime in the same process:

- `stress_abi_engine_reentrant` (real box64 nested call/reentrancy); pure Weft
  callback/bridge concurrency fixtures above remain instrumented under TSan.
- `stress_exit_cleanup` (real guest exit/atexit); pure Weft fork/atexit
  coverage is `stress_exit_fork_atexit_core`.
- `stress_loader_engine_unload` and `stress_loader_old_stub` (real engine
  reload/stub/IFUNC rollback); pure Weft mock coverage is
  `stress_loader_mock_lifecycle` (including LINKMAP and resolver-call
  rollback failures).

`run_sanitizers.sh` counts rc=77 as `skipped`, never as `passed`, and always
prints `passed=... skipped=... failed=...` in the summary. The smoke target
(`weft_sanitizer_smoke_concurrency_lifecycle`) exercises production
registry/bridge dispatch across create/register/dispatch/unregister/prune/
destroy lifecycle and concurrent distinct-entry workers.

## x87 fallback interpreter performance observation (non-gating)

On the LoongArch64 host, a temporary 500k-iteration guest microbenchmark
(median of 5 trials) observed:

- x87 `long double` loop: `dynarec=0` 697.1 ms, `dynarec=1` 726.4 ms (~4%
  slower). With x87 instructions routed through the fallback interpreter under
  `dynarec=1`, the workload receives no JIT acceleration.
- SSE `double` loop: `dynarec=0` 66.6 ms, `dynarec=1` 2.01 ms (~33x faster);
  x87-heavy code was ~360x slower than the equivalent SSE JIT path in this
  microbenchmark.

This is an informational observation only (correctness remains validated by
`abi.x87_precision_cw` and `isa.x87_longdouble`); no timing assertion gates
the sanitizer matrix.

## Unsupported-toolchain behavior

Before configuring, the script compiles/runs a tiny threaded probe with the
requested sanitizer flags. If the selected `CC` or host lacks the sanitizer
runtime, it prints an explicit `[SKIP] sanitizer.<kind>: ...` reason plus the
compiler/runtime log, and reports non-zero (not counted as a pass). Alternative
verification: rerun with a sanitizer-capable `CC` (for example
`CC=clang tests/sanitizer/run_sanitizers.sh ...`) or execute the documented
direct CMake commands in a toolchain that supports the sanitizer, recording the
platform limitation in the task report.
