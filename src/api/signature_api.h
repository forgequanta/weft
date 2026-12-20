#ifndef WEFT_API_SIGNATURE_API_H
#define WEFT_API_SIGNATURE_API_H

#include <stddef.h>
#include <stdint.h>

#include "weft.h"
#include "weft_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Internal integration hooks for signature-aware method stubs (task 3.7).
 *
 * signature_api.c deliberately has no link-time dependency on
 * weft_engine_* / libweft-engine.so. Runtime/loader integration installs the
 * per-context engine call and dlsym hooks below via
 * weft_api_signature_set_ops(). Test code injects mock hooks.
 *
 * engine_call fills guest return registers in regs->rax/rdx/xmm[0..1] and, for
 * long double (D) returns, writes the raw x87 extended bytes into x87_ret[16].
 * For guest calls with a >16B aggregate return, rdi contains the hidden sret
 * pointer supplied by signature_api (allocated with alloc_sret if provided,
 * else a host heap buffer usable by mocks; real engine wiring may provide a
 * guest allocator via alloc_sret/free_sret).
 */
typedef int (*weft_api_engine_call_fn)(weft_ctx *w, void *entry,
                                       weft_guest_regs *regs,
                                       unsigned char x87_ret[16],
                                       void *user);

typedef int (*weft_api_dlsym_fn)(weft_ctx *w, void *handle,
                                 const char *name, void **out_entry,
                                 void *user);

typedef void *(*weft_api_alloc_sret_fn)(weft_ctx *w, size_t size,
                                        void *user);
typedef void (*weft_api_free_sret_fn)(weft_ctx *w, void *ptr, void *user);

typedef struct weft_api_signature_ops {
    weft_api_engine_call_fn engine_call;
    weft_api_dlsym_fn dlsym;
    weft_api_alloc_sret_fn alloc_sret;
    weft_api_free_sret_fn free_sret;
    void *user;
} weft_api_signature_ops;

/* Install/replace hooks for ctx. Existing cached stubs for ctx are
 * invalidated (generation bump) so stale engine bindings cannot be reused.
 * Passing ops == NULL clears hooks. The ctx pointer is treated as an opaque
 * key and is never dereferenced by this module. */
int weft_api_signature_set_ops(weft_ctx *w, const weft_api_signature_ops *ops);

/* Clear hooks for ctx (equivalent to set_ops(w, NULL)). */
int weft_api_signature_clear_ops(weft_ctx *w);

/* Invalidate and remove all cached stubs and state for ctx. Must be called
 * from weft_unload/context teardown. Old stub function pointers remain
 * permanently safe to call: each stub has a permanent thunk in a fixed-size
 * pool whose slot is tombstoned (slot->rec=NULL), so calls return safe default
 * zero values without touching the engine or freed state. Idempotent. */
void weft_api_signature_ctx_destroy(weft_ctx *w);

/* Invalidate all currently cached stubs for ctx without discarding its ops
 * or context state. Old stub pointers remain permanently safe to call and
 * fail without touching the engine. */
void weft_api_signature_invalidate_stubs(weft_ctx *w);

/* Internal loader hook: precisely invalidate only stubs owned by one dlopen
 * handle (called when the handle's final reference is closed). */
void weft_api_signature_invalidate_handle(weft_ctx *w, void *handle);

/* Precise global-stub invalidation by actually unloaded ELF address ranges.
 * Only RTLD_DEFAULT/global stubs whose entry lies in one of the ranges are
 * tombstoned; explicit handle stubs follow handle-close invalidation. */
void weft_api_signature_invalidate_entries(weft_ctx *w,
                                           const void *const *starts,
                                           const size_t *sizes, size_t count);
void weft_api_signature_invalidate_global_stubs(weft_ctx *w);

/* Internal loader handle pin helpers used by weft_dlsym_with_signature to keep
 * a handle from being dlclosed while symbol resolution and stub creation are
 * in progress. kind_out is 0 (untracked/no-op), 1 (normal handle), or
 * 2 (global pseudo-handle). Unknown handles are untracked so injected mock
 * hooks remain usable; a known handle that is closing returns WEFT_ERR_BUSY.
 * Callers must pair a successful (kind != 0) claim with a release. */
int weft_loader_handle_claim(weft_ctx *w, void *handle,
                             uint64_t *generation_out, int *kind_out);
int weft_loader_handle_claim_resolved(weft_ctx *w, void *handle,
                                      uint64_t *generation_out);
void weft_loader_handle_release(weft_ctx *w, void *handle, uint64_t generation,
                                int kind);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_API_SIGNATURE_API_H */
