/*
 * Signal fast-path async-safety and load-time pre-resolution stress fixture.
 *
 * This target links weft_core directly and runs from a temporary layout with
 * strong mock libweft-engine.so (signal_mock_harness.h), so weft_load() and
 * weft_handle_signal() are the production implementations.
 *
 * Checks:
 *   1. weft_load() pre-resolves the centralized engine bridge and exposes a
 *      non-NULL handle_signal hook to the lock-free signal fast path;
 *   2. plain builds assert the valid weft_handle_signal() path performs no
 *      dlopen, mutex lock, allocation or libc formatting call;
 *   3. plain builds assert the invalid-argument/error path also performs no
 *      dlopen, mutex lock, allocation or non-async-signal-safe formatting.
 *      Sanitizer builds disable libc interposition counters and therefore only
 *      report path-return validation, never a full lock/alloc PASS.
 */
#define _GNU_SOURCE

#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

#include "weft.h"
#include "api/engine_bridge.h"
#include "signal/forward.h"
#include "signal_mock_harness.h"

/* ASan/TSan runtime libraries install their own malloc/format interceptors.
 * Defining strong replacements here makes the sanitizer runtime call
 * back into this fixture (ASan CHECK tsd_key_inited / TSan SIGSEGV), so the
 * interposition counters are compiled only for plain builds; sanitizer builds
 * still execute the full mock-engine signal valid/error paths and rely on the
 * plain run (recorded in docs/testing.md) for no-lock/alloc/dlopen/format
 * call-count assertions. */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define WEFT_STRESS_SIGNAL_NO_INTERPOSE 1
#else
#define WEFT_STRESS_SIGNAL_NO_INTERPOSE 0
#endif

#if !WEFT_STRESS_SIGNAL_NO_INTERPOSE
extern void *__libc_malloc(size_t size);
extern void *__libc_calloc(size_t count, size_t size);
extern void *__libc_realloc(void *ptr, size_t size);
#endif

static volatile int g_track_calls;
static volatile int g_malloc_calls;
static volatile int g_lock_calls;
static volatile int g_dlopen_calls;
static volatile int g_vsnprintf_calls;
static volatile int g_snprintf_calls;
static volatile int g_sprintf_calls;
#if !WEFT_STRESS_SIGNAL_NO_INTERPOSE
static int (*g_real_mutex_lock)(pthread_mutex_t *);
static void *(*g_real_dlopen)(const char *, int);
static int (*g_real_vsnprintf)(char *, size_t, const char *, va_list);
static int (*g_real_vsprintf)(char *, const char *, va_list);

void *malloc(size_t size)
{
    if (g_track_calls)
        __atomic_add_fetch(&g_malloc_calls, 1, __ATOMIC_RELAXED);
    return __libc_malloc(size);
}

void *calloc(size_t count, size_t size)
{
    if (g_track_calls)
        __atomic_add_fetch(&g_malloc_calls, 1, __ATOMIC_RELAXED);
    return __libc_calloc(count, size);
}

void *realloc(void *ptr, size_t size)
{
    if (g_track_calls)
        __atomic_add_fetch(&g_malloc_calls, 1, __ATOMIC_RELAXED);
    return __libc_realloc(ptr, size);
}

int pthread_mutex_lock(pthread_mutex_t *mutex)
{
    if (g_track_calls)
        __atomic_add_fetch(&g_lock_calls, 1, __ATOMIC_RELAXED);
    if (g_real_mutex_lock == NULL)
        g_real_mutex_lock =
            (int (*)(pthread_mutex_t *))dlsym(RTLD_NEXT, "pthread_mutex_lock");
    if (g_real_mutex_lock == NULL)
        return 0;
    return g_real_mutex_lock(mutex);
}

void *dlopen(const char *filename, int flags)
{
    if (g_track_calls)
        __atomic_add_fetch(&g_dlopen_calls, 1, __ATOMIC_RELAXED);
    if (g_real_dlopen == NULL)
        g_real_dlopen =
            (void *(*)(const char *, int))dlsym(RTLD_NEXT, "dlopen");
    if (g_real_dlopen == NULL)
        return NULL;
    return g_real_dlopen(filename, flags);
}

int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
    if (g_track_calls)
        __atomic_add_fetch(&g_vsnprintf_calls, 1, __ATOMIC_RELAXED);
    if (g_real_vsnprintf == NULL)
        g_real_vsnprintf =
            (int (*)(char *, size_t, const char *, va_list))dlsym(
                RTLD_NEXT, "vsnprintf");
    if (g_real_vsnprintf == NULL)
        return 0;
    return g_real_vsnprintf(buf, size, fmt, ap);
}

int snprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list ap;
    int rc;

    if (g_track_calls)
        __atomic_add_fetch(&g_snprintf_calls, 1, __ATOMIC_RELAXED);
    if (g_real_vsnprintf == NULL)
        g_real_vsnprintf =
            (int (*)(char *, size_t, const char *, va_list))dlsym(
                RTLD_NEXT, "vsnprintf");
    if (g_real_vsnprintf == NULL)
        return 0;
    va_start(ap, fmt);
    rc = g_real_vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return rc;
}

