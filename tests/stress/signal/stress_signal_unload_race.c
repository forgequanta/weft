/*
 * Task 6.3 stress fixture: concurrent signal forwarding vs weft_unload().
 *
 * Uses the strong mock engine in signal_mock_engine.h and the real weft_core
 * signal/lifecycle code. The mock engine tracks active handler entries and
 * marks a violation if cleanup runs while a handler is active.
 *
 *   1. Deterministic: hold an in-flight weft_handle_signal() in the engine and
 *      call weft_unload(); the unload must return WEFT_ERR_BUSY without
 *      cleaning up/freeing the engine. After the handler returns, unload
 *      succeeds and cleanup runs once.
 *   2. Race stress: worker threads hammer weft_handle_signal() while the main
 *      thread repeatedly loads/unloads the singleton context. No handler may
 *      observe a cleaned-up engine and no UAF/crash may occur (also suitable
 *      for ASan/TSan runs).
 */
#define _GNU_SOURCE

#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include "weft.h"
#include "signal/forward.h"
#include "signal_mock_engine.h"

static volatile uintptr_t g_live_ctx_word;
static volatile int g_stop_workers;
static volatile int g_worker_errors;
static volatile long g_worker_calls;

static long stress_iters(void)
{
    const char *v = getenv("WEFT_STRESS_ITERS");
    long n;

    if (v == NULL || v[0] == '\0')
        return 200;
    n = strtol(v, NULL, 10);
    if (n <= 0)
        return 1;
    if (n > 100000)
        return 100000;
    return n;
}

static int wait_flag(volatile int *flag, int timeout_ms)
{
    struct timespec start, now;

    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        if (__atomic_load_n(flag, __ATOMIC_ACQUIRE))
            return 1;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - start.tv_sec) * 1000 +
                (now.tv_nsec - start.tv_nsec) / 1000000 >= timeout_ms)
            return 0;
        sched_yield();
    }
}

struct single_arg {
    weft_ctx *w;
    int rc;
};

static void *single_handler_thread(void *p)
{
    struct single_arg *a = (struct single_arg *)p;
    siginfo_t si;
    ucontext_t uc;

    memset(&si, 0, sizeof(si));
    memset(&uc, 0, sizeof(uc));
    si.si_signo = SIGUSR1;
    a->rc = weft_handle_signal(a->w, SIGUSR1, &si, &uc);
    return NULL;
}

static void *signal_worker(void *arg)
{
    siginfo_t si;
    ucontext_t uc;

    (void)arg;
    memset(&si, 0, sizeof(si));
    memset(&uc, 0, sizeof(uc));
    si.si_signo = SIGUSR1;
    while (!__atomic_load_n(&g_stop_workers, __ATOMIC_ACQUIRE)) {
        uintptr_t word = __atomic_load_n(&g_live_ctx_word, __ATOMIC_ACQUIRE);
        if (word != 0) {
            int rc = weft_handle_signal((weft_ctx *)word, SIGUSR1, &si, &uc);
            if (rc != WEFT_SIGNAL_HANDLED && rc != WEFT_SIGNAL_INVALID &&
                rc != WEFT_SIGNAL_UNHANDLED) {
                __atomic_add_fetch(&g_worker_errors, 1, __ATOMIC_RELAXED);
            }
        }
        __atomic_add_fetch(&g_worker_calls, 1, __ATOMIC_RELAXED);
        sched_yield();
    }
    return NULL;
}

