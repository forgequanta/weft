# Weft sanitizer entry (task 1.6)

`tests/sanitizer/run_sanitizers.sh` is the reproducible ASan+UBSan / TSan
build and run entry. It configures isolated build trees under
`build-sanitizer/<kind>/` (configurable with `--build-root` or
`WEFT_SANITIZER_BUILD_ROOT`), compiles only the requested test/tool target(s)
and the sanitized copy of the Weft sources, and runs them with bounded time.

Sanitizer flags are applied only to `weft_sanitizer_core` and the test/tool
executables (`weft_sanitizer_smoke_*`, `stress_*`); the release
`libweft.so`/`weft_core` targets are never instrumented by this option, even
in a sanitizer build directory.

## Commands

```bash
# Clean minimal smoke: ASan+UBSan and TSan (expected PASS on this host)
tests/sanitizer/run_sanitizers.sh
tests/sanitizer/run_sanitizers.sh asan-ubsan
tests/sanitizer/run_sanitizers.sh tsan

# Known-red stress fixture (see below); reproducible non-zero exit
tests/sanitizer/run_sanitizers.sh --stress asan-ubsan
tests/sanitizer/run_sanitizers.sh --stress tsan

# Ordinary (non-sanitized) build of the same targets
tests/sanitizer/run_sanitizers.sh --plain --stress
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

CTest in a sanitizer build also registers `stress_*` fixtures; the current
`stress_bridge_registry_lifecycle` is intentionally known-red until the
lifecycle tasks fix the target bug.

## Current red evidence (captured on this host)

Host: LoongArch64, GCC 14.2.0 (Loongnix 14.2.0-19), glibc, libasan.so /
libubsan.so / libtsan.so available; both sanitizer runtimes work.

`tests/sanitizer/run_sanitizers.sh --stress asan-ubsan`:

```
==ERROR: AddressSanitizer: heap-use-after-free ... weft_x64_classify_type / validate_ffi_type_size
[FAIL] sanitizer.asan-ubsan.stress_bridge_registry_lifecycle: exited rc=134
```

`tests/sanitizer/run_sanitizers.sh --stress tsan`:

```
WARNING: ThreadSanitizer: data race ... parsed_clear / weft_sig_free / entry_free
[FAIL] sanitizer.tsan.stress_bridge_registry_lifecycle: exited rc=66
```

`tests/sanitizer/run_sanitizers.sh --plain --stress` may finish with rc=0 on an
ordinary build because the use-after-free does not reliably observably crash
without a sanitizer; the sanitizer runs are the reproducible red evidence for
`tests/stress/bridge/stress_registry_lifecycle.c` (concurrent token dispatch
racing unregister+prune, review finding LIF-02 / registry lifecycle).

## Unsupported-toolchain behavior

Before configuring, the script compiles/runs a tiny threaded probe with the
requested sanitizer flags. If the selected `CC` or host lacks the sanitizer
runtime, it prints an explicit `[SKIP] sanitizer.<kind>: ...` reason plus the
compiler/runtime log, and reports non-zero (not counted as a pass). Alternative
verification: rerun with a sanitizer-capable `CC` (for example
`CC=clang tests/sanitizer/run_sanitizers.sh ...`) or execute the documented
direct CMake commands in a toolchain that supports the sanitizer, recording the
platform limitation in the task report.
