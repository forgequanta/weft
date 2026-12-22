#ifndef WEFT_RUNTIME_H
#define WEFT_RUNTIME_H

/*
 * Internal Weft runtime header (tasks 6.1 and later runtime modules).
 *
 * This header is not installed as part of the public API. It defines the
 * internal layout of weft_ctx (publicly opaque in weft_types.h), the internal
 * error helpers and the internal diagnostic log helpers. Public lifecycle
 * functions (weft_load/weft_unload/weft_dlerror) are implemented by
 * src/runtime/context.c and src/runtime/error.c.
 *
 * Ownership / lifetime notes:
 *   - weft_ctx is a process-global singleton handle with reference counting:
 *     repeated weft_load() calls with identical normalized configuration
 *     return the same pointer and increment the engine reference count; the
 *     engine is initialized on the first load and cleaned up when the last
 *     reference is unloaded. The single persistent handle address is reused
 *     after reload (live==0 marks stale; reloaded pointer is the new instance);
 *     this is an explicit contract, not a generation-token/ABA guarantee.
 *   - weft_ctx->library_paths / log_path / engine_config string pointers are
 *     owned copies; callers may free or mutate the weft_config strings passed
 *     to weft_load() as soon as it returns.
 *   - Error text is POSIX-dlerror style: weft_dlerror()/weft_error_get()
 *     return the pending error once and clear it; peek/inspect variants do
 *     not consume. Storage is thread-local and keyed by context pointer;
 *     NULL selects the per-thread global error used for weft_load failures.
 *   - Log messages go only to the configured log file (or stderr when opened
 *     without a path); they are never written to stdout.
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include "weft.h"
#include "weft_engine.h"
#include "runtime/fork.h"

#ifdef __cplusplus
extern "C" {
#endif

int weft_ctx_is_live(const weft_ctx *w);

typedef struct weft_log weft_log;
struct weft_core;

struct weft_ctx {
    struct weft_core *core;
    weft_engine *engine;
    weft_config config;
    weft_engine_config engine_config;
    weft_engine_memory_ops memory_ops;
    char *library_paths;
    char *log_path;
    weft_log *log;
    uint64_t generation;
    /* Atomic liveness flag (bit0=live). Accessed with __atomic builtins so
     * liveness checks and the signal fast path stay lock-free. */
    uint32_t state;
    weft_fork_state fork_state;
    int fork_state_initialized;
};

/* Lifecycle helpers (context.c). The historical pin names are retained as
 * simple liveness checks: there is no active count or unload BUSY negotiation.
 * pin() rejects a context whose final teardown is in progress so new public
 * entries fail; pin_callback() still allows in-progress guest fini/callback
 * cleanup, and is_closing() reports the simple teardown-in-progress bit. */
int weft_runtime_ctx_pin(weft_ctx *w);
int weft_runtime_ctx_pin_callback(weft_ctx *w);
void weft_runtime_ctx_unpin(weft_ctx *w);
int weft_runtime_call_enter_callback(weft_ctx *w);
int weft_runtime_ctx_is_closing(const weft_ctx *w);

/* Debug lock-order helpers (runtime_api.c): levels are ascending
 * state(10) -> module(30) -> registry(40). Engine hooks/guest/user callbacks
 * must be invoked with depth == 0. The tracker is compiled in for debug
 * builds (!NDEBUG) unless explicitly overridden, and becomes a no-op in
 * release builds. */
#ifndef WEFT_LOCK_ORDER_CHECKS
#if defined(NDEBUG)
#define WEFT_LOCK_ORDER_CHECKS 0
#else
#define WEFT_LOCK_ORDER_CHECKS 1
#endif
#endif
#define WEFT_LOCK_LEVEL_STATE 10
#define WEFT_LOCK_LEVEL_MODULE 30
#define WEFT_LOCK_LEVEL_REGISTRY 40
void weft_runtime_lock_order_enter(int level);
void weft_runtime_lock_order_leave(void);
int weft_runtime_lock_order_depth(void);
int weft_runtime_lock_order_require_none(const char *where);
void weft_runtime_lock_order_after_fork(void);

