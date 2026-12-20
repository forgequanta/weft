/*
 * Task 6.3/6.4 stress fixture: signal delivered while the interrupted thread
 * holds the dl_api registry lock must not self-deadlock or use non-async-safe
 * formatting in weft_handle_signal().
 *
 * Deterministic construction: a pthread_mutex_lock interposer acquires the
 * real lock (g_registry_lock inside weft_dlapi_register_handle()) and then
 * raises SIGUSR1 on the same thread while the lock is held. The signal
 * handler calls weft_handle_signal() on a live context with an invalid
 * argument (NULL siginfo), exercising the non-NULL context error path. If
 * that path acquires the same non-recursive registry lock, the child
 * deadlocks; if it calls libc formatting, the format interposer records it.
 * The parent enforces a timeout and reports the failure.
 */
#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include "weft.h"
#include "loader/dl_api.h"
#include "signal/forward.h"
#include "signal_mock_harness.h"

static volatile int g_hold_next_lock;
static volatile int g_in_signal_handler;
static volatile int g_handler_calls;
static volatile int g_handler_done;
static volatile int g_handler_rc = 999;
static volatile int g_handler_unexpected_rc;
static volatile int g_format_calls_in_handler;
static weft_ctx *g_probe_ctx;
static int (*g_real_mutex_lock)(pthread_mutex_t *);
static int (*g_real_mutex_unlock)(pthread_mutex_t *);
static int (*g_real_vsnprintf)(char *, size_t, const char *, va_list);
static int (*g_real_vsprintf)(char *, const char *, va_list);

static void ensure_format_reals(void)
{
    if (g_real_vsnprintf == NULL)
        g_real_vsnprintf =
            (int (*)(char *, size_t, const char *, va_list))dlsym(
                RTLD_NEXT, "vsnprintf");
    if (g_real_vsprintf == NULL)
        g_real_vsprintf =
            (int (*)(char *, const char *, va_list))dlsym(
                RTLD_NEXT, "vsprintf");
}

int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
    if (g_in_signal_handler)
        __atomic_add_fetch(&g_format_calls_in_handler, 1, __ATOMIC_RELAXED);
    ensure_format_reals();
    return g_real_vsnprintf ? g_real_vsnprintf(buf, size, fmt, ap) : 0;
}

int snprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list ap;
    int rc;

    if (g_in_signal_handler)
        __atomic_add_fetch(&g_format_calls_in_handler, 1, __ATOMIC_RELAXED);
    ensure_format_reals();
    va_start(ap, fmt);
    rc = g_real_vsnprintf ? g_real_vsnprintf(buf, size, fmt, ap) : 0;
    va_end(ap);
    return rc;
}

int vsprintf(char *buf, const char *fmt, va_list ap)
{
    if (g_in_signal_handler)
        __atomic_add_fetch(&g_format_calls_in_handler, 1, __ATOMIC_RELAXED);
    ensure_format_reals();
    return g_real_vsprintf ? g_real_vsprintf(buf, fmt, ap) : 0;
}

int sprintf(char *buf, const char *fmt, ...)
{
    va_list ap;
    int rc;

    if (g_in_signal_handler)
        __atomic_add_fetch(&g_format_calls_in_handler, 1, __ATOMIC_RELAXED);
    ensure_format_reals();
    va_start(ap, fmt);
    rc = g_real_vsprintf ? g_real_vsprintf(buf, fmt, ap) : 0;
    va_end(ap);
    return rc;
}

static void sigusr1_probe_handler(int sig, siginfo_t *info, void *uctx)
{
    ucontext_t uc;
    int rc;

    (void)sig;
    (void)info;
    (void)uctx;
    g_in_signal_handler = 1;
    memset(&uc, 0, sizeof(uc));
    rc = weft_handle_signal(g_probe_ctx, SIGSEGV, NULL, &uc);
    if (rc != WEFT_SIGNAL_INVALID)
        __atomic_add_fetch(&g_handler_unexpected_rc, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&g_handler_rc, rc, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_handler_calls, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&g_handler_done, 1, __ATOMIC_RELEASE);
    g_in_signal_handler = 0;
}

int pthread_mutex_lock(pthread_mutex_t *mutex)
{
    int rc;

    if (g_real_mutex_lock == NULL)
        g_real_mutex_lock =
            (int (*)(pthread_mutex_t *))dlsym(RTLD_NEXT, "pthread_mutex_lock");
    if (g_real_mutex_lock == NULL)
        return 0;
    rc = g_real_mutex_lock(mutex);
    if (rc == 0 && !g_in_signal_handler &&
        __atomic_exchange_n(&g_hold_next_lock, 0, __ATOMIC_ACQ_REL)) {
        /* Signal interrupts this thread synchronously while the real mutex is
         * still held by it. */
        raise(SIGUSR1);
    }
    return rc;
}

int pthread_mutex_unlock(pthread_mutex_t *mutex)
{
    if (g_real_mutex_unlock == NULL)
        g_real_mutex_unlock =
            (int (*)(pthread_mutex_t *))dlsym(RTLD_NEXT, "pthread_mutex_unlock");
    if (g_real_mutex_unlock == NULL)
        return 0;
    return g_real_mutex_unlock(mutex);
}

static int warm_vsnprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list ap;
    int rc;

    va_start(ap, fmt);
    rc = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return rc;
}

