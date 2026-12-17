# Legacy `exit()` crash baseline reproduction (task 2.5, TDD red)

Date: 2026-12-17
Host: LoongArch64 (48-bit VA), gcc 14.2, glibc 2.43, zig 0.17.1
Baseline: `third_party/box64` commit `f9d704df57af33b0c4409cb00e9ef4cb46a2e648`,
built as `build/box64/libbox64.so` with `LIBBOX64=ON` (no box64 source changes).

## Purpose

This is the red baseline evidence for task 2.6 (exit semantics fix, design D5):
the unmodified `my_exit()` in `third_party/box64/src/wrapped/wrappedlibc.c`
calls `endBox64()` before terminating. `endBox64()` performs global teardown
(`CallAllCleanup`/`RunElfFini`/`FreeBox64Context`, clearing `my_context` and
unmapping/freeing guest/dynarec state) while other host threads are still
executing guest code through `libbox64_call`. Those workers then fault in
freed/unmapped state. This spike reproduces that defect reproducibly and keeps
the evidence for regression comparison even after 2.6 fixes `my_exit`.

## Files

- `tests/baseline/build_legacy.sh` — builds or reuses the legacy
  `build/box64/libbox64.so` with the task 2.1 out-of-source CMake command:
  `cmake -S third_party/box64 -B build/box64 -DLIBBOX64=ON -DLARCH64=ON -DLARCH64_DYNAREC=ON -DNOBOX64=ON -DNOGIT=ON`
  and `cmake --build build/box64 -j`. Never edits box64 source.
- `tests/initial/suites/exit_legacy/guest_exit_stress.c` — x86_64 guest library
  compiled with `tests/initial/build_guest.sh` (`zig cc -target
  x86_64-linux-gnu -shared -fPIC -O2`). Exports `spin_work(int)` (translated
  arithmetic + `malloc`/`memset`/`free` contention) and `guest_exit(int)`
  (calls guest libc `exit(code)`).
- `tests/initial/suites/exit_legacy/runner_exit_legacy.c` — host runner linked
  against legacy `libbox64.so`. Starts N host worker threads that continuously
  call `libbox64_call(spin_work, "ii", ...)`; workers synchronize on a
  `pthread_barrier_t`, then the main thread calls
  `libbox64_call(guest_exit, "vi", {42})`. A `SIGALRM` handler converts a hang
  into `[TIMEOUT]` + exit code 124; setup failures print
  `[FAIL] exit_legacy.setup: ...` and exit non-zero (2..6).
- `tests/initial/suites/exit_legacy/repro.sh` — builds fixtures under
  `build/exit_legacy/` (or `WEFT_EXIT_LEGACY_OUT`), runs repeated attempts,
  classifies observed outcomes, and returns 0 only when baseline defect
  evidence is reproduced. All generated artifacts/logs live under `build/`
  (gitignored) or a `mktemp` work dir.

## Reproduction command

```bash
cd /home/wgq/workspace/weft
tests/initial/suites/exit_legacy/repro.sh
```

Defaults: 6 worker threads, 2,000,000 guest loop iterations per call, 5 s host
alarm timeout (plus `timeout -k 2 (timeout+3)` outer guard), 8 attempts,
`BOX64_LOG=1` so the box64 signal-handler diagnostic is captured. Optional
flags: `--attempts N`, `--threads N`, `--iters N`, `--timeout SEC`,
`--force-build`, `--no-crash`. `BOX64_DYNAREC=0` can be exported to also
observe interpreter-mode faults; default leaves dynarec at box64's default.

Observed output (single run, 2026-12-17):

```text
[PASS] build_legacy: reusing /home/wgq/workspace/weft/build/box64/libbox64.so
[OBS] exit_legacy repro: threads=6 iters=2000000 timeout=5s attempts=8 BOX64_LOG=1
[OBS] attempt 1/8: rc=42 kind=hidden-crash (exit code 42 but 2 worker SIGSEGV/SIGBUS marker(s) 'Sigfault/Segbus while quitting, exiting silently') log=/home/wgq/workspace/weft/build/exit_legacy/attempt_1.log
[OBS] evidence excerpt from /home/wgq/workspace/weft/build/exit_legacy/attempt_1.log:
  13:[OBS] exit_legacy: 6 worker threads active, calling guest_exit(42)
  14:[BOX64] [BOX64] Sigfault/Segbus while quitting, exiting silently
  15:[BOX64] Sigfault/Segbus while quitting, exiting silently
[PASS] exit_legacy.reproduced: attempt=1 rc=42 kind=hidden-crash (exit code 42 but 2 worker SIGSEGV/SIGBUS marker(s) 'Sigfault/Segbus while quitting, exiting silently')
[PASS] exit_legacy.reproduced: sample_log=/home/wgq/workspace/weft/build/exit_legacy/repro_sample.log
```

Exit code: `0` (defect reproduced). The latest raw log is copied to
`build/exit_legacy/repro_sample.log`; per-attempt logs are
`build/exit_legacy/attempt_<N>.log`.

## What is observed (stability)

- 10 consecutive default `repro.sh` runs: **10/10 reproduced** on attempt 1.
  - 5 runs: visible crash, shell exit status `139` (SIGSEGV, signal 11).
  - 5 runs: shell exit status `42` **with** one or more box64 worker diagnostic
    lines `Sigfault/Segbus while quitting, exiting silently`.
- Earlier parameter exploration (same baseline build):
  - `BOX64_DYNAREC=0` with 4 threads / 100k iters: 8/10 visible SIGSEGV
    (rc=139), 2/10 hidden-crash (rc=42 + quitting SIGSEGV log).
  - Single-thread, terse loop with `BOX64_LOG=2`: ~20% visible SIGSEGV.
