/*
 * Stress fixture: concurrent registry token dispatch and unregister of
 * distinct entries (review finding LIF-02 / callback registry lifecycle).
 *
 * Each worker owns a unique hostfunc entry: it registers the entry, looks up
 * its token, dispatches through that token, then unregisters its own entry.
 * Other workers concurrently do the same for different names/entries, and a
 * foreach worker snapshots the registry. Same-entry dispatch racing
 * unregister is caller UB under the simplified lifecycle contract and is not
 * exercised here.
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

#define STRESS_WORKERS 4
#define STRESS_DEFAULT_ITERS 300

static weft_registry *g_reg;
static atomic_int g_stop;

static int stress_host(int x)
{
    return x + 1;
}

static int stress_foreach_visitor(const weft_reg_entry *entry, void *user)
{
    atomic_int *seen = (atomic_int *)user;
    if (entry != NULL && weft_registry_entry_is_valid(entry))
        atomic_fetch_add_explicit(seen, 1, memory_order_relaxed);
    return 0;
}

typedef struct worker_arg {
    int id;
    long iters;
    atomic_int *dispatches;
    atomic_int *errors;
} worker_arg;

static void *worker_thread(void *opaque)
{
    worker_arg *a = (worker_arg *)opaque;
    char name[64];

    snprintf(name, sizeof(name), "stress_reg_%d", a->id);
    for (long i = 0; i < a->iters; i++) {
        const weft_reg_entry *ent = NULL;
        uint32_t token;
        weft_guest_regs regs;
        weft_guest_regs out;
        char err[128];

        if (weft_hostfunc_register(g_reg, (const void *)&stress_host, name,
                                   "iFi", &ent) != WEFT_OK ||
            ent == NULL) {
            atomic_fetch_add_explicit(a->errors, 1, memory_order_relaxed);
            break;
        }
        token = atomic_load(&ent->token);
        if (weft_registry_find_by_token(g_reg, token, &ent) != WEFT_OK ||
            ent == NULL) {
            atomic_fetch_add_explicit(a->errors, 1, memory_order_relaxed);
            break;
        }
        weft_registry_entry_release(ent);

        memset(&regs, 0, sizeof(regs));
        memset(&out, 0, sizeof(out));
        regs.rdi = (uint64_t)(int64_t)(i + a->id * 1000);
        err[0] = '\0';
        if (weft_bridge_dispatch(g_reg, token, &regs, &out, err,
                                 sizeof(err)) != WEFT_OK ||
            (int32_t)out.rax != i + a->id * 1000 + 1) {
            atomic_fetch_add_explicit(a->errors, 1, memory_order_relaxed);
            break;
        }
        atomic_fetch_add_explicit(a->dispatches, 1, memory_order_relaxed);

        if (weft_hostfunc_unregister(g_reg, (const void *)&stress_host,
                                     name) != WEFT_OK) {
            atomic_fetch_add_explicit(a->errors, 1, memory_order_relaxed);
            break;
        }
    }
    return NULL;
}

static void *foreach_thread(void *opaque)
{
    atomic_int *seen = (atomic_int *)opaque;

    while (!atomic_load_explicit(&g_stop, memory_order_acquire))
        (void)weft_registry_foreach(g_reg, 0, stress_foreach_visitor, seen);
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
    pthread_t workers[STRESS_WORKERS];
    worker_arg args[STRESS_WORKERS];
    pthread_t foreach_th;
    atomic_int dispatches;
    atomic_int errors;
    atomic_int seen;
    long iterations = stress_iterations();

    alarm(90);
    if (weft_registry_create(&g_reg) != WEFT_OK || g_reg == NULL) {
        fprintf(stderr, "[FAIL] stress.bridge.registry_lifecycle: create\n");
        return 1;
    }
    atomic_init(&g_stop, 0);
    atomic_init(&dispatches, 0);
    atomic_init(&errors, 0);
    atomic_init(&seen, 0);

    if (pthread_create(&foreach_th, NULL, foreach_thread, &seen) != 0) {
        fprintf(stderr, "[FAIL] stress.bridge.registry_lifecycle: foreach "
                        "pthread_create\n");
        return 1;
    }
    for (int i = 0; i < STRESS_WORKERS; i++) {
        args[i].id = i;
        args[i].iters = iterations;
        args[i].dispatches = &dispatches;
        args[i].errors = &errors;
        if (pthread_create(&workers[i], NULL, worker_thread, &args[i]) != 0) {
            fprintf(stderr, "[FAIL] stress.bridge.registry_lifecycle: "
                            "pthread_create\n");
            return 1;
        }
    }
    for (int i = 0; i < STRESS_WORKERS; i++)
        pthread_join(workers[i], NULL);
    atomic_store_explicit(&g_stop, 1, memory_order_release);
    pthread_join(foreach_th, NULL);

    weft_registry_destroy(g_reg);
    if (atomic_load(&errors) != 0 || atomic_load(&dispatches) == 0) {
        fprintf(stderr,
                "[FAIL] stress.bridge.registry_lifecycle: errors=%d "
                "dispatches=%d seen=%d\n",
                atomic_load(&errors), atomic_load(&dispatches),
                atomic_load(&seen));
        return 1;
    }
    printf("[PASS] stress.bridge.registry_lifecycle: iterations=%ld "
           "dispatches=%d\n",
           iterations, atomic_load(&dispatches));
    fflush(stdout);
    return 0;
}