static int child_run(void)
{
    struct sigaction sa;
    pthread_mutex_t warm = PTHREAD_MUTEX_INITIALIZER;
    weft_ctx *w;
    int dummy;
    int rc;
    char warm_buf[16];

    /* Resolve real pthread/format symbols before enabling interposers. */
    pthread_mutex_lock(&warm);
    pthread_mutex_unlock(&warm);
    (void)warm_vsnprintf(warm_buf, sizeof(warm_buf), "%d", 1);
    (void)snprintf(warm_buf, sizeof(warm_buf), "%d", 1);
    (void)sprintf(warm_buf, "%d", 1);

    mock_sig_reset_counters();
    w = weft_load(NULL);
    if (w == NULL) {
        fprintf(stderr, "signal.lock_deadlock: weft_load failed: %s\n",
                weft_dlerror(NULL) ? weft_dlerror(NULL) : "(no dlerror)");
        return 1;
    }
    g_probe_ctx = w;

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = sigusr1_probe_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, NULL) != 0) {
        fprintf(stderr, "signal.lock_deadlock: sigaction failed: %s\n",
                strerror(errno));
        (void)weft_unload(w);
        return 1;
    }

    g_handler_calls = 0;
    g_handler_done = 0;
    g_handler_rc = 999;
    g_handler_unexpected_rc = 0;
    g_format_calls_in_handler = 0;
    g_in_signal_handler = 0;
    __atomic_store_n(&g_hold_next_lock, 1, __ATOMIC_RELEASE);
    rc = weft_dlapi_register_handle(NULL, (void *)&dummy);
    if (rc != WEFT_OK) {
        fprintf(stderr,
                "signal.lock_deadlock: register_handle returned %d\n", rc);
        (void)weft_unload(w);
        return 1;
    }
    if (!__atomic_load_n(&g_handler_done, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g_handler_calls, __ATOMIC_RELAXED) != 1 ||
        __atomic_load_n(&g_handler_rc, __ATOMIC_ACQUIRE) !=
            WEFT_SIGNAL_INVALID ||
        __atomic_load_n(&g_handler_unexpected_rc, __ATOMIC_RELAXED) != 0) {
        fprintf(stderr,
                "signal.lock_deadlock: signal probe failed under the registry "
                "lock (calls=%d done=%d rc=%d unexpected=%d)\n",
                __atomic_load_n(&g_handler_calls, __ATOMIC_RELAXED),
                __atomic_load_n(&g_handler_done, __ATOMIC_ACQUIRE),
                __atomic_load_n(&g_handler_rc, __ATOMIC_ACQUIRE),
                __atomic_load_n(&g_handler_unexpected_rc, __ATOMIC_RELAXED));
        (void)weft_dlapi_unregister_handle(NULL, (void *)&dummy);
        (void)weft_unload(w);
        return 1;
    }
    if (__atomic_load_n(&g_format_calls_in_handler, __ATOMIC_RELAXED) != 0) {
        fprintf(stderr,
                "signal.lock_deadlock: handler used non-async-safe formatting "
                "%d time(s)\n",
                __atomic_load_n(&g_format_calls_in_handler, __ATOMIC_RELAXED));
        (void)weft_dlapi_unregister_handle(NULL, (void *)&dummy);
        (void)weft_unload(w);
        return 1;
    }
    rc = weft_dlapi_unregister_handle(NULL, (void *)&dummy);
    if (rc != WEFT_OK) {
        fprintf(stderr,
                "signal.lock_deadlock: unregister_handle returned %d\n", rc);
        (void)weft_unload(w);
        return 1;
    }
    weft_dlapi_error_destroy(NULL);
    if (weft_unload(w) != WEFT_OK) {
        fprintf(stderr, "signal.lock_deadlock: unload failed\n");
        return 1;
    }
    if (mock_sig_cleanup_calls() != 1 || mock_sig_violation() != 0) {
        fprintf(stderr,
                "signal.lock_deadlock: cleanup=%d violation=%d\n",
                mock_sig_cleanup_calls(), mock_sig_violation());
        return 1;
    }
    return 0;
}

static int wait_child(pid_t pid, int timeout_ms)
{
    struct timespec start, now;
    int status = 0;

    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid)
            return status;
        if (r < 0)
            return -1;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - start.tv_sec) * 1000 +
                (now.tv_nsec - start.tv_nsec) / 1000000 >= timeout_ms) {
            kill(pid, SIGKILL);
            (void)waitpid(pid, &status, 0);
            return -2;
        }
        {
            struct timespec ts = {0, 2 * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
    }
}

int main(void)
{
    pid_t pid;
    int status;
    int exit_code = 0;
    int bootstrap;

    bootstrap = signal_mock_harness_reexec("weft-signal-lock", &exit_code);
    if (bootstrap > 0)
        return exit_code;
    if (bootstrap < 0) {
        fprintf(stderr, "signal.lock_deadlock: cannot prepare mock engine "
                        "layout\n");
        return 2;
    }
    fflush(NULL);
    pid = fork();
    if (pid < 0) {
        fprintf(stderr, "[FAIL] signal.lock_deadlock: fork failed\n");
        return 1;
    }
    if (pid == 0)
        _exit(child_run());
    status = wait_child(pid, 5000);
    if (status == -2) {
        fprintf(stderr,
                "[FAIL] signal.lock_deadlock: RED self-deadlock reproduced "
                "(handler blocked on lock held by interrupted thread, timeout)\n");
        return 1;
    }
    if (status < 0 || !WIFEXITED(status)) {
        fprintf(stderr,
                "[FAIL] signal.lock_deadlock: child terminated abnormally "
                "(status=0x%x)\n", status);
        return 1;
    }
    if (WEXITSTATUS(status) != 0) {
        fprintf(stderr,
                "[FAIL] signal.lock_deadlock: child reported failure (exit %d)\n",
                WEXITSTATUS(status));
        return 1;
    }
    printf("[PASS] signal.lock_deadlock: live-context error path completed "
           "under the registry lock without formatting/locking\n");
    return 0;
}
