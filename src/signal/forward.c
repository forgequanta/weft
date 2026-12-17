#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "signal/forward.h"
#include "runtime/weft_runtime.h"

#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

/*
 * Public signal forwarding API (task 6.3b).
 *
 * libweft.so does not link libweft-engine.so directly. weft_engine_handle_signal
 * is a weak reference; if it is unresolved we resolve it from a module linked
 * into the host or dlopen libweft-engine.so next to libweft.so ($ORIGIN) / from
 * the normal search path. This mirrors the loader/callback engine binding and
 * lets hosts link only -lweft.
 */

extern int weft_engine_handle_signal(weft_engine *e, int sig, siginfo_t *info,
                                     ucontext_t *uc)
    __attribute__((weak));

typedef int (*signal_engine_handle_fn)(weft_engine *, int, siginfo_t *,
                                       ucontext_t *);

static pthread_mutex_t g_signal_engine_lock = PTHREAD_MUTEX_INITIALIZER;
static signal_engine_handle_fn g_signal_engine_handle = NULL;
static void *g_signal_engine_dl_handle = NULL;
static int g_signal_engine_resolved = 0;

int weft_signal_forward_resolve(void)
{
    signal_engine_handle_fn fn = __atomic_load_n(&g_signal_engine_handle,
                                                 __ATOMIC_ACQUIRE);
    if (fn != NULL)
        return 1;
    if (__atomic_load_n(&g_signal_engine_resolved, __ATOMIC_ACQUIRE))
        return 0;

    pthread_mutex_lock(&g_signal_engine_lock);
    if (g_signal_engine_resolved) {
        int ok = g_signal_engine_handle != NULL;
        pthread_mutex_unlock(&g_signal_engine_lock);
        return ok;
    }
    fn = weft_engine_handle_signal;
    if (fn == NULL) {
        Dl_info info;
        char path[4096];
        void *h = NULL;

        memset(&info, 0, sizeof(info));
        if (dladdr((const void *)&weft_handle_signal, &info) != 0 &&
            info.dli_fname != NULL) {
            const char *slash = strrchr(info.dli_fname, '/');
            if (slash != NULL) {
                size_t dlen = (size_t)(slash - info.dli_fname);
                int n = snprintf(path, sizeof(path),
                                 "%.*s/libweft-engine.so", (int)dlen,
                                 info.dli_fname);
                if (n > 0 && (size_t)n < sizeof(path))
                    h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
            }
        }
        if (h == NULL)
            h = dlopen("libweft-engine.so", RTLD_NOW | RTLD_LOCAL);
        if (h != NULL) {
            void *sym = dlsym(h, "weft_engine_handle_signal");
            if (sym != NULL) {
                g_signal_engine_dl_handle = h;
                fn = (signal_engine_handle_fn)sym;
            } else {
                dlclose(h);
            }
        }
    }
    if (fn != NULL) {
        __atomic_store_n(&g_signal_engine_handle, fn, __ATOMIC_RELEASE);
        __atomic_store_n(&g_signal_engine_resolved, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_signal_engine_lock);
    return fn != NULL;
}

static void signal_error(const weft_ctx *w, const char *fmt, ...)
{
    va_list ap;
    uintptr_t addr = (uintptr_t)w;
    const weft_ctx *key = w;

    if (key != NULL && (addr < 0x1000u || (addr & (sizeof(void *) - 1u)) != 0))
        key = NULL;
    va_start(ap, fmt);
    /* Error recording takes locks: only used on invalid-argument paths, never
     * on the valid handler fast path. */
    (void)weft_error_set_v(key, fmt, ap);
    va_end(ap);
}

int weft_signal_forward_validate(const weft_ctx *w, int sig,
                                 const siginfo_t *info, const ucontext_t *uc)
{
    if (w == NULL) {
        signal_error(NULL, "weft_handle_signal: context is NULL");
        return WEFT_ERR_INVALID;
    }
    if (sig <= 0 || sig >= NSIG) {
        signal_error(w, "weft_handle_signal: invalid signal number %d", sig);
        return WEFT_ERR_INVALID;
    }
    if (!weft_ctx_is_live(w)) {
        signal_error(w,
                     "weft_handle_signal: context %p is unloaded or invalid",
                     (const void *)w);
        return WEFT_ERR_INVALID;
    }
    if (info == NULL) {
        signal_error(w, "weft_handle_signal: NULL siginfo for signal %d", sig);
        return WEFT_ERR_INVALID;
    }
    if (uc == NULL) {
        signal_error(w, "weft_handle_signal: NULL ucontext for signal %d",
                     sig);
        return WEFT_ERR_INVALID;
    }
    return WEFT_OK;
}

int weft_handle_signal(weft_ctx *w, int sig, siginfo_t *info, ucontext_t *uc)
{
    int rc;

    if (weft_signal_forward_validate(w, sig, info, uc) != WEFT_OK)
        return WEFT_SIGNAL_INVALID;
    signal_engine_handle_fn fn =
        __atomic_load_n(&g_signal_engine_handle, __ATOMIC_ACQUIRE);
    if (w->engine == NULL) {
        signal_error(w, "weft_handle_signal: engine is not initialized");
        return WEFT_SIGNAL_INVALID;
    }
    if (fn == NULL) {
        if (!weft_signal_forward_resolve()) {
            signal_error(w,
                         "weft_handle_signal: engine signal API unavailable");
            return WEFT_SIGNAL_INVALID;
        }
        fn = __atomic_load_n(&g_signal_engine_handle, __ATOMIC_ACQUIRE);
    }
    /* Fast path: no dl_api/global locks or allocation in a signal handler. */
    rc = fn(w->engine, sig, info, uc);
    if (rc == WEFT_SIGNAL_HANDLED || rc == WEFT_SIGNAL_UNHANDLED)
        return rc;
    signal_error(w,
                 "weft_handle_signal: engine rejected signal %d (rc=%d)",
                 sig, rc);
    return WEFT_SIGNAL_INVALID;
}

void weft_signal_after_fork(void)
{
    pthread_mutex_init(&g_signal_engine_lock, NULL);
}
