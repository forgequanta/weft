/*
 * x86_64 guest fixture for the threads/TLS suite.
 *
 * Built by tests/initial/build_guest.sh (zig cc -target x86_64-linux-gnu).
 * All exported functions are deterministic so the host runner can assert exact
 * results without timing dependencies.
 */

#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdlib.h>

/* Per-thread guest TLS storage (initial-exec / general-dynamic chosen by libc). */
static __thread long g_tls_value = 0;

/* Basic deterministic scalar functions used by host concurrency tests. */
int thread_add(int a, int b)
{
    return a + b;
}

int thread_work(int n)
{
    uint64_t h = 1469598103934665603ULL;
    int i;
    if (n < 0)
        return -1;
    for (i = 0; i < n; i++) {
        h ^= (uint64_t)(unsigned)i;
        h *= 1099511628211ULL;
    }
    return (int)(h & 0x7fffffffU);
}

long tls_get_set(long v)
{
    long old = g_tls_value;
    g_tls_value = v;
    return old;
}

long tls_get(void)
{
    return g_tls_value;
}

/* ------------------------------------------------------------------ */
/* Guest-created pthreads with independent __thread TLS values.        */
/* ------------------------------------------------------------------ */

struct tls_worker_arg {
    int id;
    int ok;
    pthread_barrier_t *set_barrier;
    pthread_barrier_t *check_barrier;
};

static void *tls_worker(void *opaque)
{
    struct tls_worker_arg *arg = (struct tls_worker_arg *)opaque;
    long expected = 0x100000L + (long)arg->id * 17L;
    int i;

    /* Must not inherit another thread's TLS value. */
    arg->ok = (g_tls_value == 0);
    g_tls_value = expected;

    if (arg->set_barrier != NULL)
        pthread_barrier_wait(arg->set_barrier);

    for (i = 0; i < 200; i++)
        sched_yield();

    if (g_tls_value != expected)
        arg->ok = 0;

    if (arg->check_barrier != NULL)
        pthread_barrier_wait(arg->check_barrier);

    /* Re-read after all threads passed the barrier: value must still be ours. */
    if (g_tls_value != expected)
        arg->ok = 0;

    return NULL;
}

/* Create nthreads pthreads, each storing/verifying its own __thread value.
 * Returns 0 if every thread observed its own value, otherwise the number of
 * failed threads (positive), or -1 on allocation/thread creation failure. */
int guest_threads_tls(int nthreads)
{
    pthread_t *threads;
    struct tls_worker_arg *args;
    pthread_barrier_t barriers[2];
    int use_barriers = 0;
    int failures = 0;
    int i;

    if (nthreads <= 0)
        return 0;

    threads = (pthread_t *)calloc((size_t)nthreads, sizeof(*threads));
    args = (struct tls_worker_arg *)calloc((size_t)nthreads, sizeof(*args));
    if (threads == NULL || args == NULL) {
        free(threads);
        free(args);
        return -1;
    }

    if (pthread_barrier_init(&barriers[0], NULL, (unsigned)nthreads) == 0 &&
        pthread_barrier_init(&barriers[1], NULL, (unsigned)nthreads) == 0) {
        use_barriers = 1;
    } else {
        /* Fall back to yield-only stagger; still verifies isolation. */
        use_barriers = 0;
    }

    for (i = 0; i < nthreads; i++) {
        args[i].id = i;
        args[i].ok = 0;
        args[i].set_barrier = use_barriers ? &barriers[0] : NULL;
        args[i].check_barrier = use_barriers ? &barriers[1] : NULL;
        if (pthread_create(&threads[i], NULL, tls_worker, &args[i]) != 0) {
            int j;
            failures = -1;
            /* Cancel created workers so none stays blocked at the barrier. */
            for (j = 0; j < i; j++)
                pthread_cancel(threads[j]);
            for (j = 0; j < i; j++)
                pthread_join(threads[j], NULL);
            goto out;
        }
    }

    for (i = 0; i < nthreads; i++) {
        if (pthread_join(threads[i], NULL) != 0)
            failures++;
        else if (!args[i].ok)
            failures++;
    }

out:
    if (use_barriers) {
        pthread_barrier_destroy(&barriers[0]);
        pthread_barrier_destroy(&barriers[1]);
    }
    free(threads);
    free(args);
    return failures;
}

