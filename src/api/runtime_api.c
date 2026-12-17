#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "runtime/weft_runtime.h"

#include "api/signature_api.h"
#include "loader/dl_api.h"
#include "runtime/fork.h"
#include "runtime/thread.h"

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
    return WEFT_OK;
}

void weft_runtime_ctx_teardown(weft_ctx *w)
{
    if (!w)
        return;
    /* Close guest libraries first so their fini handlers still observe an
     * installed callback resolver/dispatcher and valid per-context state. */
    weft_loader_ctx_destroy(w);
    weft_callback_ctx_destroy(w);
    weft_api_signature_ctx_destroy(w);
    if (w->fork_state_initialized) {
        weft_fork_state_destroy(&w->fork_state);
        w->fork_state_initialized = 0;
    }
    weft_dlapi_error_destroy(w);
}

int weft_runtime_call_enter(weft_ctx *w)
{
    int rc = weft_thread_nesting_enter();

    if (rc != WEFT_OK) {
        if (w)
            weft_error_set(w, "weft: %s", weft_thread_nesting_error());
        return rc;
    }
    if (w && w->fork_state_initialized) {
        int frc = weft_fork_state_note_worker_enter(&w->fork_state);
        if (frc != WEFT_OK) {
            (void)weft_thread_nesting_leave();
            weft_error_set(w, "weft: fork worker accounting failed (%d)",
                           frc);
            return frc;
        }
    }
    return WEFT_OK;
}

void weft_runtime_call_leave(weft_ctx *w)
{
    if (w && w->fork_state_initialized) {
        /* After a fork child resets worker_count to zero, an in-flight call
         * leaving may underflow; ignore that expected reset condition. */
        (void)weft_fork_state_note_worker_leave(&w->fork_state);
    }
    (void)weft_thread_nesting_leave();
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
