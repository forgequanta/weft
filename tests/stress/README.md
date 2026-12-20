# Weft sanitizer stress fixtures

Layout:

```
tests/stress/<domain>/
  stress_<case>.c      # self-contained stress/lifecycle fixture
```

- `<domain>` groups stress cases by area (`bridge`, `runtime`, `loader`,
  `signal`, `exit`, `abi`, ...). Later tasks add their business-specific
  fixtures under `tests/stress/<domain>/`; this skeleton does not implement
  those domain tests.
- Every `.c` file whose basename starts with `stress_` is auto-discovered by
  `cmake/WeftSanitizers.cmake` and registered as target
  `stress_<domain>_<case-without-stress-prefix>`.
- Targets link `weft_sanitizer_core` in a sanitizer build
  (`-DWEFT_SANITIZER=asan-ubsan|tsan`) or normal `weft_core` in an ordinary
  build. Sanitizer flags are applied only to these test/tool targets and their
  sanitized core copy, never to `libweft.so`/`weft_core` release artifacts.
- Fixture conventions:
  - print `[PASS] <name>: ...` and exit 0 on success;
  - print `[FAIL] <name>: ...` and exit non-zero on failure;
  - keep wall-clock bounded (the sanitizer script wraps runs with `timeout`);
  - honor `WEFT_STRESS_ITERS` when a deterministic iteration override helps
    reproduce/investigate a race;
  - do not require external network or pre-created `/tmp` paths; use `TMPDIR`
    and clean up on failure.
- Run via the sanitizer entry:
  - `tests/sanitizer/run_sanitizers.sh` (smoke, ASan+UBSan and TSan);
  - `tests/sanitizer/run_sanitizers.sh --stress asan-ubsan` or
    `... --stress tsan` (full stress matrix; current results, platform SKIP
    reasons and known cross-module findings are recorded in `docs/testing.md`
    chapter 8 for task 7.2).
- A fixture that cannot run on a particular sanitizer/host (for example the
  unsanitized box64 engine/JIT under TSan) must print an explicit `[SKIP]`
  reason and return 77; the script counts rc=77 separately as skipped, not as
  PASS, and only returns non-zero when a real check fails.
