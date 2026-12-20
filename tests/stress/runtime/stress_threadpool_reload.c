/*
 * Task 7.2 stress fixture: persistent host thread pool across repeated
 * weft_load/weft_unload cycles.
 *
 * Uses the sanitized Weft core + strong mock engine. A fixed pool of host
 * threads stays alive across cycles; each round the main thread loads a new
 * context, the pool concurrently registers/unregisters/dispatches hostfuncs on
 * that context, and only after every pool thread is quiescent does the main
 * thread unload. This exercises thread-local/callback-state/context generation
 * teardown while reusing the same OS threads under ASan+UBSan and TSan.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "weft.h"
#include "runtime_mock_harness.h"

#define NPOOL 4

static int g_failures;
static const char *g_names[NPOOL] = {
    "pool_hf_0", "pool_hf_1", "pool_hf_2", "pool_hf_3"
};
static const void *g_hosts[NPOOL];

static int pool_hf0(int x) { return x + 101; }
static int pool_hf1(int x) { return x + 102; }
static int pool_hf2(int x) { return x + 103; }
static int pool_hf3(int x) { return x + 104; }
static int pool_offset(int i)
{
    switch (i) {
    case 0: return 101;
    case 1: return 102;
    case 2: return 103;
    default: return 104;
    }
}

static long stress_cycles(void)
{
    const char *env = getenv("WEFT_STRESS_ITERS");
    if (env != NULL && env[0] != '\0') {
        char *end = NULL;
        long v = strtol(env, &end, 10);
        if (end != NULL && *end == '\0' && v > 0)
            return v;
    }
    return 12;
}

struct pool_state {
    _Atomic(weft_ctx *) ctx;
    atomic_int round;
    atomic_int done;
    atomic_int stop;
    atomic_int errors;
    atomic_llong ops;
};

struct pool_worker {
    struct pool_state *state;
    int id;
    int inner;
};

static void *pool_thread(void *opaque)
{
    struct pool_worker *w = (struct pool_worker *)opaque;
    struct pool_state *s = w->state;
    int seen = 0;

    for (;;) {
        int r;
        while ((r = atomic_load_explicit(&s->round, memory_order_acquire)) ==
                   seen &&
               !atomic_load_explicit(&s->stop, memory_order_acquire))
            sched_yield();
        if (atomic_load_explicit(&s->stop, memory_order_acquire))
            break;
        seen = r;
        weft_ctx *ctx = atomic_load_explicit(&s->ctx, memory_order_acquire);
        if (ctx == NULL) {
            atomic_fetch_add_explicit(&s->errors, 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&s->done, 1, memory_order_release);
            continue;
        }
        for (int i = 0; i < w->inner; i++) {
            int rc = weft_register_hostfunc(ctx, g_hosts[w->id],
                                            g_names[w->id], "iFi");
            if (rc != WEFT_OK) {
                if (atomic_fetch_add_explicit(&s->errors, 1,
                                              memory_order_relaxed) < 8)
                    fprintf(stderr,
                            "stress.threadpool_reload: register %s round=%d "
                            "rc=%d err=%s\n",
                            g_names[w->id], r, rc,
                            weft_dlerror(ctx) ? weft_dlerror(ctx) : "(null)");
                continue;
            }
            weft_engine_symbol_resolver_fn resolver = NULL;
            weft_engine_callback_dispatch_fn dispatcher = NULL;
            void *resolver_user = NULL;
            void *dispatcher_user = NULL;
            stress_mock_get_hooks(&resolver, &resolver_user, &dispatcher,
                                  &dispatcher_user);
            uintptr_t addr = 0;
            char err[160];
            err[0] = '\0';
            if (resolver == NULL || resolver_user == NULL ||
                resolver(resolver_user, g_names[w->id], "pool",
                         WEFT_SYMBOL_KIND_FUNC, &addr, NULL, NULL, err,
                         sizeof(err)) != WEFT_OK ||
                addr == 0) {
                if (atomic_fetch_add_explicit(&s->errors, 1,
                                              memory_order_relaxed) < 8)
                    fprintf(stderr,
                            "stress.threadpool_reload: resolver %s round=%d "
                            "err=%s\n",
                            g_names[w->id], r, err[0] ? err : "(none)");
            }
            uint32_t token = stress_mock_host_token(w->id);
            if (dispatcher != NULL && token != 0) {
                weft_guest_regs in, out;
                unsigned char x87[16];
                uint32_t flags = 0;
                int value = 7 + w->id + (i % 5);
                memset(&in, 0, sizeof(in));
                memset(&out, 0, sizeof(out));
                memset(x87, 0, sizeof(x87));
                err[0] = '\0';
                in.rdi = (uint64_t)(int64_t)value;
                int drc = dispatcher(
                    dispatcher_user, g_hosts[w->id], "iFi", token, &in, &out,
                    x87, &flags, err, sizeof(err));
                if (drc != WEFT_OK ||
                    (int)out.rax != value + pool_offset(w->id)) {
                    if (atomic_fetch_add_explicit(&s->errors, 1,
                                                  memory_order_relaxed) < 8)
                        fprintf(stderr,
                                "stress.threadpool_reload: dispatch %s round=%d "
                                "rc=%d rax=%d err=%s\n",
                                g_names[w->id], r, drc, (int)out.rax,
                                err[0] ? err : "(none)");
                }
            }
            rc = weft_unregister_hostfunc(ctx, g_hosts[w->id],
                                          g_names[w->id]);
            if (rc != WEFT_OK) {
                if (atomic_fetch_add_explicit(&s->errors, 1,
                                              memory_order_relaxed) < 8)
                    fprintf(stderr,
                            "stress.threadpool_reload: unregister %s round=%d "
                            "rc=%d err=%s\n",
                            g_names[w->id], r, rc,
                            weft_dlerror(ctx) ? weft_dlerror(ctx) : "(null)");
            }
            atomic_fetch_add_explicit(&s->ops, 1, memory_order_relaxed);
        }
        atomic_fetch_add_explicit(&s->done, 1, memory_order_release);
    }
    return NULL;
}

int main(void)
{
    struct pool_state state;
    struct pool_worker workers[NPOOL];
    pthread_t tids[NPOOL];
    long cycles = stress_cycles();
    int inner = 4;
    int exit_code = 0;
    int bootstrap;

    bootstrap = runtime_mock_harness_reexec("weft-runtime-threadpool",
                                            &exit_code);
    if (bootstrap > 0)
        return exit_code;
    if (bootstrap < 0) {
        fprintf(stderr, "[FAIL] stress.threadpool_reload: cannot prepare mock "
                        "engine layout\n");
        return 2;
    }
    alarm(60);
    g_hosts[0] = (const void *)&pool_hf0;
    g_hosts[1] = (const void *)&pool_hf1;
    g_hosts[2] = (const void *)&pool_hf2;
    g_hosts[3] = (const void *)&pool_hf3;
    stress_mock_set_hosts(g_hosts, NPOOL);

    atomic_init(&state.ctx, NULL);
    atomic_init(&state.round, 0);
    atomic_init(&state.done, 0);
    atomic_init(&state.stop, 0);
    atomic_init(&state.errors, 0);
    atomic_init(&state.ops, 0);
    for (int i = 0; i < NPOOL; i++) {
        workers[i].state = &state;
        workers[i].id = i;
        workers[i].inner = inner;
        if (pthread_create(&tids[i], NULL, pool_thread, &workers[i]) != 0) {
            fprintf(stderr, "[FAIL] stress.threadpool_reload: pthread_create "
                            "%d\n", i);
            return 1;
        }
    }
    for (long c = 1; c <= cycles; c++) {
        int cleanup_before = stress_mock_cleanup_calls();
        weft_ctx *w = weft_load(NULL);
        if (w == NULL) {
            fprintf(stderr,
                    "[FAIL] stress.threadpool_reload: weft_load cycle=%ld: %s\n",
                    c, weft_dlerror(NULL) ? weft_dlerror(NULL) : "(null)");
            g_failures++;
            break;
        }
        atomic_store_explicit(&state.ctx, w, memory_order_release);
        atomic_store_explicit(&state.round, (int)c, memory_order_release);
        int target = (int)c * NPOOL;
        while (atomic_load_explicit(&state.done, memory_order_acquire) <
               target)
            sched_yield();
        atomic_store_explicit(&state.ctx, NULL, memory_order_release);
        int urc = weft_unload(w);
        if (urc != WEFT_OK) {
            fprintf(stderr,
                    "[FAIL] stress.threadpool_reload: unload cycle=%ld rc=%d\n",
                    c, urc);
            g_failures++;
            break;
        }
        if (stress_mock_cleanup_calls() != cleanup_before + 1) {
            fprintf(stderr,
                    "[FAIL] stress.threadpool_reload: cleanup count cycle=%ld "
                    "before=%d after=%d\n",
                    c, cleanup_before, stress_mock_cleanup_calls());
            g_failures++;
            break;
        }
    }
    atomic_store_explicit(&state.stop, 1, memory_order_release);
    for (int i = 0; i < NPOOL; i++)
        pthread_join(tids[i], NULL);
    if (atomic_load(&state.errors) != 0 || atomic_load(&state.ops) == 0) {
        fprintf(stderr,
                "[FAIL] stress.threadpool_reload: errors=%d ops=%lld cycles=%ld\n",
                atomic_load(&state.errors), (long long)atomic_load(&state.ops),
                cycles);
        g_failures++;
    }
    if (g_failures != 0)
        return 1;
    printf("[PASS] stress.runtime.threadpool_reload: cycles=%ld pool=%d "
           "ops=%lld\n",
           cycles, NPOOL, (long long)atomic_load(&state.ops));
    fflush(stdout);
    return 0;
}
