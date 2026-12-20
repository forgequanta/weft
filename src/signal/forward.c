#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "signal/forward.h"
#include "api/engine_bridge.h"
#include "runtime/weft_runtime.h"

#include <signal.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Public signal forwarding API (task 6.3b / 6.4 / D2 centralized bridge).
 *
 * Signal forwarding reuses the full engine function table resolved by
 * src/api/engine_bridge.c. weft_load() pre-resolves and caches the forwarding
 * state; the handler fast path only reads the lock-free cached state and never
 * resolves, locks, allocates or dlopens.
 */

#define WEFT_SIGNAL_FORWARD_UNRESOLVED 0
#define WEFT_SIGNAL_FORWARD_READY 1
#define WEFT_SIGNAL_FORWARD_UNAVAILABLE 2

static volatile int g_signal_forward_state = WEFT_SIGNAL_FORWARD_UNRESOLVED;

int weft_signal_forward_resolve(void)
{
    weft_engine_fns fns;
    int ready;

    /*
     * A resolved engine bridge always wins over a previously cached failure:
     * context/load retry resolves the bridge at load time and then calls here
     * to refresh the signal cache for the new generation.
     */
    if (weft_engine_bridge_try_get(&fns)) {
        ready = fns.handle_signal != NULL;
        __atomic_store_n(&g_signal_forward_state,
                         ready ? WEFT_SIGNAL_FORWARD_READY
                               : WEFT_SIGNAL_FORWARD_UNAVAILABLE,
                         __ATOMIC_RELEASE);
        return ready;
    }

    /*
     * Failure state is cached so repeated signal/error lookups never retry
     * dlopen. A later weft_load() re-runs bridge resolution in context.c and
     * calls this function again after the bridge becomes resolved.
     */
    if (__atomic_load_n(&g_signal_forward_state, __ATOMIC_ACQUIRE) !=
        WEFT_SIGNAL_FORWARD_UNRESOLVED)
        return 0;

    if (weft_engine_bridge_resolve(&fns, NULL, 0) != WEFT_OK ||
        fns.handle_signal == NULL) {
        __atomic_store_n(&g_signal_forward_state,
                         WEFT_SIGNAL_FORWARD_UNAVAILABLE, __ATOMIC_RELEASE);
        return 0;
    }
    __atomic_store_n(&g_signal_forward_state, WEFT_SIGNAL_FORWARD_READY,
                     __ATOMIC_RELEASE);
    return 1;
}

/* Pure TLS fixed-string error path: no locks, heap allocation or libc
 * formatting. The key normalization matches the historical validator
 * behavior so forged pointers never become valid context keys. */
static void signal_error(const weft_ctx *w, const char *text)
{
    uintptr_t addr = (uintptr_t)w;
    const weft_ctx *key = w;

    if (key != NULL &&
        (addr < 0x1000u || (addr & (sizeof(void *) - 1u)) != 0))
        key = NULL;
    (void)weft_error_set_text(key, text);
}

int weft_signal_forward_validate(const weft_ctx *w, int sig,
                                 const siginfo_t *info, const ucontext_t *uc)
{
    if (w == NULL) {
        signal_error(NULL, "weft_handle_signal: context is NULL");
        return WEFT_ERR_INVALID;
    }
    if (sig <= 0 || sig >= NSIG) {
        signal_error(w, "weft_handle_signal: invalid signal number");
        return WEFT_ERR_INVALID;
    }
    if (!weft_ctx_is_live(w)) {
        signal_error(w,
                     "weft_handle_signal: context is unloaded or invalid");
        return WEFT_ERR_INVALID;
    }
    if (info == NULL) {
        signal_error(w, "weft_handle_signal: NULL siginfo");
        return WEFT_ERR_INVALID;
    }
    if (uc == NULL) {
        signal_error(w, "weft_handle_signal: NULL ucontext");
        return WEFT_ERR_INVALID;
    }
    return WEFT_OK;
}

int weft_handle_signal(weft_ctx *w, int sig, siginfo_t *info, ucontext_t *uc)
{
    weft_engine_fns fns;
    weft_engine *engine;
    int rc;
    int pin_rc;

    if (weft_signal_forward_validate(w, sig, info, uc) != WEFT_OK)
        return WEFT_SIGNAL_INVALID;
    /* Lock-free CAS pin keeps the engine alive across a concurrent unload.
     * No mutex/allocation/dlopen is taken on this fast path. Pin first, then
     * read w->engine only while teardown cannot reset the context. */
    pin_rc = weft_runtime_ctx_pin(w);
    if (pin_rc != WEFT_OK) {
        if (pin_rc == WEFT_ERR_BUSY)
            signal_error(w, "weft_handle_signal: context is closing/busy");
        else
            signal_error(w,
                         "weft_handle_signal: context is unloaded or invalid");
        return WEFT_SIGNAL_INVALID;
    }
    engine = w->engine;
    if (engine == NULL) {
        weft_runtime_ctx_unpin(w);
        signal_error(w, "weft_handle_signal: engine is not initialized");
        return WEFT_SIGNAL_INVALID;
    }
    if (__atomic_load_n(&g_signal_forward_state, __ATOMIC_ACQUIRE) !=
            WEFT_SIGNAL_FORWARD_READY ||
        !weft_engine_bridge_try_get(&fns) || fns.handle_signal == NULL) {
        weft_runtime_ctx_unpin(w);
        signal_error(w, "weft_handle_signal: engine signal API unavailable");
        return WEFT_SIGNAL_INVALID;
    }
    /* Fast path: no resolve/dlopen, dl_api/global locks or allocation. */
    rc = fns.handle_signal(engine, sig, info, uc);
    weft_runtime_ctx_unpin(w);
    if (rc == WEFT_SIGNAL_HANDLED || rc == WEFT_SIGNAL_UNHANDLED)
        return rc;
    signal_error(w, "weft_handle_signal: engine rejected signal");
    return WEFT_SIGNAL_INVALID;
}

void weft_signal_after_fork(void)
{
    /* Only atomic cached state remains; the bridge mapping/table is inherited
     * by the child and needs no lock reset. */
}
