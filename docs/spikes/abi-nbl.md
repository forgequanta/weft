# ABI / variadic / long double & NBL behavior spike (task 2.7)

Date: 2026-12-16/17
Host: LoongArch64 (LA64), Loongnix 25, gcc 14.2, glibc 2.43, libffi 3.4.8
(`FFI_CLOSURES=1`, `FFI_DEFAULT_ABI=3`), zig 0.17.1.

Reproduce:

```bash
cd /home/wgq/workspace/weft
tests/spikes/ffi_abi_spike.c --build-run
tests/spikes/nbl_probe.sh
```

Both scripts are repeatable, keep scratch files outside the repository
(`ffi_abi_spike` uses `$TMPDIR/opencode` or `/tmp/opencode`;
`nbl_probe.sh` uses `mktemp -d /tmp/opencode/nbl-probe.XXXXXX` and removes it
unless `NBL_PROBE_KEEP=1`). Neither script modifies system libraries nor copies
NBL binaries into the repository.

---

## 1. libffi 3.4.8 capability boundary (LoongArch64)

Runner: `tests/spikes/ffi_abi_spike.c` (polyglot source/runner; also compiles
with `gcc -std=c11 -O2 -Wall -Wextra ... -lffi`; supports `--build-run` in C
`main` and via bash ENOEXEC text fallback). Final observed output:

```
libffi ABI=3 FFI_CLOSURES=1 sizeof(long double)=16
[PASS] scalar_int_call_closure: call=ok closure=ok (expect 75)
[PASS] scalar_pointer_call_closure: call=ok closure=ok (pointer arithmetic)
[PASS] scalar_float_double_call_closure: call=ok closure=ok (expect 5.25)
[PASS] scalar_small_int_ext_call_closure: call=ok closure=ok (sign/zero extension)
[PASS] scalar_bool_return_call_closure: call=ok closure=ok (bool return uint8/ffi_arg)
[PASS] scalar_small_return_rvalue_ffi_arg_probe: sub-word return stores 8B ffi_arg (post bytes zeroed=7/8); ffi_arg rvalue safe=yes -- use ffi_arg-sized return storage
[PASS] s8: sizeof=8 ffi_size=8 ffi_align=4 call=ok closure=ok
[PASS] s12: sizeof=12 ffi_size=12 ffi_align=4 call=ok closure=ok
[PASS] s16l: sizeof=16 ffi_size=16 ffi_align=8 call=ok closure=ok
[PASS] s16d: sizeof=16 ffi_size=16 ffi_align=8 call=ok closure=ok
[PASS] s16m: sizeof=16 ffi_size=16 ffi_align=8 call=ok closure=ok
[PASS] s16f4: sizeof=16 ffi_size=16 ffi_align=4 call=ok closure=ok
[PASS] s8f: sizeof=8 ffi_size=8 ffi_align=4 call=ok closure=ok
[PASS] s24: sizeof=24 ffi_size=24 ffi_align=8 call=ok closure=ok
[PASS] s32: sizeof=32 ffi_size=32 ffi_align=8 call=ok closure=ok
[PASS] array_param_pointer_call_closure: call=ok closure=ok (array param decays to pointer)
[PASS] array_in_struct_expanded_call: sizeof=12 expanded-to-3-sint call=ok
[PASS] union_4B_sint32_mapping_call_closure: sizeof=4 mapped-as-sint32 call=ok closure=ok
[PASS] union_8B_mixed_uint64_mapping_call_closure: sizeof=8 mapped-as-uint64 call=ok closure=ok
[SKIP] union_16B_synthetic_struct_mapping: sizeof=16 mapped-as-struct{dd} call=FAIL closure=FAIL; libffi lacks FFI_TYPE_UNION and LoongArch host ABI treats 16B union differently from struct -> synthetic mapping unsafe
[PASS] bitfield_32bit_storage_unit_call_closure: sizeof=4 mapped-as-u32 call=ok closure=ok (fields: a=5 b=17 c=171 d=4660)
[PASS] bitfield_8bit_storage_unit_call_closure: sizeof=1 mapped-as-u8 call=ok closure=ok (raw in=182 ref=191 out=191)
[PASS] long_double_binary128_call_closure: sizeof=16 ffi_size=16 align=16 1+2^-60 exact: call=ok closure=ok
[PASS] multiarg_int_overflow_call_closure: 10 int args (>6 int regs): call=ok closure=ok
[PASS] multiarg_double_overflow_call_closure: 10 double args (>8 fpr regs): call=ok closure=ok
[PASS] multiarg_mixed_overflow_call_closure: 8 int + 10 double mixed stack overflow: call=ok closure=ok
[PASS] variadic_ffi_call_ints: prep_cif_var=0 fixed=1 total=4 out=60 (expect 60)
[PASS] variadic_ffi_call_mixed_types: prep_cif_var=0 mixed int/double out=5.00 (expect 5.00)
[PASS] variadic_ffi_call_overflow: prep_cif_var=0 9 int varargs out=45 (expect 45)
[PASS] variadic_closure_static_cif: prep_cif_var=0 nargs=4 closure=ok r=63 (expect 63)
[PASS] variadic_closure_overflow: prep_cif_var=0 overflow closure=ok r=54 (expect 54)
[SKIP] variadic_closure_dynamic_runtime_signature: libffi closure CIF fixes total arg count/types at creation; a per-call NBL runtime signature needs a closure cache or a custom LoongArch trampoline

SUMMARY: PASS=30 FAIL=0 SKIP=2
```