static int deterministic_busy_test(void)
{
    weft_ctx *w;
    mock_signal_engine_state *st;
    pthread_t th;
    struct single_arg arg;
    int cleanup_before, violation_before;

    w = weft_load(NULL);
    if (w == NULL) {
        const char *err = weft_dlerror(NULL);
        fprintf(stderr, "[FAIL] signal.unload_busy: weft_load failed: %s\n",
                err ? err : "(no dlerror)");
        return 1;
    }
    st = g_mock_sig_state;
    if (st == NULL) {
        fprintf(stderr, "[FAIL] signal.unload_busy: mock state missing\n");
        (void)weft_unload(w);
        return 1;
    }
    __atomic_store_n(&st->wait_in_handler, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&st->handler_entered, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&st->handler_release, 0, __ATOMIC_RELEASE);

    arg.w = w;
    arg.rc = -999;
    if (pthread_create(&th, NULL, single_handler_thread, &arg) != 0) {
        fprintf(stderr, "[FAIL] signal.unload_busy: pthread_create failed\n");
        (void)weft_unload(w);
        return 1;
    }
    if (!wait_flag(&st->handler_entered, 5000)) {
        fprintf(stderr,
                "[FAIL] signal.unload_busy: handler thread never entered\n");
        __atomic_store_n(&st->handler_release, 1, __ATOMIC_RELEASE);
        (void)pthread_join(th, NULL);
        (void)weft_unload(w);
        return 1;
    }

    cleanup_before = __atomic_load_n(&g_mock_sig_cleanup_calls, __ATOMIC_RELAXED);
    violation_before =
        __atomic_load_n(&g_mock_sig_violation, __ATOMIC_RELAXED);
    if (weft_unload(w) != WEFT_ERR_BUSY) {
        fprintf(stderr,
                "[FAIL] signal.unload_busy: unload did not return BUSY while "
                "a signal handler was in flight\n");
        __atomic_store_n(&st->handler_release, 1, __ATOMIC_RELEASE);
        (void)pthread_join(th, NULL);
        return 1;
    }
    if (__atomic_load_n(&g_mock_sig_cleanup_calls, __ATOMIC_RELAXED) !=
            cleanup_before ||
        __atomic_load_n(&st->alive, __ATOMIC_ACQUIRE) == 0) {
        fprintf(stderr,
                "[FAIL] signal.unload_busy: engine was cleaned up/freed while "
                "handler was active\n");
        __atomic_store_n(&st->handler_release, 1, __ATOMIC_RELEASE);
        (void)pthread_join(th, NULL);
        return 1;
    }

    __atomic_store_n(&st->handler_release, 1, __ATOMIC_RELEASE);
    (void)pthread_join(th, NULL);
    if (arg.rc != WEFT_SIGNAL_HANDLED) {
        fprintf(stderr,
                "[FAIL] signal.unload_busy: in-flight handler returned %d "
                "(expected HANDLED)\n", arg.rc);
        return 1;
    }
    if (__atomic_load_n(&g_mock_sig_violation, __ATOMIC_RELAXED) !=
        violation_before) {
        fprintf(stderr,
                "[FAIL] signal.unload_busy: mock engine observed use after "
                "cleanup\n");
        return 1;
    }
    if (weft_unload(w) != WEFT_OK) {
        fprintf(stderr,
                "[FAIL] signal.unload_busy: retry unload failed after handler "
                "returned\n");
        return 1;
    }
    if (__atomic_load_n(&g_mock_sig_cleanup_calls, __ATOMIC_RELAXED) !=
        cleanup_before + 1) {
        fprintf(stderr,
                "[FAIL] signal.unload_busy: engine cleanup did not run "
                "exactly once\n");
        return 1;
    }
    printf("[PASS] signal.unload_busy: unload returned BUSY while in-flight "
           "signal pinned engine, then cleaned up safely\n");
    return 0;
}

static int race_stress_test(long iters)
{
    pthread_t workers[2];
    long i;
    int failures = 0;

    g_stop_workers = 0;
    g_worker_errors = 0;
    g_worker_calls = 0;
    g_live_ctx_word = 0;

    for (int t = 0; t < 2; t++) {
        if (pthread_create(&workers[t], NULL, signal_worker, NULL) != 0) {
            fprintf(stderr, "[FAIL] signal.unload_race: pthread_create\n");
            g_stop_workers = 1;
            for (int j = 0; j < t; j++)
                (void)pthread_join(workers[j], NULL);
            return 1;
        }
    }

    for (i = 0; i < iters; i++) {
        weft_ctx *w = weft_load(NULL);
        int rc;

        if (w == NULL) {
            const char *err = weft_dlerror(NULL);
            fprintf(stderr, "[FAIL] signal.unload_race: load failed: %s\n",
                    err ? err : "(no dlerror)");
            failures++;
            break;
        }
        __atomic_store_n(&g_live_ctx_word, (uintptr_t)w, __ATOMIC_RELEASE);
        __atomic_store_n(&g_stop_workers, 0, __ATOMIC_RELEASE);
        for (;;) {
            rc = weft_unload(w);
            if (rc == WEFT_OK)
                break;
            if (rc == WEFT_ERR_BUSY) {
                sched_yield();
                continue;
            }
            fprintf(stderr,
                    "[FAIL] signal.unload_race: unload returned %d\n", rc);
            failures++;
            break;
        }
        __atomic_store_n(&g_live_ctx_word, 0, __ATOMIC_RELEASE);
        if (failures != 0)
            break;
    }

    /* Stop and join workers. */
    __atomic_store_n(&g_stop_workers, 1, __ATOMIC_RELEASE);
    for (int t = 0; t < 2; t++)
        (void)pthread_join(workers[t], NULL);

    if (__atomic_load_n(&g_mock_sig_violation, __ATOMIC_RELAXED) != 0) {
        fprintf(stderr,
                "[FAIL] signal.unload_race: mock engine observed handler after "
                "cleanup\n");
        failures++;
    }
    if (__atomic_load_n(&g_worker_errors, __ATOMIC_RELAXED) != 0) {
        fprintf(stderr,
                "[FAIL] signal.unload_race: %d unexpected handler return(s)\n",
                __atomic_load_n(&g_worker_errors, __ATOMIC_RELAXED));
        failures++;
    }
    if (failures == 0) {
        printf("[PASS] signal.unload_race: %ld load/unload cycles with "
               "concurrent signal calls, %ld handler attempts, no violation\n",
               iters,
               __atomic_load_n(&g_worker_calls, __ATOMIC_RELAXED));
    }
    return failures == 0 ? 0 : 1;
}

int main(void)
{
    int failures = 0;

    mock_sig_reset_counters();
    failures += deterministic_busy_test();

    mock_sig_reset_counters();
    failures += race_stress_test(stress_iters());

    return failures == 0 ? 0 : 1;
}
