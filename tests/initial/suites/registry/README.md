# Registry / symbol-resolution hook suite (task 4.6)

This suite exercises the box64 elfloader symbol-resolution hook with the real
`libweft-engine.so`, the internal Weft registry (`src/registry/registry.c`) and
a small test resolver callback:

- `libguest_registry_main.so` references undefined `test_host_i` (PLT) and
  `test_host_data` (GOT) plus wrapped libc `strlen`.
- `hostfunc_now` / `hostdata`: resolver returns a registered host function
  (raw host entry with an engine-created bridge/alternate) or data address;
  guest calls/reads/writes succeed and requester/kind are reported.
- `priority_guest_lib`: a guest library loaded `RTLD_GLOBAL` first defines
  `test_host_i`/`test_host_data`; it wins over the resolver (resolver not
  called for those names).
- `priority_resolver_emulated`: resolver value overrides an emulated x86
  `DT_NEEDED` dependency.
- `priority_resolver_wrapped`: resolver value overrides a wrapped native libc
  symbol (`abs` via a volatile function pointer).
- `missing_now`: `RTLD_NOW` `dlopen` fails with `dlerror` containing the
  missing symbol name and requesting library name.
- `lazy_late_register` / `lazy_unresolved_safe`:
  - Zig/lld marks shared libraries `BIND_NOW` by default, so the lazy fixture
    is linked with `-Wl,-z,lazy`.
  - Under `RTLD_LAZY`, a missing symbol allows `dlopen` to succeed; the
    resolver is consulted again at the first PLT call, so registering the
    hostfunc after `dlopen` and before the first call succeeds (box64
    `PltResolver64` semantics).
  - If still unresolved at first call, box64 logs a `PltResolver` diagnostic
    and stops the current emulation safely (no host call, no SIGSEGV); the
    suite accepts either lazy dlopen success with safe first-call failure or
    an eager failure whose dlerror names the missing symbol.
- `hostdata_not_callable`: calling a symbol registered only as hostdata fails
  `dlopen` with a `dlerror` diagnostic from the resolver callback (the hook
  passes kind `FUNC`).
- `threaded`: concurrent registry register/find/unregister from a background
  thread while the resolver is used under the loader lock does not deadlock.
- `public_api` (task 4.7): a separate runner linked only against `libweft.so`
  exercises `weft_register_hostfunc` / `weft_register_hostdata` /
  `weft_unregister_hostfunc` with the same guest fixtures, verifying public
  resolver/dispatcher wiring, hostdata read/write and hostdata-not-callable,
  duplicate/conflict/invalid registration, unregister immediately removing
  symbol resolution visibility, and stale-context calls failing after
  `weft_unload`. Old bridge pointers after unregister/unload are UB and are
  not exercised as a safe-failure contract.

## Lock-ordering note

The resolver callback runs while box64's recursive `lib_loader_mutex` is held
(`my_dlopen` holds it for the whole load). The registry uses its own rwlock.
The safe order is box64 loader lock -> registry rwlock; resolver callbacks must
not synchronously wait for another thread that may be blocked on a loader
operation (same-thread recursive `dlopen` uses the recursive loader mutex).