### What can be used directly

- `ffi_call` and `ffi_closure_alloc` + `ffi_prep_closure_loc` for scalars
  (`int*`, `float`, `double`, pointer, small ints `B/b/S/s/I/i/L/l`, `bool`
  mapped to `ffi_type_uint8`) and both directions of return.
- Structs **by value and by return** for 8, 12, 16, 24, 32 B, including:
  - `{int,int}`, `{int,int,int}`, `{long,long}`;
  - mixed INTEGER+SSE (`{double,double}`, `{int,double}`, `{float,int}`,
    `{float,float,float,float}`);
  - >16 B MEMORY/sret (`24B {long,long,long}`, `32B {double x4}`).
  `ffi_prep_cif` computes the compiler-identical size/alignment/classification
  on LoongArch64 host and libffi passes/returns them correctly.
- `long double` (`sizeof=16`, `ffi_type_longdouble` size/align 16): full
  IEEE binary128 precision preserved by libffi, verified with `1 + 2^-60`
  exactly in both `ffi_call` and closure directions.
- Multi-argument register overflow: 10 ints (>6 int regs), 10 doubles (>8 FPR
  regs), and 8 int + 10 double mixed overflow all work for call and closure.
- Variadic `ffi_call`: `ffi_prep_cif_var(cif, abi, nfixed, ntotal, ...)`
  works with fixed+vararg types (including default-promoted double/mixed and
  9-vararg stack overflow).
- Variadic closure **when the complete arg count/types are known at CIF
  creation**: `ffi_prep_cif_var` + `ffi_prep_closure_loc` works; the closure
  callback sees `cif->nargs == ntotal` and all arguments (including overflow
  args on the stack). Verified with total=4 and total=10.

### Limits / caveats found (must be handled by weft)

1. **Sub-word return storage is 8-byte `ffi_arg` on LA64**
   (`scalar_small_return_rvalue_ffi_arg_probe`): `ffi_call` with an `uint8`
   (and likely other sub-word integer/bool) return type stores a full
   `ffi_arg` (8 bytes) into `rvalue`; passing a bare `uint8_t` local caused
   7 adjacent stack bytes to be zeroed, corrupting later variables. Weft's
   ffi stub/dispatcher MUST pass `ffi_arg`-sized storage as `rvalue` for
   sub-word integer/bool returns and truncate afterwards (and closure
   callbacks should write `ffi_arg`-sized return storage too).
2. **No union/array/bitfield native ffi types**:
   - libffi exposes no `FFI_TYPE_UNION`, `FFI_TYPE_ARRAY`, or bitfield
     metadata.
   - Arrays in parameters decay to pointers (handled by `ffi_type_pointer`);
     fixed arrays inside structs must be expanded into repeated members (verified
     for `struct { int a[3]; }`).
   - Bitfields must be represented by their storage unit(s): `BF32` (4 B) as
     `ffi_type_uint32` and `BF8` (1 B) as `ffi_type_uint8` both round-trip
     correctly when the storage type matches the compiler layout. The weft
     layout/classifier (3.2/3.3) must produce that mapping; libffi cannot
     validate bit offsets itself.
   - Union mapping is incomplete on LoongArch **host** ABI: `union {int;float;}`
     mapped to `sint32` and `union {long;double;}` mapped to `uint64` worked,
     but a 16 B union (`union { double v[2]; }`) mapped to synthetic
     `struct {double,double}` failed in both call and closure: the LoongArch
     compiler passes/returns 16 B unions differently from structs, while libffi
     only knows the synthetic struct. Do not assume union == struct on LA64.
