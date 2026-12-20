#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "runtime/weft_runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "api/engine_bridge.h"
#include "api/signature_api.h"
#include "loader/dl_api.h"
#include "runtime/fork.h"
#include "runtime/thread.h"

/* Internal engine preflight request shared with libweft-engine.so (not a
 * public API/export). */
#define WEFT_RUNTIME_ENGINE_DI_PREFLIGHT_UNLOAD 0x57454601
#define WEFT_RUNTIME_PREFLIGHT_TIMEOUT_MS 2000

/*
 * Runtime end-to-end integration / teardown coordination (task 6.6).
 *
 * This module owns no public weft_* entry points; it wires the per-context
 * modules (loader, callback registry, signature stubs, dl_api, fork/zygote
 * state and the thread-local nesting guard) into the weft_ctx lifecycle.
 */

int weft_runtime_ctx_setup(weft_ctx *w)
{
    int rc;

    if (!w)
        return WEFT_ERR_INVALID;
    if (w->fork_state_initialized)
        return WEFT_OK;
    rc = weft_fork_state_init(&w->fork_state);
    if (rc != WEFT_OK) {
        weft_error_set(w, "weft_load: failed to initialize fork state (%d)",
                       rc);
        weft_error_set(NULL, "weft_load: failed to initialize fork state (%d)",
                       rc);
        return rc;
    }
    w->fork_state_initialized = 1;
    {
        /* Registration order: fork proxy (in weft_fork_state_init), then
         * context atfork (prepare lock order load->state before fork_proxy's
         * fork lock), then late user callback dispatcher (user callbacks last
         * in child, after every internal lock/state reset). */
        extern void weft_context_register_atfork(void);
        extern void weft_fork_register_late_atfork(void);
        weft_context_register_atfork();
        weft_fork_register_late_atfork();
    }
    return WEFT_OK;
}

int weft_runtime_ctx_teardown(weft_ctx *w)
{
    if (!w)
        return WEFT_ERR_INVALID;
    /* Preflight engine quiesce BEFORE any destructive mutation (stub
     * invalidation/loader handle removal). If guest workers, in-flight
     * destroys or other-thread pending TLS destructors remain, abort with
     * BUSY so the caller can roll back CLOSING and retry later. */
    if (w->engine) {
        weft_engine_fns fns;
        if (weft_engine_bridge_try_get(&fns) && fns.dlinfo) {
            int timeout_ms = WEFT_RUNTIME_PREFLIGHT_TIMEOUT_MS;
            int pf_rc;
            weft_runtime_lock_order_require_none("engine unload preflight");
            pf_rc = fns.dlinfo(w->engine, (void *)1,
                               WEFT_RUNTIME_ENGINE_DI_PREFLIGHT_UNLOAD,
                               &timeout_ms);
            if (pf_rc != WEFT_OK) {
                const char *detail = fns.dlerror ? fns.dlerror(w->engine)
                                                 : NULL;
                if (pf_rc == WEFT_ERR_BUSY)
                    weft_error_set(w,
                                   "weft_unload: active guest calls/threads/TLS "
                                   "cleanup still active; retry unload after "
                                   "they finish");
                else
                    weft_error_set(w, "weft_unload: engine preflight failed: %s",
                                   detail ? detail : "unknown error");
                return pf_rc;
            }
        }
    }
    /* Blocking new calls and closing are established by context.c before this
     * runs; make old call stubs safe-fail before guest fini/dlclose executes. */
    weft_api_signature_invalidate_stubs(w);
    /* Close guest libraries first so their fini handlers still observe an
     * installed callback resolver/dispatcher and valid per-context state. */
    weft_loader_ctx_destroy(w);
    if (weft_runtime_in_torn_child())
        return WEFT_OK;
    weft_callback_ctx_destroy(w);
    if (weft_runtime_in_torn_child())
        return WEFT_OK;
    weft_api_signature_ctx_destroy(w);
    if (weft_runtime_in_torn_child())
        return WEFT_OK;
    if (w->fork_state_initialized) {
        weft_fork_state_destroy(&w->fork_state);
        w->fork_state_initialized = 0;
    }
    if (weft_runtime_in_torn_child())
        return WEFT_OK;
    weft_dlapi_error_destroy(w);
    return WEFT_OK;
}

