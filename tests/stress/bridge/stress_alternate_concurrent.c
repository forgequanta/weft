/*
 * Stress fixture: concurrent alternate snapshot readers and writers.
 *
 * Writers publish immutable khash snapshots via addAlternate(); readers load
 * the snapshot lock-free through hasAlternate()/getAlternate(). The fixture
 * asserts every observed mapping is coherent and that cleanAlternate() frees
 * current and retired snapshots without UAF/leaks (run under ASan/TSan).
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "alternate.h"

void *customMalloc(size_t size) { return malloc(size); }
void *customCalloc(size_t n, size_t size) { return calloc(n, size); }
void *customRealloc(void *p, size_t size) { return realloc(p, size); }
void customFree(void *p) { free(p); }

#define STRESS_READERS 4
#define STRESS_WRITERS 2
#define STRESS_DEFAULT_ITERS 250

static atomic_int g_stop;
static atomic_int g_errors;
static atomic_long g_observations;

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

static void *reader_thread(void *opaque)
{
    int id = (int)(intptr_t)opaque;
    for (long i = 0; !atomic_load_explicit(&g_stop, memory_order_acquire);
         ++i) {
        /* Seed keys must always resolve coherently. */
        uintptr_t seed = 0x1000u + (uintptr_t)((i + id) % 64) * 0x100u;
        if (getAlternate((void *)seed) != (void *)(seed + 0x900000u) ||
            !hasAlternate((void *)seed)) {
            atomic_fetch_add_explicit(&g_errors, 1, memory_order_relaxed);
            break;
        }
        /* Probe the writers' ever-growing unique key range: either unmapped
         * or mapped to the exact paired target. */
        uintptr_t key = 0x200000u +
                        (uintptr_t)((i + id) % STRESS_WRITERS) * 0x100000u +
                        (uintptr_t)((i / STRESS_WRITERS) % 512) * 0x10u;
        void *got = getAlternate((void *)key);
        if (got != (void *)key && got != (void *)(key + 0x900000u)) {
            atomic_fetch_add_explicit(&g_errors, 1, memory_order_relaxed);
            break;
        }
        if (got == (void *)(key + 0x900000u))
            atomic_fetch_add_explicit(&g_observations, 1,
                                      memory_order_relaxed);
    }
    return NULL;
}

typedef struct writer_arg {
    int id;
    long iters;
} writer_arg;

static void *writer_thread(void *opaque)
{
    writer_arg *a = (writer_arg *)opaque;
    for (long i = 0; i < a->iters; ++i) {
        uintptr_t key = 0x200000u + (uintptr_t)a->id * 0x100000u +
                        (uintptr_t)i * 0x10u;
        addAlternate((void *)key, (void *)(key + 0x900000u));
    }
    return NULL;
}

int main(void)
{
    pthread_t readers[STRESS_READERS];
    pthread_t writers[STRESS_WRITERS];
    writer_arg wargs[STRESS_WRITERS];
    long iters = stress_iterations();

    alarm(90);
    atomic_init(&g_stop, 0);
    atomic_init(&g_errors, 0);
    atomic_init(&g_observations, 0);

    /* Seed a stable key set used by readers. */
    for (int i = 0; i < 64; ++i) {
        uintptr_t key = 0x1000u + (uintptr_t)i * 0x100u;
        addAlternate((void *)key, (void *)(key + 0x900000u));
    }
    for (int i = 0; i < STRESS_READERS; ++i) {
        if (pthread_create(&readers[i], NULL, reader_thread,
                           (void *)(intptr_t)i) != 0) {
            fprintf(stderr, "[FAIL] stress.alternate.concurrent: reader create\n");
            return 1;
        }
    }
    for (int i = 0; i < STRESS_WRITERS; ++i) {
        wargs[i].id = i;
        wargs[i].iters = iters > 0 ? iters : 1;
        if (pthread_create(&writers[i], NULL, writer_thread, &wargs[i]) != 0) {
            fprintf(stderr, "[FAIL] stress.alternate.concurrent: writer create\n");
            return 1;
        }
    }
    for (int i = 0; i < STRESS_WRITERS; ++i)
        pthread_join(writers[i], NULL);
    atomic_store_explicit(&g_stop, 1, memory_order_release);
    for (int i = 0; i < STRESS_READERS; ++i)
        pthread_join(readers[i], NULL);

    if (atomic_load(&g_errors) != 0) {
        fprintf(stderr, "[FAIL] stress.alternate.concurrent: incoherent snapshot\n");
        cleanAlternate();
        return 1;
    }
    cleanAlternate();
    if (hasAlternate((void *)0x1000u) || getAlternate((void *)0x1234u) != (void *)0x1234u) {
        fprintf(stderr, "[FAIL] stress.alternate.concurrent: cleanup did not reset table\n");
        return 1;
    }
    printf("[PASS] stress.alternate.concurrent: iterations=%ld observations=%ld\n",
           iters, atomic_load(&g_observations));
    fflush(stdout);
    return 0;
}