/* ------------------------------------------------------------------------- */
/* Runtime integration / teardown coordination (src/api/runtime_api.c)       */
/* ------------------------------------------------------------------------- */

/* Per-context lifecycle hooks invoked by context.c around weft_load/unload.
 * setup() initializes the embedded fork/zygote state; teardown() destroys
 * callback/loader/signature/dl_api per-context state and the fork state.
 * Both are idempotent and safe on partially initialized contexts. */
int weft_runtime_ctx_setup(weft_ctx *w);
int weft_runtime_ctx_teardown(weft_ctx *w);
/* True in a fork child that inherited an interrupted initialization/unload
 * cleanup and must fail Weft lifecycle operations safely (context.c). */
int weft_runtime_in_torn_child(void);

/* Nested host->guest call guard + active guest worker accounting. enter()
 * returns WEFT_ERR_BUSY with a diagnostic error on the context when the
 * thread-local nesting depth limit is exceeded; callers must pair a
 * successful enter() with leave(). */
int weft_runtime_call_enter(weft_ctx *w);
void weft_runtime_call_leave(weft_ctx *w);

/* Internal fork/zygote query helpers for integration tests and later tasks. */
const weft_fork_state *weft_runtime_ctx_fork_state(const weft_ctx *w);
int weft_runtime_ctx_is_zygote_safe(const weft_ctx *w);
int weft_runtime_ctx_get_worker_count(const weft_ctx *w,
                                      unsigned int *out_count);

/* Minimal per-module teardown hooks implemented by loader_api.c and
 * callback_api.c; called by weft_runtime_ctx_teardown(). */
void weft_loader_ctx_destroy(weft_ctx *w);
void weft_callback_ctx_destroy(weft_ctx *w);

/* ------------------------------------------------------------------------- */
/* Internal error helpers (src/runtime/error.c)                              */
/* ------------------------------------------------------------------------- */

/* Set/clear/get the current thread's error for ctx. NULL selects the global
 * error used before a context exists (for example weft_load() failures).
 * Messages longer than WEFT_DLAPI_ERROR_MAX-1 are truncated and NUL
 * terminated. get() consumes the error; peek() does not. */
int weft_error_set(const weft_ctx *ctx, const char *fmt, ...);
int weft_error_set_v(const weft_ctx *ctx, const char *fmt, va_list ap);
int weft_error_set_text(const weft_ctx *ctx, const char *text);
void weft_error_clear(const weft_ctx *ctx);
const char *weft_error_get(const weft_ctx *ctx);
const char *weft_error_peek(const weft_ctx *ctx);

/* ------------------------------------------------------------------------- */
/* Internal diagnostic log helpers (src/runtime/log.c)                       */
/* ------------------------------------------------------------------------- */

/* Open a log sink. If path is non-NULL and non-empty, the file is opened for
 * append (created if needed, 0644, close-on-exec); otherwise the logger
 * writes to stderr without owning the descriptor. out is set to NULL on
 * failure. On failure WEFT_ERR_IO is returned and, when errbuf is non-NULL,
 * a readable message is written there. */
int weft_log_open(weft_log **out, const char *path, char *errbuf,
                  size_t errlen);
void weft_log_close(weft_log *log);
int weft_log_write(weft_log *log, const char *fmt, ...);
int weft_log_write_v(weft_log *log, const char *fmt, va_list ap);

/* ------------------------------------------------------------------------- */
/* Host <-> guest errno boundary isolation (src/runtime/errno_boundary.c)    */
/* ------------------------------------------------------------------------- */
int weft_errno_host_enter(void);
void weft_errno_host_leave(int swapped);
int weft_errno_callback_enter(void);
void weft_errno_callback_leave(void);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_RUNTIME_H */