/* ------------------------------------------------------------------ */
/* Repeated thread create/exit churn (thread-exit cleanup path).       */
/* ------------------------------------------------------------------ */

struct churn_arg {
    int id;
    int sequence;
    int ok;
};

static void *churn_worker(void *opaque)
{
    struct churn_arg *arg = (struct churn_arg *)opaque;
    int i;
    long expected = (long)arg->sequence * 1000L + (long)arg->id;

    arg->ok = (g_tls_value == 0);
    g_tls_value = expected;
    for (i = 0; i < 16; i++)
        sched_yield();

    if (g_tls_value != expected)
        arg->ok = 0;
    return NULL;
}

/* Create/join nthreads per round for nrounds, checking TLS starts clean for
 * every newly created thread. Returns 0 on success, non-zero failure count,
 * or -1 on setup/creation failure. */
int guest_threads_churn(int nrounds, int nthreads)
{
    int round, i;
    int failures = 0;

    if (nrounds < 0 || nthreads <= 0)
        return -1;

    for (round = 0; round < nrounds; round++) {
        pthread_t *threads = (pthread_t *)calloc((size_t)nthreads, sizeof(*threads));
        struct churn_arg *args =
            (struct churn_arg *)calloc((size_t)nthreads, sizeof(*args));
        int created = 0;

        if (threads == NULL || args == NULL) {
            free(threads);
            free(args);
            return -1;
        }

        for (i = 0; i < nthreads; i++) {
            args[i].id = i;
            args[i].sequence = round;
            args[i].ok = 0;
            if (pthread_create(&threads[i], NULL, churn_worker, &args[i]) != 0) {
                failures++;
                break;
            }
            created++;
        }
        for (i = 0; i < created; i++) {
            if (pthread_join(threads[i], NULL) != 0 || !args[i].ok)
                failures++;
        }
        free(threads);
        free(args);
    }
    return failures;
}

/* ------------------------------------------------------------------ */
/* Minimal reentrancy (nested guest-to-guest calls).                   */
/* ------------------------------------------------------------------ */

static int reentrant_inner(int depth, int acc)
{
    volatile unsigned char local[64];
    int i;
    if (depth <= 0)
        return acc;
    local[0] = (unsigned char)depth;
    for (i = 1; i < 64; i++)
        local[i] = (unsigned char)(local[i - 1] * 31u + (unsigned)i);
    acc = acc * 3 + depth + (int)local[63];
    return reentrant_inner(depth - 1, acc);
}

int guest_reentrant(int depth)
{
    /* Deterministic for depth >= 0; matches reentrant_inner from depth 0. */
    if (depth < 0)
        return -1;
    return reentrant_inner(depth, 0);
}

/* ------------------------------------------------------------------ */
/* Stack probe used by guest_stack_size configuration tests.           */
/* ------------------------------------------------------------------ */

int guest_stack_probe(int seed)
{
    volatile unsigned char buf[8192];
    unsigned int sum = 0;
    int i;

    for (i = 0; i < (int)sizeof(buf); i++) {
        buf[i] = (unsigned char)((seed + i * 13) & 0xff);
    }
    for (i = 0; i < (int)sizeof(buf); i++) {
        sum = (sum * 33u + buf[i]) & 0x7fffffffU;
    }
    return (int)sum;
}

__attribute__((noinline)) static int stack_depth_recurse(int depth)
{
    volatile unsigned char buf[8192];
    int sub;
    int i;

    /* Touch every element: with only buf[0]/buf[8191] accessed clang shrinks
     * the volatile array/frame to ~32 bytes, so depth 300 would not actually
     * consume ~2.4 MiB of guest stack. */
    for (i = 0; i < (int)sizeof(buf); i++)
        buf[i] = (unsigned char)(depth + i);
    buf[0] = (unsigned char)depth;
    buf[sizeof(buf) - 1] = (unsigned char)(depth ^ 0xa5);
    if (depth <= 0)
        return (int)buf[0] + (int)buf[sizeof(buf) - 1];
    sub = stack_depth_recurse(depth - 1);
    /* Use the local buffer after recursion so the frame cannot be elided. */
    return sub + (int)(buf[0] ^ buf[sizeof(buf) - 1]);
}

int guest_stack_depth_probe(int depth)
{
    if (depth < 0 || depth > 1024)
        return -1;
    return stack_depth_recurse(depth);
}
