#ifndef WEFT_DL_API_H
#define WEFT_DL_API_H

/*
 * Weft loader API helper module (internal, not a public header).
 *
 * This module provides reusable per-context primitives for the future public
 * loader API (tasks 5.6/6.6):
 *
 *   - POSIX-style, thread-local dlerror storage with a small fixed number of
 *     slots: one for the global/default context (NULL), used for errors raised
 *     before a context exists (for example weft_load() failures), and one for
 *     the singleton context. Arbitrary or stale non-NULL pointers map to the
 *     same bounded context slot and are never dereferenced or recorded in any
 *     global node.
 *   - Handle registration/validation for dlinfo/dlsym calls.
 *   - dlinfo/dlsym wrappers that validate arguments, whitelist supported
 *     dlinfo requests, forward to engine hooks, and set readable errors.
 *
 * The module does not define any public weft_* symbol. All functions use the
 * weft_dlapi_ prefix. It never writes to stdout/stderr, never aborts, and is
 * thread-safe. Error storage is per-thread (thread-local), so errors set in
 * one thread are never visible in another thread, even for the same context.
 *
 * dlerror TTL follows POSIX dlerror(): a set error is consumed by the next
 * get/dlerror call on the same thread+context (subsequent calls return NULL).
 * Use peek/is_set when the diagnostic must be inspected without consuming.
 * The returned pointer remains valid until the next set/get on that
 * thread+context (or context destroy/re-init), as with POSIX dlerror.
 */

#include <stdarg.h>
#include <stddef.h>

#include "weft_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Maximum error message size including the terminating NUL. Longer messages
 * are safely truncated. */
#define WEFT_DLAPI_ERROR_MAX 512

/* Dlinfo/dlsym engine forwarding hooks. A hook returns WEFT_OK on success or a
 * negative weft_status on failure. Hooks may call weft_dlapi_error_set() to
 * provide custom error text; if they fail without setting text, the wrapper
 * supplies a generic readable message containing handle/request/symbol info.
 */
typedef int (*weft_dlapi_dlinfo_fn)(const weft_ctx *ctx, void *handle,
                                    int request, void *arg, void *user);

typedef int (*weft_dlapi_dlsym_fn)(const weft_ctx *ctx, void *handle,
                                   const char *symbol, void **out, void *user);

typedef struct weft_dlapi_ops {
    weft_dlapi_dlinfo_fn dlinfo;
    weft_dlapi_dlsym_fn dlsym;
    void *user;
} weft_dlapi_ops;

/* ------------------------------------------------------------------------- */
/* Per-context error storage (thread-local)                                  */
/* ------------------------------------------------------------------------- */

/* Error storage uses fixed thread-local slots and needs no per-context
 * registration; init(NULL) is accepted for compatibility. Returns WEFT_OK. */
int weft_dlapi_error_init(const weft_ctx *ctx);

/* Forget a context's handles, ops and the current thread's error slot.
 * Handles registered for the context become invalid. Idempotent. NULL resets
 * the default context's handles/ops and global current-thread error slot. */
void weft_dlapi_error_destroy(const weft_ctx *ctx);

/* Set the current thread's error for ctx from a printf-style format. Returns
 * WEFT_OK or WEFT_ERR_INVALID (NULL fmt). */
int weft_dlapi_error_set(const weft_ctx *ctx, const char *fmt, ...);
int weft_dlapi_error_set_v(const weft_ctx *ctx, const char *fmt, va_list ap);
int weft_dlapi_error_set_text(const weft_ctx *ctx, const char *text);

/* Clear the current thread's error for ctx without returning it. */
void weft_dlapi_error_clear(const weft_ctx *ctx);

/* POSIX dlerror semantics: return the current thread's error for ctx once and
 * clear it; subsequent calls return NULL. */
const char *weft_dlapi_error_get(const weft_ctx *ctx);
const char *weft_dlapi_dlerror(const weft_ctx *ctx);

/* Non-consuming inspection. */
const char *weft_dlapi_error_peek(const weft_ctx *ctx);
int weft_dlapi_error_is_set(const weft_ctx *ctx);

/* Formatting helpers: errors contain library path / symbol name / request id. */
int weft_dlapi_set_dlopen_error(const weft_ctx *ctx, const char *path,
                                const char *detail);
int weft_dlapi_set_dlsym_error(const weft_ctx *ctx, void *handle,
                               const char *symbol);
int weft_dlapi_set_dlinfo_error(const weft_ctx *ctx, void *handle, int request,
                                const char *detail);

/* ------------------------------------------------------------------------- */
/* Handle registration, dlinfo/dlsym forwarding                              */
/* ------------------------------------------------------------------------- */

int weft_dlapi_register_handle(const weft_ctx *ctx, void *handle);
int weft_dlapi_unregister_handle(const weft_ctx *ctx, void *handle);

/* Validate that handle is non-NULL and registered for ctx. Does not touch the
 * thread-local error state; if errbuf/errlen are provided, writes a readable
 * message there on failure. Returns WEFT_OK, WEFT_ERR_INVALID (NULL handle)
 * or WEFT_ERR_NOT_FOUND (unknown/closed handle). */
int weft_dlapi_validate_handle(const weft_ctx *ctx, void *handle,
                               char *errbuf, size_t errlen);

/* Install/copy or clear engine forwarding hooks for ctx. set_ops(ctx, NULL)
 * clears the hooks. */
int weft_dlapi_set_ops(const weft_ctx *ctx, const weft_dlapi_ops *ops);
int weft_dlapi_clear_ops(const weft_ctx *ctx);

/* Validate handle/request/arg, clear any previous error, and forward the
 * supported request to the registered dlinfo hook. Supported requests:
 * RTLD_DI_LINKMAP (arg must point to a writable void *). All other requests
 * return WEFT_ERR_UNSUPPORTED with a readable error. Returns WEFT_OK or a
 * negative weft_status (INVALID, NOT_FOUND, UNSUPPORTED, NOT_INIT, or the
 * hook's status). */
int weft_dlapi_dlinfo(const weft_ctx *ctx, void *handle, int request,
                      void *arg);

/* Validate handle/symbol and forward to the dlsym hook. Returns the resolved
 * symbol on success, or NULL with the thread-local error set on failure. */
void *weft_dlapi_dlsym(const weft_ctx *ctx, void *handle, const char *symbol);

/* Resolve which dlopen handle transitively owns a guest entry address. Used to
 * bind global/RTLD_DEFAULT signature stubs to the real owning handle so final
 * dlclose invalidates them even when requested through a global handle.
 * Returns WEFT_OK (owner_out may be NULL for main ELF/host symbols),
 * WEFT_ERR_UNSUPPORTED when no engine owner hook exists, or a negative status
 * (for example BUSY) if the entry belongs to an unloading/rejected ELF. */
int weft_loader_resolve_entry_owner(weft_ctx *w, void *entry, void **owner_out);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_DL_API_H */