3. **Variadic closure is static-CIF**: a closure created from a `ffi_cif`
   prepared by `ffi_prep_cif_var` only works for that fixed total arg count and
   type list. For NBL-style per-call runtime signatures (variable count/types)
   a single libffi closure is insufficient; options are a cache of closures
   keyed by runtime signature or a custom LoongArch trampoline.
4. `_Complex` is out of scope (not probed; spec says unsupported).

---

## 2. NBL 0.8.53 behavior probe

Environment / how it is run:

- SDK header/binary present at `/tmp/opencode/nbl-ref/nbl-0.8.53`
  (`VERSION=0.8.53 SOURCE=3edbfd5`).
- The official binary is Loongnix-20-targeted; the probe runs read-only against
  the dev-compatible runtime at `/opt/baidunetdisk/nbl` (already prepared by
  the `prepare_dev_sdk.py` method; libnbl patched to `GLIBC_2.36`, `$ORIGIN`
  runpath, compat shims, exit parked). If `/opt/baidunetdisk/nbl` is absent,
  `nbl_probe.sh` prepares a temporary copy under its mktemp directory using
  `loong-apps/.../nbl-bridge/tools/prepare_dev_sdk.py`; it never modifies the
  SDK in place and never copies NBL into the weft repo.
- Host program is compiled with gcc and links `-ldl -Wl,--no-as-needed -lm`.
  **Environment finding**: the long-double (`D`) path in this dev
  `libbox64-shared.so` references `fegetround` but the library does not link
  `libm`; without host `-lm` (forced with `--no-as-needed`) any `D` call fails
  at runtime with `undefined symbol: fegetround`. The probe script forces
  `BOX64_DYNAREC=0`, `BOX64_NOBANNER=1`, `BOX64_LOG=0`.
- `libnbl.so` uses `guarantee failed: ...` (abort/SIGABRT) for illegal
  signatures/types/callback signatures. The probe isolates those cases in
  child processes to record the signal and error text.

Final script result (`NBL_PROBE SUMMARY: PASS=19 FAIL=0 SKIP=0`):

### 2.1 `dlsym_with_signature` / `method_stub`: `V` / `A` / `D`

| Probe | Observation |
|---|---|
| `D` via `dlsym_with_signature(handle, "guest_ldadd", "DFDD")` | Works: `1.5L + 2.25L = 3.75`. |
| `D` via `method_stub("DFDD", raw_guest_entry)` | Works: returns `3.75`. |
| `D` precision (`guest_ldthird` returning `1.0L/3.0L`) | NBL returns `0.33333333333333331483`, i.e. **double-rounded**, `exact=0` vs x86 80-bit `1/3`. NBL's `dlsym_with_signature` `D` path works structurally (x87 <-> binary128) but loses extended precision (effectively down to 53-bit double precision). |
| `D` guest->host hostfunc (`DFDD`) | Works: `host_ld_add(1.5L, 2.25L) = 3.75`. |
| `V` in `dlsym_with_signature` (`"iFiV"`) | **Rejected by parser**: child aborts (SIGABRT) with `guarantee failed: Illegal nbl_signature(iFiV)`. Host->guest variadic wrapper stubs are unsupported in NBL 0.8.53. |
| `V` in `method_stub` (`"iFiV"`) | Same: SIGABRT, `Illegal nbl_signature(iFiV)`. |
| `A` in `dlsym_with_signature` (`"iFiA"`) | Same: SIGABRT, `Illegal nbl_signature(iFiA)`. Host->guest va_list wrapper stubs are unsupported in NBL 0.8.53. |
| Plain guest `int guest_vsum(int, ...)` / `int guest_va_take(int, va_list)` | Cannot be resolved through NBL's signature stubs with `V`/`A`; only fixed signatures are accepted. |
| `V`/`A` in `register_hostfunc*` (guest->host direction) | Supported (see below). `register_hostfunc` plain with `A` and no runtime-signature callback fails at call time with `guarantee failed: Illegal v_signature: ` (observed in manual probe); `with_callback*` is required for `V`/`A`. |
| `method_stub` cache | Log shows `method_stub (%) exist` and returns existing stub for same signature/entry; stub lookup is by signature/entry in libnbl. |

