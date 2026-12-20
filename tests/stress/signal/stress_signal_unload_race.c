/*
 * Signal forwarding stress fixture for legal context lifecycle ordering.
 *
 * Uses the mock engine in signal_mock_engine.c (compiled beside a temporary
 * copy of this test, see signal_mock_harness.h) and the real weft_core signal
 * forwarding/lifecycle code.
 *
 *   1. Valid-context concurrency: multiple threads call weft_handle_signal()
 *      on a live context; all calls complete before unload, and unload runs
 *      cleanup exactly once with no mock violation.
 *   2. Repeated load/handler/unload cycles: every cycle starts workers on the
 *      fresh live context, joins them, then unloads and verifies one cleanup
 *      per cycle. Overlapping unload with in-flight handler calls is caller UB
 *      under the simplified lifecycle contract and is not exercised.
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
#include "signal_mock_harness.h"

static volatile int g_worker_errors;
static volatile long g_worker_calls;

static long stress_iters(void)
{
    const char *v = getenv("WEFT_STRESS_ITERS");
    long n;

    if (v == NULL || v[0] == '\0')
        return 20;
    n = strtol(v, NULL, 10);
    if (n <= 0)
        return 1;
    if (n > 100000)
        return 100000;
    return n;
}

struct handler_arg {
    weft_ctx *w;
    int calls;
};

static void *signal_worker(void *opaque)
{
    struct handler_arg *a = (struct handler_arg *)opaque;
    siginfo_t si;
    ucontext_t uc;

    memset(&si, 0, sizeof(si));
    memset(&uc, 0, sizeof(uc));
    si.si_signo = SIGUSR1;
    for (int i = 0; i < a->calls; i++) {
        int rc = weft_handle_signal(a->w, SIGUSR1, &si, &uc);
        if (rc != WEFT_SIGNAL_HANDLED)
            __atomic_add_fetch(&g_worker_errors, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_worker_calls, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

static int run_workers(weft_ctx *w, int calls)
{
    pthread_t workers[2];
    struct handler_arg args[2];

    for (int i = 0; i < 2; i++) {
        args[i].w = w;
        args[i].calls = calls;
        if (pthread_create(&workers[i], NULL, signal_worker, &args[i]) != 0) {
            fprintf(stderr, "[FAIL] signal.valid_context: pthread_create\n");
            for (int j = 0; j < i; j++)
                (void)pthread_join(workers[j], NULL);
            return -1;
        }
    }
    for (int i = 0; i < 2; i++)
        (void)pthread_join(workers[i], NULL);
    return 0;
}

static int deterministic_valid_context_test(void)
{
    weft_ctx *w;

    __atomic_store_n(&g_worker_errors, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_worker_calls, 0, __ATOMIC_RELAXED);
    mock_sig_reset_counters();
    w = weft_load(NULL);
    if (w == NULL) {
        const char *err = weft_dlerror(NULL);
        fprintf(stderr, "[FAIL] signal.valid_context: weft_load failed: %s\n",
                err ? err : "(no dlerror)");
        return 1;
    }
    if (run_workers(w, 200) != 0) {
        (void)weft_unload(w);
        return 1;
    }
    if (__atomic_load_n(&g_worker_errors, __ATOMIC_RELAXED) != 0 ||
        mock_sig_handle_calls() != 400 || mock_sig_cleanup_calls() != 0) {
        fprintf(stderr,
                "[FAIL] signal.valid_context: errors=%d handled=%d cleanup=%d\n",
                __atomic_load_n(&g_worker_errors, __ATOMIC_RELAXED),
                mock_sig_handle_calls(), mock_sig_cleanup_calls());
        (void)weft_unload(w);
        return 1;
    }
    if (weft_unload(w) != WEFT_OK) {
        fprintf(stderr, "[FAIL] signal.valid_context: unload failed\n");
        return 1;
    }
    if (mock_sig_cleanup_calls() != 1 || mock_sig_violation() != 0) {
        fprintf(stderr,
                "[FAIL] signal.valid_context: cleanup=%d violation=%d\n",
                mock_sig_cleanup_calls(), mock_sig_violation());
        return 1;
    }
    printf("[PASS] signal.valid_context: concurrent handlers on live context "
           "completed before clean unload\n");
    return 0;
}

static int reload_cycles_test(long cycles)
{
    int failures = 0;

    __atomic_store_n(&g_worker_errors, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_worker_calls, 0, __ATOMIC_RELAXED);
    mock_sig_reset_counters();
    for (long i = 0; i < cycles; i++) {
        weft_ctx *w = weft_load(NULL);
        if (w == NULL) {
            const char *err = weft_dlerror(NULL);
            fprintf(stderr, "[FAIL] signal.reload_cycles: load failed: %s\n",
                    err ? err : "(no dlerror)");
            failures++;
            break;
        }
        if (run_workers(w, 100) != 0) {
            failures++;
            (void)weft_unload(w);
            break;
        }
        if (weft_unload(w) != WEFT_OK) {
            fprintf(stderr,
                    "[FAIL] signal.reload_cycles: unload cycle=%ld failed\n",
                    i);
            failures++;
            break;
        }
        if (mock_sig_cleanup_calls() != (int)i + 1) {
            fprintf(stderr,
                    "[FAIL] signal.reload_cycles: cleanup cycle=%ld got=%d\n",
                    i, mock_sig_cleanup_calls());
            failures++;
            break;
        }
    }
    if (__atomic_load_n(&g_worker_errors, __ATOMIC_RELAXED) != 0) {
        fprintf(stderr, "[FAIL] signal.reload_cycles: unexpected handler rc "
                        "count=%d\n",
                __atomic_load_n(&g_worker_errors, __ATOMIC_RELAXED));
        failures++;
    }
    if (mock_sig_violation() != 0) {
        fprintf(stderr, "[FAIL] signal.reload_cycles: mock violation\n");
        failures++;
    }
    if (failures == 0) {
        printf("[PASS] signal.reload_cycles: %ld legal load/handler/unload "
               "cycles, %ld handler calls, no violation\n",
               cycles, __atomic_load_n(&g_worker_calls, __ATOMIC_RELAXED));
    }
    return failures == 0 ? 0 : 1;
}

int main(void)
{
    int exit_code = 0;
    int bootstrap;
    int failures = 0;

    bootstrap = signal_mock_harness_reexec("weft-signal-unload", &exit_code);
    if (bootstrap > 0)
        return exit_code;
    if (bootstrap < 0) {
        fprintf(stderr, "[FAIL] signal.reload_cycles: cannot prepare mock "
                        "engine layout\n");
        return 2;
    }
    failures += deterministic_valid_context_test();
    failures += reload_cycles_test(stress_iters());
    return failures == 0 ? 0 : 1;
}
