/*
 * compat/runtime/nbl_runtime.h -- Weft-backed replacement for the NBL shim
 * runtime interface used by generated wrappers (nbl-bridge runtime contract).
 *
 * Generated wrappers include "runtime/nbl_runtime.h" and call:
 *   nbl_rt_ensure(), nbl_rt_resolve(), nbl_rt_register_cb().
 * The implementation in compat/weft_nbl_runtime.c uses only the public
 * libweft.so API (weft_load/weft_dlopen/weft_dlsym_with_signature/
 * weft_register_hostfunc/...); libnbl.so is not needed.
 */
#ifndef WEFT_COMPAT_NBL_RUNTIME_H
#define WEFT_COMPAT_NBL_RUNTIME_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Lazily create the Weft context and dlopen the guest x86_64 library.
 * Returns true when the guest library is ready.  Thread-safe. */
bool nbl_rt_ensure(void);

/* Resolve a host-callable stub for `name` with NBL signature `nbl_signature`.
 * Returns NULL on error (never aborts).  Thread-safe. */
void *nbl_rt_resolve(const char *name, const char *nbl_signature);

/* Register a host callback pointer for a frozen callback proto id.
 * NULL fn_ptr/sig returns 0 (caller passes NULL through to guest).
 * Returns 0 on success/reuse, -1 on failure.  Thread-safe. */
int nbl_rt_register_cb(void *fn_ptr, uint32_t proto_id, const char *sig);

/* Weft extension helpers (not used by generated wrappers):
 * unregister one callback bridge and shut down/release the current Weft
 * context so a later nbl_rt_ensure() can reload it. */
int nbl_rt_unregister_cb(void *fn_ptr);
void nbl_rt_shutdown(void);

/* Implemented by generated/nbl_shim.c: returns the NBL signature for a
 * callback proto id, or NULL for an unknown id. */
const char *nbl_generated_cb_sig(uint32_t proto_id);

/* Opt-in diagnostics: WEFT_NBL_LOG=1, BE_NBL_LOG=1 or BE_DEBUG=1. */
void nbl_rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void nbl_rt_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#ifdef __cplusplus
}
#endif

#endif /* WEFT_COMPAT_NBL_RUNTIME_H */