**Direction conclusion**: NBL 0.8.53 supports `V`/`A`/`D` only in the
**guest -> host** hostfunc registration direction (with runtime signature
callbacks / policy). For **host -> guest** stubs, `D` works (but with
double-precision truncation), while `V` and `A` are rejected by the signature
parser and abort the process. Any weft contract requiring host -> guest
varargs/va_list must be implemented by weft itself (libffi variadic packing /
custom code), not by relying on NBL semantics.

### 2.2 `register_hostfunc_with_callback` / `_arg` / `_with_vaargs_policy`

All callback probes use x86_64 guest compiled with `zig cc ... -O0`, passing
host pointers directly into guest functions, with `NBL_LOG=2/3` logs visible.

1. **`with_callback` with `V` (`iFiV` + `vFpp`)**
   - Registration succeeds: `register_hostfunc_with_callback(host_vsum,
     "host_vsum", "iFiV", get_sig, "vFpp")`.
   - Callback `c_entry(void *ctx, char *out_sig)` is invoked with `ctx` = value
     of the fixed argument immediately before `V` (observed `ctx=0x3` for
     `count=3`; for `"iFiiV"` with fixed args `(1,2)`, `ctx=0x2`, the last
     fixed arg, not a pointer to the frame). For `with_callback_arg`, `ctx` is
     the value of the selected fixed argument (`callback_arg_index`, 0-based
     among fixed args).
   - `out_sig` must be written as a full NBL signature with at least the
     `<ret>F` two-character prefix: e.g. `"vFiii"` for 3 int varargs. NBL
     effectively appends `out_sig + 2` to the base signature before `V`:
     logs show `guest_serial. strcat real_signature=iFiViii(iFiV+vFiii)`.
   - Passing `"iii"` without the prefix yields the wrong real signature
     (`iFiVi`, because the first 2 chars are stripped) and wrong marshalling
     (probe `cb_out_sig_short` reproducibly returns a garbage value != 60
     instead of 60). Both `vF...` and `iF...` prefixes work for the int case
     (the return letter is ignored for the appended vararg part).
   - With the correct `vFiii`, guest `call_v4(cb, 3, 10, 20, 30)` reaches host
     `host_vsum` with `count=3`, args `10,20,30`, sum `60`.
   - **Overflow**: runtime `vFiiiiiiii` + guest fixed+8 int args reaches host
     with all 8 varargs (including stack overflow): sum `45`.
   - **Default promotions / doubles**: runtime `vFdd` + guest `(0.5,0.25)`
     reaches host as `double,double` correctly (return `31`).
   - **`A` (va_list) with `with_callback`**: guest function builds x86_64
     `va_list` and calls host callback pointer; registration `"iFiA"` +
     runtime `"vFii"` reaches host `host_va(int tag, va_list)` with `tag=7,
     a=4, b=5` (return `745`). So guest x86_64 `va_list` -> LA64 host
     `va_list` conversion works for this case.
   - **`with_callback_arg` with `V`**: `"iFpV"`, callback `"vFpp"`,
     `callback_arg_index=0` passes the selected fixed pointer (`"FMT"`) to
     `c_entry`, runtime `"vFii"` reaches `host_fmt(fmt="FMT", a=4, b=5)`.
   - **`with_callback_arg` with `A`**: `"iFpA"`, index 0, callback writes
     `"vFii"` for guest `call_vafmt(cb,"FMT",4,5)` reaches
     `host_vafmt(fmt="FMT", a=4, b=5)` (`45`).
   - **`c_signature` restrictions**: only `vFpp` (and nominally `vFppp` per
     error text) accepted; `"vFp"` aborts with
     `guarantee failed: TODO: vaargs/valist only support vFpp and vFppp.`
     (`cbsig_bad` probe, SIGABRT). Manual probe with `vFppp` also aborted with
     `v_signature(vFppp) out of range: first_arg_index=-1 args_len=1`; treat
     `vFppp` as broken/unverified in 0.8.53 and use `vFpp`.
   - **NUL/NULL termination policy `with_vaargs_policy`**:
     - `NBL_VAARGS_NULL_TERMINATED` only accepts `vaargs_type='p'`;
       `vaargs_type='i'` aborts with
       `guarantee failed: unsupported null-terminated vaargs type: i`
       (`policy_badtype` probe, SIGABRT).
     - `include_terminator=true` scans until NULL and **includes the NULL
       terminator as an extra `p` argument** in the marshalled signature:
       guest `cb(tag,"a","b",NULL)` logs `real_signature=iFpVppp` and host
       reads `[a][b]<NULL>`, count `2`; empty list `cb(tag,NULL)` logs
       `real_signature=iFpVp` and host reads `<NULL>`, count `0`.
     - `include_terminator=false` scans until NULL but **excludes the
       terminator from the marshalled arguments**: guest `cb(tag,NULL)` logs
       `real_signature=iFpV` with no varargs; host's first `va_arg` reads
       uninitialized register/stack (non-NULL garbage; probe deliberately
       returns without dereferencing to stay safe). Therefore
       `include_terminator=false` is unsafe for C functions that themselves
       expect to consume a NULL sentinel (they need the terminator present);
       only choose it when the callee knows the argument count by other means.
     - Observed for `include_terminator=false` with 3 pointers: NBL passes no
       NULL; host reading until NULL runs past the passed args (and crashed in
       the manual probe). This matches the header's wording "whether the
       trailing terminator is counted as a regular argument".
   - **Error handling**: NBL aborts on invalid signatures/types/callbacks via
     `guarantee failed`, not a graceful `false`/NULL return. Weft should return
     `WEFT_ERR_INVALID`/`WEFT_ERR_SIGNATURE`/`WEFT_ERR_UNSUPPORTED` instead of
     aborting; tests should cover these negative paths.

