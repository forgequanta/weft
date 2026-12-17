# Callback bridge mechanism spike (task 2.4)

Date: 2026-12-17
Submodule base: `third_party/box64` `weft` branch (task 2.3 commit `2c42588d1f8c4f785c07fda182d430b2b9df16b9`)

## Goal

Allow x86_64 guest code to invoke a **raw host (LoongArch64) function pointer**
passed as a value, e.g. `int call_host_scale(int (*fn)(int), int x) { return fn(x); }`,
with scalar C ABI argument/return marshalling, under both box64 interpreter
(`dynarec=0`) and dynarec (`dynarec=1`).

Without registering a bridge, jumping to the raw host pointer makes the guest
execute LoongArch64 machine code as x86_64 code. The spike's isolated child test
confirms this fails with `SIGILL` (signal 4) in both modes.

## Mechanism implemented

`third_party/box64/libweft/weft_engine.c` now implements the real
`weft_engine_make_callback_bridge(e, host_entry, signature, token)`:

1. Validate engine/host_entry/signature and look up `signature` in a generated
   table of box64's existing generated `wrapper_t` functions.
   - `libweft/gen_my_symbol_table.sh` now generates two lookup tables into
     `build/box64/weft_my_symbols.c`:
     - `weft_engine_lookup_my_symbol(name)`: existing `my_*` hidden native
       wrapper lookup used for wrapped libraries (fixes the CMake
       semicolon-separated object-list handling as well).
     - `weft_engine_lookup_wrapper(signature)`: maps wrapper signature names
       (from `src/wrapped/generated/wrapper.h`) to their `wrapper_t` function
       pointer, intersected with symbols actually defined by `mainobj` objects.
   - The generated wrapper for a signature (e.g. `iFi`, `iFii`, `dFd`, `dFdd`)
     already decodes x86_64 SysV guest arguments from `x64emu_t` (`R_RDI...`,
     `getXMM(...)`, stack overflow) and calls the native function pointer with
     the host LoongArch64 ABI, then writes the return value back (`R_RAX` /
     `getXMM(0)`).
2. Allocate a small engine-owned cache entry keyed by `(host_entry, signature)`
   (protected by the engine recursive `op_lock`). Repeated calls with the same
   host entry + signature return the same bridge; using the same host entry
   with a different signature is rejected as a conflict (because `addAlternate`
   can only hold one alternate per address).
3. Call `AddCheckBridge(my_context->system, wrapper, host_entry, 0, signature_copy)`
   to allocate an x86 bridge entry (`onebridge_t`) and
   `addAlternate(host_entry, (void*)bridge_addr)` so `getAlternate()` maps the
   raw LA64 address to the bridge in interpreter and dynarec dispatch paths.
4. The bridge layout is the standard box64 x86 "out of emulator" sequence:
   `CC 'S' 'C' <wrapper> <host_fn> <C3 ret> ...`.
   - **Interpreter**: executes the `INT3`, `x64Int3()` recognizes the `SC`
     signature, sets `R_RIP` to the bridge's `ret` byte, and invokes
     `wrapper(emu, host_fn)` which calls the host function with decoded
     arguments; after return the guest executes the bridge's `ret` back to the
     caller.
   - **Dynarec LA64**: `FillBlock64`/`getAlternateJump` sees the alternate jump
     for the host address and compiles the bridge bytes; the `0xCC` bridge
     path either inlines the wrapper (`isSimpleWrapper`) or calls
     `const_int3` -> `x64Int3` -> wrapper, then resumes at the bridge's `ret`.
   - Observed working for both box64-generated simple wrappers and the
     integer/double cases exercised by the test.
5. No new public symbol was required: only the existing
   `weft_engine_make_callback_bridge` export is used; export surface remains
   `weft_engine_*` only and `ldd` remains free of `libbox64`/`libnbl`.

## Test coverage (`tests/spikes/run_callback_bridge.sh`)

