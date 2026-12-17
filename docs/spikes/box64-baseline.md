# box64 baseline & libffi closure spike (task 2.1)

Date: 2026-12-16
Host: LoongArch64 (48-bit VA), gcc 14.2, glibc 2.43, libffi 3.4.8, zig 0.17.1

## box64 baseline

- Submodule: `third_party/box64`
- Fixed commit: `f9d704df57af33b0c4409cb00e9ef4cb46a2e648`
- Verify: `git -C third_party/box64 rev-parse HEAD`

### Build

Out-of-source CMake build succeeded with:

```bash
cmake -S third_party/box64 -B build/box64 \
    -DLIBBOX64=ON \
    -DLARCH64=ON \
    -DLARCH64_DYNAREC=ON \
    -DNOBOX64=ON \
    -DNOGIT=ON
cmake --build build/box64 -j"$(nproc)"
```

Notes:

- `-DLARCH64=ON` is required (it selects the `LA64`/LoongArch target macros and
  `-march=loongarch64`; `-DLARCH64_DYNAREC=ON` alone only enables the dynarec
  source list and does not define the host platform).
- `-DNOBOX64=ON` skips the CLI executable; `-DNOGIT=ON` avoids reliance on git
  metadata. `-DLIBBOX64=ON` builds the `libbox64` SHARED target plus
  `libbox64_support` (including `libbox64/src/libbox64.c`) and the original
  `mainobj`/interpreter/dynarec objects.
- Default `BOX32=ON` was left enabled, so the build also compiles the 32-bit
  wrapped sources. That makes the full build relatively heavy (on this 8-core
  LoongArch machine the bulk of the wall time was the final `ld` of the 103 MB
  `RelWithDebInfo` shared library). It is not required for the 64-bit baseline
  spike and could be disabled with `-DBOX32=OFF` in later tasks if desired
  (this spike did not test that combination).
- box64's CMake writes `third_party/box64/src/git_head.h` into the source tree,
  but that file is covered by the submodule's `.gitignore`; `git -C
  third_party/box64 status --short` remained clean and no box64 source file was
  modified.

### Artifact

- `build/box64/libbox64.so` (~103 MB, `RelWithDebInfo`)
- Exported `libbox64_*` API observed with `nm -D --defined-only`:

```
libbox64_add_library_path
libbox64_bridge_callback
libbox64_call
libbox64_dlclose
libbox64_dlopen
libbox64_dlsym
libbox64_error
libbox64_fini
libbox64_init
libbox64_is_guest_address
libbox64_is_init
libbox64_patch_module_def
```

Header: `third_party/box64/libbox64/include/libbox64.h`. The API is scalar-only
for calls (`libbox64_call` format: first character is the return type, remaining
characters are one per argument, using box64's `i/u/I/l/L/p/w/W/c/C/f/d` letters;
there is no struct/varargs support). Double/float arguments are passed as raw
IEEE-754 bit patterns in the `uint64_t` argument array (see
`libbox64/system/libbox64.py`). `libbox64_bridge_callback` only supports the two
hardcoded signatures `vppp` and `ppLpp`.

### Baseline guest call

`tests/spikes/run_baseline.sh` generates a minimal guest library in
`build/spikes/baseline/` and compiles it with:

```bash
zig cc -target x86_64-linux-gnu -shared -fPIC -O2 \
    -o build/spikes/baseline/libguest_baseline.so \
    build/spikes/baseline/guest_baseline.c
```

The guest exports `add(int,int)`, `hello(void) -> int`, `greet(void) -> const char*`,
`scale(double,double) -> double`, `bump(int)` (static state). The host is linked
against `libbox64.so` and uses only the public API (`libbox64_init/dlopen/dlsym/
call/is_guest_address/dlclose/fini`).

Observed output (script invoked with `BOX64_LOG=0` to keep the log quiet):

```
== [1/4] box64 libbox64 baseline build ==
[skip] reusing existing /home/wgq/workspace/weft/build/box64/libbox64.so
[ok] /home/wgq/workspace/weft/build/box64/libbox64.so

== [2/4] libffi closure / ffi_call spike ==
libffi ABI=3, FFI_CLOSURES=1
[PASS] libffi closures available (FFI_CLOSURES=1)
[PASS] closure int(7,5) == 75
[PASS] closure double(1.5,4.0) == 5.0
[PASS] closure pointer arg/return ("hello world"+6 == "world")
[PASS] closure struct IntPair{11,6}(3) == {14,18}
[PASS] ffi_call native_sub(9,4) == 59
[PASS] ffi_call native_mix(2.5,7) == 14.5
[PASS] ffi_call native_pair({20,5},4) == {16,9}
ffi_closure: ALL PASS