2.x Probe script stdout summary (key excerpts):

```
[PASS] selftest: nbl_load+dlopen+dlsym_with_signature iFii add(3,4)=7
[OBS] D precision guest->host: guest 1/3 exact=0 ... got 0.33333333333333331483
[PASS] d_signature: dlsym_with_signature DFDD add=3.75; D conversion works but extended precision is lost
[PASS] d_method: method_stub DFDD add=3.75
[NBL][ERR ] guarantee failed: Illegal nbl_signature(iFiV)
[PASS] v_guest_dlsym: NBL aborted in child signal=6 (Aborted); expected guarantee failure, not graceful error
[NBL][ERR ] guarantee failed: Illegal nbl_signature(iFiV)
[PASS] v_method_stub: NBL aborted in child signal=6 (Aborted); expected guarantee failure, not graceful error
[NBL][ERR ] guarantee failed: Illegal nbl_signature(iFiA)
[PASS] a_guest_dlsym: NBL aborted in child signal=6 (Aborted); expected guarantee failure, not graceful error
guest_serial. strcat real_signature=iFiViii(iFiV+vFiii)
[OBS] host_vsum count=3 args=10,20,30 sum=60
[PASS] cb_v: ...
[OBS] out_sig without <ret>F prefix produced wrong result ... 
[PASS] cb_out_sig_short: ...
[OBS] host_sum8 first=1 args=2,3,4,5,6,7,8,9 sum=45
[PASS] cb_v_overflow: ...
[OBS] host_vmix f=1 x=0.50 y=0.25
[PASS] cb_v_mix: ...
[OBS] c_entry(ctx)=0x... str=FMT
[OBS] host_fmt fmt=FMT a=4 b=5
[PASS] cb_arg_fmt: ...
[OBS] host_va tag=7 a=4 b=5
[PASS] cb_a: ...
[OBS] host_vafmt fmt=FMT a=4 b=5
[PASS] cb_a_arg: ...
[OBS] host_ptrs_count tag=tag vals=[a][b]<NULL> count=2
[PASS] policy_true: ...
[OBS] host_ptrs_count tag=tag vals=<NULL> count=0
[PASS] policy_true_empty: ...
[OBS] host_ptrs_isnull1 ... first_ptr_is_null=0 ...
[PASS] policy_false: ...
[NBL][ERR ] guarantee failed: unsupported null-terminated vaargs type: i
[PASS] policy_badtype: NBL aborted in child signal=6 (Aborted); ...
[NBL][ERR ] guarantee failed: TODO: vaargs/valist only support vFpp and vFppp.
[PASS] cbsig_bad: NBL aborted in child signal=6 (Aborted); ...
[PASS] d_hostfunc: guest->host hostfunc DFDD long double add=3.75
NBL_PROBE SUMMARY: PASS=19 FAIL=0 SKIP=0
```