int vsprintf(char *buf, const char *fmt, va_list ap)
{
    if (g_track_calls)
        __atomic_add_fetch(&g_sprintf_calls, 1, __ATOMIC_RELAXED);
    if (g_real_vsprintf == NULL)
        g_real_vsprintf =
            (int (*)(char *, const char *, va_list))dlsym(
                RTLD_NEXT, "vsprintf");
    if (g_real_vsprintf == NULL)
        return 0;
    return g_real_vsprintf(buf, fmt, ap);
}

int sprintf(char *buf, const char *fmt, ...)
{
    va_list ap;
    int rc;

    if (g_track_calls)
        __atomic_add_fetch(&g_sprintf_calls, 1, __ATOMIC_RELAXED);
    if (g_real_vsprintf == NULL)
        g_real_vsprintf =
            (int (*)(char *, const char *, va_list))dlsym(
                RTLD_NEXT, "vsprintf");
    if (g_real_vsprintf == NULL)
        return 0;
    va_start(ap, fmt);
    rc = g_real_vsprintf(buf, fmt, ap);
    va_end(ap);
    return rc;
}
#endif /* !WEFT_STRESS_SIGNAL_NO_INTERPOSE */

static int warm_vsnprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list ap;
    int rc;

    va_start(ap, fmt);
    rc = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return rc;
}

static void reset_probe_counts(void)
{
    __atomic_store_n(&g_malloc_calls, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_lock_calls, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_dlopen_calls, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_vsnprintf_calls, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_snprintf_calls, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_sprintf_calls, 0, __ATOMIC_RELAXED);
}