== [3/4] build minimal x86_64 guest library with zig ==
.../libguest_baseline.so: ELF 64-bit LSB shared object, x86-64, version 1 (SYSV), dynamically linked, with debug_info, not stripped

== [4/4] host runner via libbox64 public API ==
[PASS] libbox64_init() succeeded
[PASS] libbox64_dlopen() loaded guest .so
[PASS] libbox64_dlsym() resolved add/hello/greet/scale/bump
[PASS] libbox64_call add(3,4) == 7
[PASS] libbox64_call hello() == 42
[PASS] libbox64_call greet() == "hello from x86_64"
[PASS] libbox64_call scale(2.5,4.0) == 11.25
[PASS] libbox64_call bump() preserves guest static state (5 then 12)
[PASS] libbox64_is_guest_address(add) == true
[PASS] libbox64_is_guest_address(host main) == false
[PASS] libbox64_dlclose() succeeded
baseline_host: ALL PASS (0 failure(s))

run_baseline: PASS
```

Exit code: `0`.

## libffi closure / ffi_call verification (LoongArch64)

Header: `/usr/include/loongarch64-linux-gnu/ffi.h` (libffi 3.4.8);
`#include <ffi.h>` is found in the default gcc search path, no extra `-I`
needed. `FFI_CLOSURES` is `1`.

Build/run:

```bash
gcc -std=c11 -O2 -Wall -Wextra tests/spikes/ffi_closure.c -lffi \
    -o build/spikes/ffi_closure
./build/spikes/ffi_closure
```

Verified:

- `ffi_closure_alloc` + `ffi_prep_cif` + `ffi_prep_closure_loc` creating a
  host-callable function pointer, with closure callbacks that read arguments
  and write a return value for:
  - `int(int, int)` -> computed `75`
  - `double(double, double)` -> computed `5.0`
  - `const char*(const char*, int)` -> pointer arithmetic, returned pointer
  - `IntPair(IntPair, int)` where `IntPair` is a 2-int struct passed and
    returned by value -> `{14, 18}`
- `ffi_call` invoking native C functions:
  - `int(int, int)` -> `59`
  - `double(double, int)` -> `14.5`
  - `IntPair(IntPair, int)` struct argument and struct return -> `{16, 9}`
- All 8 checks PASS, exit code 0.

Limitations / not covered by this spike:

- Only fixed-arity closures were tested. Variadic closures (`ffi_prep_cif_var`),
  `long double`/`D` conversion, bitfields, unions/arrays, and mixed
  integer/float struct layouts are deferred to task 2.7 (`abi-nbl` spike) and
  the ABI/stub tasks.
- Closure argument count/stack overflow behavior beyond this small fixed set is
  not covered here.

## Other findings

- **libpython preloading**: `libbox64_init()` unconditionally executes
  `my_dlopen(emu, "libpython3.so", RTLD_NOW|RTLD_GLOBAL)`. With `BOX64_LOG=2`
  this shows `Using native(wrapped) libpython3.so` and `libbox64: wrapped
  libpython in the global scope`. This is one of the reasons weft task 2.2
  uses a dedicated engine target without `libbox64.c`/`libpython_*`.
- **Exit/fini behavior**: in this single-threaded smoke test `libbox64_dlclose`
  and `libbox64_fini()` returned and the process exited with code 0 (no crash).
  `libbox64_fini()` calls `endBox64()` and sets a `finished` flag; source shows a
  subsequent `libbox64_init()` returns an error (`the libbox64 runtime cannot be
  re-initialized after fini`), so libbox64 is a one-shot singleton. The
  multithreaded `exit()`/`fini` crash baseline is covered separately by task 2.5.
- **`libbox64_call` format pitfall**: the format string includes the return type
  first, so calling `double scale(double, double)` requires `"ddd"` (not `"dd"`).
- **Signal/no-main-ELF behavior**: `libbox64_init` sets `no_main_elf=1` and uses
  the original box64 signal setup path; this baseline spike did not audit host
  signal handler replacement (task 2.8).

## Reproduce

```bash
cd /home/wgq/workspace/weft
tests/spikes/run_baseline.sh
```

The script reuses `build/box64/libbox64.so` when present and otherwise runs the
CMake configure/build command above from scratch. All generated artifacts live
under `build/` (gitignored).