---

## 3. Decision inputs for tasks 3.2 / 3.3 / 3.4 / 3.5 / 4.4

### 3.2 (`layout.c`, `D` conversion)

- NBL's `D` conversion is structurally present but **not accurate**: `1/3`
  returned from x86 guest becomes double-rounded
  (`0.33333333333333331483`), `1.0L + 2^-60` loses the `2^-60` term. Never
  copy that behavior or raw-copy the 16 bytes (x86 80-bit padded to 16 vs
  LA64 binary128 differ).
- Weft must implement a real by-value x87 80-bit <-> IEEE binary128
  conversion preserving 64-bit significand/rounding/NaN/Inf/±0; test vectors
  should include `1/3`, `1+2^-60`, subnormals, NaN payload/signaling class,
  Inf, ±0 and double-rounding boundaries.
- libffi itself preserves full binary128 for host `long double` (verified
  exact `1+2^-60`), so 3.4 can pass host `long double` through
  `ffi_type_longdouble` once 3.2/3.3 supply the converted values for guest
  x87.

### 3.3 (`classify.c`, `x64_pack.c`)

- libffi/cross-check confirms the usual x86_64 SysV classes for 8/12/16/24/32
  B structs and mixed INT/SSE fields (including sret >16 B) are expressible and
  testable; libffi on LA64 matches compiler layout for `{int,int}`,
  `{int,int,int}`, `{long,long}`, `{double,double}`, `{int,double}`,
  `{float*4}`, `{float,int}`, 24 B, 32 B.
- Arrays only exist flat inside structs for ABI classification; expand them to
  members in order. Bitfields occupy storage units of their declared base type
  and must be packed by the layout module; libffi has no bit-level metadata.
- Unions overlap members at offset 0; SysV classification merges field classes
  per eightbyte (INTEGER wins over SSE when merged; MEMORY rules apply). Do not
  model union as a sequential struct. Also note a LoongArch **host** ABI
  difference discovered: a 16 B union passed/returned by value does not use
  the same register convention as a synthetic `struct{double,double}` under
  libffi; 3.4 must handle this explicitly (see below).
- Variadic x86_64 rules still need weft's packer: `AL` = number of vector regs
  used, default promotions (`float`->`double`, small ints->`int`), register
  save area for `va_list`, overflow stack. NBL does not provide a host->guest
  `V`/`A` oracle (it aborts), so implement from the SysV spec and validate
  with zig guest functions.

### 3.4 (`src/stub/ffi_stub.c`)

- **No general self-made LoongArch trampoline is needed** for the normal ABI
  surface: libffi 3.4.8 closures cover scalars, all tested structs by value and
  return (8/12/16/24/32 B, mixed INT/SSE, sret), `long double` exact
  binary128, register overflow (>6 int / >8 float), and variadic calls/closures
  when the total signature is fixed at CIF creation.
- Required implementation rules from the probe:
  1. Allocate `ffi_arg`-sized return storage for sub-word integer/bool returns
     (`uint8/uint16/bool/int8/int16`) before `ffi_call` and truncate; avoid
     bare `uint8_t` rvalues (libffi writes 8 bytes on LA64). Likewise have
     closure callbacks write `ffi_arg`-sized return storage for sub-word types.
  2. Build synthetic `ffi_type` for structs/arrays (expanded members) and
     bitfields (storage units) from 3.2/3.3 layout/class metadata.
  3. Union: libffi has no union type. 4/8 B cases mapped to matching scalar
     worked; >8 B (16 B tested) synthetic struct mapping is unsafe on
     LoongArch host ABI. For by-value unions larger than 8 B (or complex
     unions where host class differs from struct), return an explicit
     `WEFT_ERR_UNSUPPORTED` unless/until a custom LA64 call path is added.
     Pointer-to-union is of course just a pointer.
  4. Variadic closures: create a closure/CIF per complete runtime signature
     (`ffi_prep_cif_var` with `nfixed`/`ntotal` and all types). For NBL-style
     runtime signature callbacks that vary per call, either cache closures by
     runtime signature or add a custom trampoline; one closure cannot accept
     varying total arg counts/types.
  5. `D` values must be converted by 3.2 before packing; libffi passes
     `long double` correctly.

### 3.5 (`vaargs.c`, `va_pack.c`)

