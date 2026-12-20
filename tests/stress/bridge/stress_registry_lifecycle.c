/*
 * Stress fixture: registry token dispatch racing unregister+prune
 * (review finding LIF-02 / callback registry lifecycle).
 *
 * A token can be looked up and returned to the bridge dispatcher without
 * keeping the registry lock while dispatch dereferences the entry. Concurrent
 * unregister + prune frees that entry, producing a use-after-free/race in the
 * current production path until callback/registry lifecycle pinning is
 * implemented by the later lifecycle tasks.
 *
 * This fixture intentionally targets the known-red path. Expected behavior on
 * the current tree:
 *   - ordinary build: may finish without a visible crash (UAF not reliably
 *     observable without a sanitizer);
 *   - ASan+UBSan: heap-use-after-free report (non-zero);
 *   - TSan: data race report (non-zero).
 * Once the production lifecycle is fixed, all sanitizer modes should pass.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bridge/weft_bridge.h"
#include "registry/weft_registry.h"

#define STRESS_DISPATCHERS 4
#define STRESS_DEFAULT_ITERS 1000

static weft_registry *g_reg;
static atomic_int g_stop;
static atomic_uint g_token;
static atomic_ullong g_dispatches;

static int stress_host(int x)
{
    return x + 1;
}

static void *dispatch_worker(void *arg)
{
    (void)arg;
    while (!atomic_load_explicit(&g_stop, memory_order_acquire)) {
        uint32_t tok = atomic_load_explicit(&g_token, memory_order_acquire);
        if (tok != 0) {
            weft_guest_regs regs;
            weft_guest_regs out;
            char err[128];
            memset(&regs, 0, sizeof(regs));
            memset(&out, 0, sizeof(out));
            regs.rdi = 5;
            (void)weft_bridge_dispatch(g_reg, tok, &regs, &out, err,
                                       sizeof(err));
            atomic_fetch_add_explicit(&g_dispatches, 1, memory_order_relaxed);
        } else {
            sched_yield();
        }
    }
    return NULL;
}

static long stress_iterations(void)
{
    const char *env = getenv("WEFT_STRESS_ITERS");
    if (env != NULL && env[0] != '\0') {
        char *end = NULL;
        long v = strtol(env, &end, 10);
        if (end != NULL && *end == '\0' && v > 0)
            return v;
    }
    return STRESS_DEFAULT_ITERS;
}

int main(void)
{
    pthread_t tids[STRESS_DISPATCHERS];
    long iterations = stress_iterations();

    alarm(60);
    if (weft_registry_create(&g_reg) != WEFT_OK || g_reg == NULL) {
        fprintf(stderr, "[FAIL] stress.bridge.registry_lifecycle: create\n");
        return 1;
    }
    atomic_init(&g_stop, 0);
    atomic_init(&g_token, 0);
    atomic_init(&g_dispatches, 0);
    for (int i = 0; i < STRESS_DISPATCHERS; i++) {
        if (pthread_create(&tids[i], NULL, dispatch_worker, NULL) != 0) {
            fprintf(stderr,
                    "[FAIL] stress.bridge.registry_lifecycle: pthread_create\n");
            return 1;
        }
    }

    for (long i = 0; i < iterations; i++) {
        const weft_reg_entry *ent = NULL;
        if (weft_hostfunc_register(g_reg, (const void *)&stress_host,
                                   "stress_fn", "iFi", &ent) == WEFT_OK &&
            ent != NULL) {
            atomic_store_explicit(&g_token, atomic_load(&ent->token),
                                  memory_order_release);
            usleep(1);
            (void)weft_hostfunc_unregister(g_reg, (const void *)&stress_host,
                                           "stress_fn");
            (void)weft_registry_prune(g_reg, NULL);
            atomic_store_explicit(&g_token, 0, memory_order_release);
        }
    }

    atomic_store_explicit(&g_stop, 1, memory_order_release);
    for (int i = 0; i < STRESS_DISPATCHERS; i++)
        pthread_join(tids[i], NULL);
    weft_registry_destroy(g_reg);
    printf("[PASS] stress.bridge.registry_lifecycle: iterations=%ld "
           "dispatches=%llu\n",
           iterations,
           (unsigned long long)atomic_load(&g_dispatches));
    fflush(stdout);
    return 0;
}