- Why exit code 42 can be misleading: box64's signal handler in
  `third_party/box64/src/libtools/signals.c` sees `box64_quit` set by
  `endBox64()` and on `SIGSEGV`/`SIGBUS` executes
  `_exit(box64_exit_code)` ("Sigfault/Segbus while quitting, exiting
  silently"). Thus a worker crash during teardown is sometimes converted into
  a normal-looking exit code 42. `repro.sh` explicitly treats the diagnostic
  marker as crash evidence rather than a clean 42.

## Crash stack / fault evidence

Raw sample log excerpt (hidden-crash, exit code 42):

```text
[OBS] exit_legacy: 6 worker threads active, calling guest_exit(42)
[BOX64] [BOX64] Sigfault/Segbus while quitting, exiting silently
[BOX64] Sigfault/Segbus while quitting, exiting silently
```

Visible SIGSEGV observed with `BOX64_DYNAREC=0` under gdb (worker thread,
reproduced on first gdb attempt with 4 threads / 200k iters):

```text
Thread 5 "final_runner" received signal SIGSEGV, Segmentation fault.
0x00007ffff4e4b588 in Run (emu=emu@entry=0x7fffd8000880, step=0)
    at /home/wgq/workspace/weft/third_party/box64/src/emu/x64run.c:2250
2250            nextop = F8;
#0  Run (emu=..., step=0) at src/emu/x64run.c:2250
#1  EmuRun (emu=..., use_dynarec=1) at src/dynarec/dynarec.c:277
#2  DynaCall (emu=..., addr=0x7fff0000...) at src/dynarec/dynarec.c:179
#3  RunFunctionFmtArrayInternal (...) at src/tools/callback.c:739
#4  RunFunctionFmtArray (...) at src/tools/callback.c:755
#5  libbox64_call (...) at libbox64/src/libbox64.c:349
#6  worker_main ()
```

In dynarec mode gdb also catches a worker fault inside a freed/unmapped
translated block (`0x7ffff7be0218 in ??`). Under `strace -f` the faulting
addresses include the guest ELF mapping region (`0x7fff00003778`, SEGV_MAPERR)
and freed context/emulator addresses (`0x1268`), with several worker threads
faulting concurrently.

## Failure mode analysis / hypotheses

1. Guest `exit(42)` is wrapped to `my_exit()`. It sets `box64_quit`, calls
   `endBox64()` globally, then `exit(42)`.
2. The host worker threads are calling `libbox64_call()` on guest code and are
   not part of `g_active_emu_workers` (they are host-created threads, not
   guest `pthread_create` workers), so `endBox64()` does not wait for them
   before running cleanup.
3. `endBox64()` runs `CallAllCleanup`/`RunElfFini` and `FreeBox64Context()`,
   which unloads/frees the guest ELF, dynarec bookkeeping, `maplib` and the
   global context while workers are still in `DynaCall`/`Run`.
4. Workers then execute/fetch from unmapped guest memory or read freed
   emulator/context state, producing SIGSEGV/SIGBUS. Because `box64_quit` is
   already set, the signal handler may silently `_exit(42)` (hiding the crash);
   otherwise the process dies with signal 11.
5. Hypothesis for the D5 fix (task 2.6): in `WEFT_EXIT_LINUX`, `my_exit()`
   should perform guest thread cleanup (`CallAllCleanup`) and delegate to host
   `exit(code)` **without** calling `endBox64()` global teardown/free; `_exit`/
   `_Exit` must map to direct `_exit(code)` with no cleanup. That keeps guest
   memory/context/dynarec alive until process termination, so worker threads
   cannot race freed/unmapped state.

## `--no-crash` semantics

`repro.sh --no-crash` is an observation-only mode: it runs one attempt, prints
raw evidence as `[OBS]`, and **never emits `[PASS]`**. If crash evidence is
observed it exits 0 (observation recorded); if the attempt exits 42 cleanly
without crash evidence it prints `[FAIL] repro --no-crash: no baseline crash
evidence observed` and returns non-zero (never a false PASS). Sample:

```text
[OBS] repro --no-crash: running single observation attempt (threads=6 iters=2000000 timeout=5s)
[OBS] evidence excerpt from .../attempt_1.log:
  13:[OBS] exit_legacy: 6 worker threads active, calling guest_exit(42)
  14:[BOX64] [BOX64] Sigfault/Segbus while quitting, exiting silently
[OBS] repro --no-crash: observed baseline defect: hidden-crash (...)
[OBS] repro --no-crash: observation only, no [PASS] verdict emitted
```

## Mapping to task 2.6 regression

After 2.6 fixes `my_exit`/`my__exit`, task 2.5's baseline script must keep
reproducing against the **legacy unmodified baseline** build (`build/box64`)
as the red record, while the new `tests/initial/suites/exit/run.sh` suite (2.6)
uses the fixed engine and asserts:

- guest `exit(42)` terminates process with code 42 and no SIGSEGV/SIGABRT/
  timeout or quitting-SIGSEGV log marker across repeated multithreaded runs;
- guest `atexit`/`__cxa_atexit` runs exactly once;
- `_exit(43)`/`_Exit(44)` skip cleanup and exit with the requested code;
- `PARK`/`RETURN_ERROR` debug policies behave as configured.

The legacy baseline repro remains intentionally red (`repro.sh` returns 0
because the defect is reproduced), and the exit suite becomes green only after
the fix.