- NBL 0.8.53 **rejects `V` and `A` in `dlsym_with_signature` /
  `method_stub`** (host->guest) with SIGABRT, so there is no usable NBL oracle
  for host->guest variadic/va_list calls. Weft must implement x86_64 SysV
  variadic packing itself: set `AL`, default promotions, register save area
  and overflow stack, and construct x86_64 `va_list`
  (`{gp_offset, fp_offset, overflow_arg_area, reg_save_area}`) when passing
  `A` to guest.
- NBL's guest->host `A` path works (guest x86 va_list -> host LA64 va_list
  through runtime signature callback), including 2 args and 8-int overflow;
  use that as a behavioral reference for the data model (runtime signature
  supplies the variadic types).
- Guard against invalid `V`/`A` combos by returning explicit errors rather than
  NBL's `guarantee failed` abort.

### 4.4 (`src/bridge/vaargs.c`, variadic hostfunc semantics)

Implement the documented NBL API behavior, with safer errors:

- `register_hostfunc_with_callback(entry, name, sig, c_entry, c_sig)`:
  - `c_entry` signature observed as `vFpp` (`void (*)(void *ctx, char *out_sig)`);
    validate `c_sig` and reject unsupported ones with `WEFT_ERR_SIGNATURE`
    (NBL accepts only vFpp/vFppp and aborts otherwise; vFppp was broken in
    0.8.53, so support vFpp and treat vFppp as unsupported unless implemented).
  - `ctx` for default `V`/`A` = value of the last fixed argument before the
    tail marker (manual probe `iFiiV` with fixed `(1,2)` gave `ctx=2`).
  - Runtime `out_sig` produced by `c_entry` is an NBL signature string; the
    observed NBL implementation uses `out_sig + 2` (skips return letter +
    `F`) appended to the base fixed signature. Document this and accept both
    full `<ret>F<args>` and a clearly documented prefix convention; at minimum
    support `vF...`/`iF...` as tested.
  - Marshalled varargs support default promotions (double), int/pointer, and
    >register overflow (8 int varargs verified).
- `register_hostfunc_with_callback_arg(..., callback_arg_index)`:
  - Selects the 0-based fixed argument (among args after `F` before `V`/`A`)
    and passes its value as `ctx` to `c_entry`; verified pointer arg `"FMT"`
    for `iFpV` and `iFpA` index 0.
- `register_hostfunc_with_vaargs_policy(..., NBL_VAARGS_NULL_TERMINATED,
  vaargs_type, include_terminator)`:
  - Only `vaargs_type='p'` is supported by NBL for NULL-terminated policy;
    weft should return `WEFT_ERR_UNSUPPORTED` for other types instead of
    aborting.
  - `include_terminator=true`: include the trailing NULL as a regular `p`
    argument in the call (NBL's real signature gains an extra `p`; host
    `va_arg` sees `<NULL>`). Verified with 0 and 2 preceding pointers.
  - `include_terminator=false`: discover the terminator for scanning but do
    not pass it to the callee (real signature has no trailing `p`); host
    `va_arg` then reads out-of-bounds/non-NULL garbage. Implement this exact
    semantic for compatibility, document that callers of C NULL-terminated
    APIs generally need `include_terminator=true` (or the count-aware host
    callback form), and add negative tests.
- NBL error behavior: illegal signature/policy/type/callback signature triggers
  `guarantee failed` + SIGABRT. Weft's registry/API must instead return error
  codes (`WEFT_ERR_INVALID`/`WEFT_ERR_SIGNATURE`/`WEFT_ERR_UNSUPPORTED`) without
  killing the host, and tests should exercise these paths.

---

## 4. Environment / SKIP notes

- SDK present locally: `/tmp/opencode/nbl-ref/nbl-0.8.53` (read-only; version
  `0.8.53`). Dev runtime used read-only from `/opt/baidunetdisk/nbl`.
- If `/opt/baidunetdisk/nbl` is absent, `nbl_probe.sh` runs
  `prepare_dev_sdk.py --sdk-dir <SDK> --out <mktemp>/nbl-dev` and reports
  `[SKIP]` with exit 0 if the input SDK or prepare tool is unavailable.
- `fegetround` / libm requirement is specific to this dev
  `libbox64-shared.so`; the probe forces `-Wl,--no-as-needed -lm` in the host
  build and notes this as an environment issue, not a weft dependency.
- Neither probe requires modifying system libraries or copying NBL binaries.