static int weft_runtime_call_enter_impl(weft_ctx *w, int allow_closing)
{
    int pin_rc = WEFT_OK;
    int rc_nest;

    if (w != NULL) {
        pin_rc = allow_closing ? weft_runtime_ctx_pin_callback(w)
                               : weft_runtime_ctx_pin(w);
        if (pin_rc != WEFT_OK) {
            if (pin_rc == WEFT_ERR_BUSY)
                weft_error_set(w, "weft: context is closing or busy");
            else
                weft_error_set(w, "weft: context %p is unloaded or invalid",
                               (const void *)w);
            return pin_rc;
        }
    }
    rc_nest = weft_thread_nesting_enter();
    if (rc_nest != WEFT_OK) {
        if (w) {
            weft_error_set(w, "weft: %s", weft_thread_nesting_error());
            weft_runtime_ctx_unpin(w);
        }
        return rc_nest;
    }
    if (w && w->fork_state_initialized) {
        int frc = weft_fork_state_note_worker_enter(&w->fork_state);
        if (frc != WEFT_OK) {
            (void)weft_thread_nesting_leave();
            weft_error_set(w, "weft: fork worker accounting failed (%d)",
                           frc);
            weft_runtime_ctx_unpin(w);
            return frc;
        }
    }
    return WEFT_OK;
}

int weft_runtime_call_enter(weft_ctx *w)
{
    return weft_runtime_call_enter_impl(w, 0);
}

int weft_runtime_call_enter_callback(weft_ctx *w)
{
    return weft_runtime_call_enter_impl(w, 1);
}

void weft_runtime_call_leave(weft_ctx *w)
{
    if (w && w->fork_state_initialized) {
        /* After a fork child resets worker_count to zero, an in-flight call
         * leaving may underflow; ignore that expected reset condition. */
        (void)weft_fork_state_note_worker_leave(&w->fork_state);
    }
    (void)weft_thread_nesting_leave();
    if (w != NULL)
        weft_runtime_ctx_unpin(w);
}

/* ------------------------------------------------------------------------- */
/* Debug lock-order tracker                                                  */
/* ------------------------------------------------------------------------- */

#define WEFT_LOCK_STACK_MAX 32
static _Thread_local int g_lock_levels[WEFT_LOCK_STACK_MAX];
static _Thread_local int g_lock_depth_count = 0;

void weft_runtime_lock_order_enter(int level)
{
    if (g_lock_depth_count > 0 &&
        level < g_lock_levels[g_lock_depth_count - 1]) {
        fprintf(stderr,
                "weft: lock order violation: acquire level %d while holding "
                "level %d\n",
                level, g_lock_levels[g_lock_depth_count - 1]);
        abort();
    }
    if (g_lock_depth_count < WEFT_LOCK_STACK_MAX)
        g_lock_levels[g_lock_depth_count++] = level;
}

void weft_runtime_lock_order_leave(void)
{
    if (g_lock_depth_count > 0)
        g_lock_depth_count--;
}

int weft_runtime_lock_order_depth(void)
{
    return g_lock_depth_count;
}

void weft_runtime_lock_order_after_fork(void)
{
    memset(g_lock_levels, 0, sizeof(g_lock_levels));
    g_lock_depth_count = 0;
}

extern void weft_loader_after_fork(void);
extern void weft_callback_after_fork(void);
extern void weft_signature_after_fork(void);
extern void weft_dlapi_after_fork(void);
extern void weft_engine_bridge_after_fork(void);
extern void weft_signal_after_fork(void);
extern void weft_log_after_fork(void);
extern void weft_registry_after_fork(void);
extern void weft_fork_after_fork_child(void);

/* Unified post-fork lock reset: called by the context child atfork callback
 * before any user fork child callback runs. */
void weft_runtime_reset_locks_after_fork(void)
{
    weft_runtime_lock_order_after_fork();
    weft_loader_after_fork();
    weft_callback_after_fork();
    weft_signature_after_fork();
    weft_dlapi_after_fork();
    weft_engine_bridge_after_fork();
    weft_signal_after_fork();
    weft_log_after_fork();
    weft_registry_after_fork();
    weft_fork_after_fork_child();
}

int weft_runtime_lock_order_require_none(const char *where)
{
    if (g_lock_depth_count == 0)
        return 1;
    fprintf(stderr,
            "weft: lock order violation: %s called with %d internal lock(s) "
            "held (top level %d)\n",
            where ? where : "(unknown)",
            g_lock_depth_count,
            g_lock_levels[g_lock_depth_count - 1]);
    abort();
    return 0;
}

const weft_fork_state *weft_runtime_ctx_fork_state(const weft_ctx *w)
{
    if (!w || !weft_ctx_is_live(w) || !w->fork_state_initialized)
        return NULL;
    return &w->fork_state;
}

int weft_runtime_ctx_is_zygote_safe(const weft_ctx *w)
{
    if (!w || !weft_ctx_is_live(w) || !w->fork_state_initialized)
        return 0;
    return weft_fork_state_is_zygote_safe(&w->fork_state);
}

int weft_runtime_ctx_get_worker_count(const weft_ctx *w,
                                      unsigned int *out_count)
{
    if (!out_count)
        return WEFT_ERR_INVALID;
    if (!w || !weft_ctx_is_live(w) || !w->fork_state_initialized)
        return WEFT_ERR_INVALID;
    return weft_fork_state_get_worker_count(&w->fork_state, out_count);
}