Guest library (`zig cc -target x86_64-linux-gnu -shared -fPIC`) exports:
`add(int,int)`, `call_host_scale(int (*)(int), int)`,
`call_host_combine(int (*)(int,int), int,int)`,
`call_host_scale_d(double (*)(double), double)`,
`call_host_combine_d(double (*)(double,double), double,double)`.
The host test uses raw host pointers (`&host_scale`, etc.) and links only
`build/libweft-engine.so`.

All checks PASS (exit code 0) in both `dynarec=0` and `dynarec=1`:

- `host_scale` (`iFi`): guest call with `x=5` -> `57` (`x*10+7`).
- `host_combine` (`iFii`): `(3,4)` -> `304`.
- `host_dscale` (`dFd`): `2.0` -> `6.0`.
- `host_dcombine` (`dFdd`): `(4.0,3.0)` -> `10.5`.
- `host_reenter` (`iFii`): host callback re-enters guest `add(3,4)` via
  `weft_engine_call`; result `14` (nested guest -> host -> guest).
- 4 host threads x 50 calls each through the same bridge: all correct, 200
  host calls counted.
- Repeated `make_callback_bridge` same entry/signature returns the same bridge.
- Unsupported signature (`iFH{ii}`) and same host pointer with different
  signature return NULL with readable errors in `weft_engine_dlerror`.
- Raw host pointer **without** bridge, in an isolated forked child: child dies
  with signal 4 (`SIGILL`) in both modes (expected failure).
- Export/dependency checks: GLOBAL/WEAK dynamic exports only
  `weft_engine_*`; the four `LOCAL t` `.dynsym` glue symbols (`calloc`,
  `dlopen`, `dlsym`, `free`) remain non-exported; `ldd` has no
  `libbox64`/`libnbl`.

## Signature / parameter limitations (spike scope)

- Supported signatures are exactly the scalar wrapper signatures present in
  box64's generated `wrapper.h` and compiled into `mainobj` (e.g. `vFv`, `iFi`,
  `iFii`, `iFip`, `pFp`, `dFd`, `dFdd`, `fFf`, etc.; arbitrary combinations
  generated by box64 are available automatically through
  `weft_engine_lookup_wrapper`). NBL aggregate syntax such as `H{...}`,
  `U{...}`, arrays, `D` (long double), `V`/`A` is **not** supported by this
  spike; those return `NULL` + "unsupported signature" and are deferred to
  task 4.5/2.7/weft-core dispatcher.
- The wrapper decodes x86_64 SysV ABI arguments using box64's generated
  wrappers; NBL type aliases not matching a box64 wrapper name are not mapped
  yet.
- Reentrant calls were tested through `weft_engine_call` from the host
  callback; box64's blob/int3 path keeps per-thread `x64emu_t` state and the
  generated wrapper re-reads the current guest registers, so concurrent host
  threads with separate emulator contexts work.

## Unregister / lifecycle limitation and task 4.5 plan

- `addAlternate` has no delete API: the alternate map and bridge bricks live
  until `FreeBridge`/`cleanAlternate` at engine cleanup. Registering another
  signature for the same host pointer is therefore rejected as a conflict.
- This spike does **not** implement `weft_unregister_hostfunc`. Per design D4,
  task 4.5 should keep bridge allocations alive (never free while JIT blocks may
  retain addresses) and tombstone registry tokens so dispatcher calls after
  unregister return a safe diagnostic failure; cleanup of engine context frees
  bridge bricks and engine-owned cache entries after quiescing.
- Engine cleanup frees its callback cache entries after `FreeBox64Context`
  destroys the bridge/alternate tables; callers must not call guest/callback
  paths concurrently with cleanup (contract already documented in D6/D8).

## Reproduce

```bash
cd /home/wgq/workspace/weft
tests/spikes/run_callback_bridge.sh
```

Generated artifacts live under `build/spikes/callback_bridge/`.