int main(void)
{
    weft_engine_fns fns;
    weft_ctx *w;
    siginfo_t si;
    ucontext_t uc;
    pthread_mutex_t warm_mutex = PTHREAD_MUTEX_INITIALIZER;
    char warm_buf[8];
    int failures = 0;
    int rc, malloc_calls, lock_calls, dlopen_calls, vsnprintf_calls;
    int snprintf_calls, sprintf_calls;
    int exit_code = 0;
    int bootstrap;

    bootstrap = signal_mock_harness_reexec("weft-signal-fastpath",
                                           &exit_code);
    if (bootstrap > 0)
        return exit_code;
    if (bootstrap < 0) {
        fprintf(stderr, "[FAIL] signal.fastpath_pre_resolved: cannot prepare "
                        "mock engine layout\n");
        return 2;
    }

    /* Resolve interposer trampolines before enabling call counting. */
    (void)pthread_mutex_lock(&warm_mutex);
    (void)pthread_mutex_unlock(&warm_mutex);
    (void)dlopen(NULL, RTLD_NOW);
    (void)warm_vsnprintf(warm_buf, sizeof(warm_buf), "%d", 1);
    (void)snprintf(warm_buf, sizeof(warm_buf), "%d", 1);
    (void)sprintf(warm_buf, "%d", 1);

    mock_sig_reset_counters();
    memset(&fns, 0, sizeof(fns));
    if (weft_engine_bridge_try_get(&fns)) {
        fprintf(stderr,
                "[FAIL] signal.fastpath_pre_resolved: bridge unexpectedly "
                "resolved before weft_load\n");
        return 1;
    }

    w = weft_load(NULL);
    if (w == NULL) {
        const char *err = weft_dlerror(NULL);
        fprintf(stderr, "[FAIL] signal.fastpath_pre_resolved: weft_load "
                        "failed: %s\n", err ? err : "(no dlerror)");
        return 1;
    }
    memset(&fns, 0, sizeof(fns));
    if (!weft_engine_bridge_try_get(&fns) || fns.handle_signal == NULL) {
        fprintf(stderr,
                "[FAIL] signal.fastpath_pre_resolved: weft_load did not "
                "pre-resolve the signal engine hook\n");
        failures++;
    } else {
        printf("[PASS] signal.fastpath_pre_resolved: bridge hook cached at "
               "weft_load time\n");
    }

    memset(&si, 0, sizeof(si));
    memset(&uc, 0, sizeof(uc));
    si.si_signo = SIGUSR1;

    reset_probe_counts();
    __atomic_store_n(&g_track_calls, 1, __ATOMIC_RELEASE);
    rc = weft_handle_signal(w, SIGUSR1, &si, &uc);
    __atomic_store_n(&g_track_calls, 0, __ATOMIC_RELEASE);
    malloc_calls = __atomic_load_n(&g_malloc_calls, __ATOMIC_RELAXED);
    lock_calls = __atomic_load_n(&g_lock_calls, __ATOMIC_RELAXED);
    dlopen_calls = __atomic_load_n(&g_dlopen_calls, __ATOMIC_RELAXED);
    vsnprintf_calls = __atomic_load_n(&g_vsnprintf_calls, __ATOMIC_RELAXED);
    snprintf_calls = __atomic_load_n(&g_snprintf_calls, __ATOMIC_RELAXED);
    sprintf_calls = __atomic_load_n(&g_sprintf_calls, __ATOMIC_RELAXED);
#if WEFT_STRESS_SIGNAL_NO_INTERPOSE
    (void)malloc_calls;
    (void)lock_calls;
    (void)dlopen_calls;
    (void)vsnprintf_calls;
    (void)snprintf_calls;
    (void)sprintf_calls;
    if (rc == WEFT_SIGNAL_HANDLED) {
        printf("[INFO] signal.fastpath_valid_path_only: valid handler path "
               "returned HANDLED under sanitizer build; lock/alloc/dlopen/"
               "format interposition counters are disabled (plain build runs "
               "the full assertion)\n");
    } else {
        fprintf(stderr,
                "[FAIL] signal.fastpath_valid_path_only: rc=%d expected %d\n",
                rc, WEFT_SIGNAL_HANDLED);
        failures++;
    }
#else
    if (rc == WEFT_SIGNAL_HANDLED && malloc_calls == 0 && lock_calls == 0 &&
        dlopen_calls == 0 && vsnprintf_calls == 0 && snprintf_calls == 0 &&
        sprintf_calls == 0) {
        printf("[PASS] signal.fastpath_valid: lock-free/alloc-free/dlopen-free "
               "valid handler path\n");
    } else {
        fprintf(stderr,
                "[FAIL] signal.fastpath_valid: rc=%d malloc=%d lock=%d "
                "dlopen=%d vsnprintf=%d snprintf=%d sprintf=%d\n",
                rc, malloc_calls, lock_calls, dlopen_calls, vsnprintf_calls,
                snprintf_calls, sprintf_calls);
        failures++;
    }
#endif

    reset_probe_counts();
    __atomic_store_n(&g_track_calls, 1, __ATOMIC_RELEASE);
    rc = weft_handle_signal(NULL, SIGUSR1, &si, &uc);
    __atomic_store_n(&g_track_calls, 0, __ATOMIC_RELEASE);
    malloc_calls = __atomic_load_n(&g_malloc_calls, __ATOMIC_RELAXED);
    lock_calls = __atomic_load_n(&g_lock_calls, __ATOMIC_RELAXED);
    dlopen_calls = __atomic_load_n(&g_dlopen_calls, __ATOMIC_RELAXED);
    vsnprintf_calls = __atomic_load_n(&g_vsnprintf_calls, __ATOMIC_RELAXED);
    snprintf_calls = __atomic_load_n(&g_snprintf_calls, __ATOMIC_RELAXED);
    sprintf_calls = __atomic_load_n(&g_sprintf_calls, __ATOMIC_RELAXED);
#if WEFT_STRESS_SIGNAL_NO_INTERPOSE
    (void)malloc_calls;
    (void)lock_calls;
    (void)dlopen_calls;
    (void)vsnprintf_calls;
    (void)snprintf_calls;
    (void)sprintf_calls;
    if (rc == WEFT_SIGNAL_INVALID) {
        printf("[INFO] signal.fastpath_error_path_only: error path returned "
               "INVALID under sanitizer build; lock/alloc/dlopen/format "
               "interposition counters are disabled (plain build runs the "
               "full assertion)\n");
    } else {
        fprintf(stderr,
                "[FAIL] signal.fastpath_error_path_only: rc=%d expected %d\n",
                rc, WEFT_SIGNAL_INVALID);
        failures++;
    }
#else
    if (rc == WEFT_SIGNAL_INVALID && malloc_calls == 0 && lock_calls == 0 &&
        dlopen_calls == 0 && vsnprintf_calls == 0 && snprintf_calls == 0 &&
        sprintf_calls == 0) {
        printf("[PASS] signal.fastpath_error: error path is "
               "async-signal-safe\n");
    } else {
        fprintf(stderr,
                "[FAIL] signal.fastpath_error: rc=%d malloc=%d lock=%d "
                "dlopen=%d vsnprintf=%d snprintf=%d sprintf=%d (error path not "
                "async-signal-safe)\n",
                rc, malloc_calls, lock_calls, dlopen_calls, vsnprintf_calls,
                snprintf_calls, sprintf_calls);
        failures++;
    }
#endif

    if (weft_unload(w) != WEFT_OK) {
        fprintf(stderr, "[FAIL] signal.fastpath_pre_resolved: unload failed\n");
        failures++;
    }
    if (mock_sig_cleanup_calls() != 1 || mock_sig_violation() != 0) {
        fprintf(stderr,
                "[FAIL] signal.fastpath_pre_resolved: cleanup=%d violation=%d\n",
                mock_sig_cleanup_calls(), mock_sig_violation());
        failures++;
    }

    return failures == 0 ? 0 : 1;
}
