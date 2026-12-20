/*
 * Host runner for the threads/TLS initial suite.
 *
 * Every case runs in its own forked child (unless --no-fork). Host threads in
 * a case are always created inside that child after fork, so no thread state is
 * ever shared across a fork boundary.
 *
 * Linked against $WEFT_BUILD_DIR/libweft.so.
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "weft.h"
#include "../../common.h"

#define CASE_TIMEOUT_SEC 60

static const char *g_guest_path = NULL;
static const char *g_guest_cb_path = NULL;
static const char *g_guest_slow_init_path = NULL;

struct guest_api {
    int (*thread_add)(int, int);
    int (*thread_work)(int);
    long (*tls_get_set)(long);
    long (*tls_get)(void);
    int (*guest_threads_tls)(int);
    int (*guest_threads_churn)(int, int);
    int (*guest_reentrant)(int);
    int (*guest_stack_probe)(int);
    int (*guest_stack_depth_probe)(int);
    int (*guest_pthread_huge_stack)(uint64_t);
    int (*guest_register_tls_dtor)(int *);
    int (*guest_spawn_detached_dtors)(int *, int *, int *, int);
    int (*guest_pthread_attr_setstack_boundary)(uint64_t, uint64_t *);
    int (*guest_pthread_attr_setstacksize_rc)(uint64_t);
    int (*guest_pthread_failed_create)(int *);
    int (*guest_pthread_failed_create_guarded)(int *);
    int (*guest_spawn_slow_worker)(int *, volatile int *, volatile int *, int);
    int (*guest_sleep_with_start)(int, volatile int *);
    int (*guest_register_tls_dtor_in_fini)(int *);
};

static int copy_symbol(weft_ctx *w, void *handle, const char *name,
                       const char *sig, void *out, size_t out_size,
                       const char *case_name)
{
    void *p = weft_dlsym_with_signature(w, handle, name, sig);
    if (p == NULL) {
        const char *err = weft_dlerror(w);
        TEST_FAIL(case_name, "dlsym_with_signature(%s, \"%s\") failed: %s",
                  name, sig, err ? err : "(no dlerror)");
        return -1;
    }
    if (out_size != sizeof(p)) {
        TEST_FAIL(case_name, "internal: function pointer size mismatch");
        return -1;
    }
    memcpy(out, &p, sizeof(p));
    return 0;
}

static int load_guest(const weft_config *cfg, const char *case_name,
                      weft_ctx **out_w, void **out_lib, struct guest_api *api)
{
    weft_ctx *w;
    void *lib;

    *out_w = NULL;
    *out_lib = NULL;
    memset(api, 0, sizeof(*api));

    w = weft_load(cfg);
    if (w == NULL) {
        TEST_FAIL(case_name, "weft_load returned NULL");
        return -1;
    }
    *out_w = w;

    lib = weft_dlopen(w, g_guest_path, RTLD_NOW);
    if (lib == NULL) {
        const char *err = weft_dlerror(w);
        TEST_FAIL(case_name, "weft_dlopen(%s) failed: %s",
                  g_guest_path ? g_guest_path : "(null)",
                  err ? err : "(no dlerror)");
        return -1;
    }
    *out_lib = lib;

    if (copy_symbol(w, lib, "thread_add", "iFii",
                    &api->thread_add, sizeof(api->thread_add), case_name) != 0 ||
        copy_symbol(w, lib, "thread_work", "iFi",
                    &api->thread_work, sizeof(api->thread_work), case_name) != 0 ||
        copy_symbol(w, lib, "tls_get_set", "lFl",
                    &api->tls_get_set, sizeof(api->tls_get_set), case_name) != 0 ||
        copy_symbol(w, lib, "tls_get", "lFv",
                    &api->tls_get, sizeof(api->tls_get), case_name) != 0 ||
        copy_symbol(w, lib, "guest_threads_tls", "iFi",
                    &api->guest_threads_tls, sizeof(api->guest_threads_tls),
                    case_name) != 0 ||
        copy_symbol(w, lib, "guest_threads_churn", "iFii",
                    &api->guest_threads_churn, sizeof(api->guest_threads_churn),
                    case_name) != 0 ||
        copy_symbol(w, lib, "guest_reentrant", "iFi",
                    &api->guest_reentrant, sizeof(api->guest_reentrant),
                    case_name) != 0 ||
        copy_symbol(w, lib, "guest_stack_probe", "iFi",
                    &api->guest_stack_probe, sizeof(api->guest_stack_probe),
                    case_name) != 0 ||
        copy_symbol(w, lib, "guest_stack_depth_probe", "iFi",
                    &api->guest_stack_depth_probe,
                    sizeof(api->guest_stack_depth_probe), case_name) != 0 ||
        copy_symbol(w, lib, "guest_pthread_huge_stack", "iFL",
                    &api->guest_pthread_huge_stack,
                    sizeof(api->guest_pthread_huge_stack), case_name) != 0 ||
        copy_symbol(w, lib, "guest_register_tls_dtor", "iFp",
                    &api->guest_register_tls_dtor,
                    sizeof(api->guest_register_tls_dtor), case_name) != 0 ||
        copy_symbol(w, lib, "guest_spawn_detached_dtors", "iFpppi",
                    &api->guest_spawn_detached_dtors,
                    sizeof(api->guest_spawn_detached_dtors), case_name) != 0 ||
        copy_symbol(w, lib, "guest_pthread_attr_setstack_boundary", "iFLp",
                    &api->guest_pthread_attr_setstack_boundary,
                    sizeof(api->guest_pthread_attr_setstack_boundary),
                    case_name) != 0 ||
        copy_symbol(w, lib, "guest_pthread_attr_setstacksize_rc", "iFL",
                    &api->guest_pthread_attr_setstacksize_rc,
                    sizeof(api->guest_pthread_attr_setstacksize_rc),
                    case_name) != 0 ||
        copy_symbol(w, lib, "guest_pthread_failed_create", "iFp",
                    &api->guest_pthread_failed_create,
                    sizeof(api->guest_pthread_failed_create), case_name) != 0 ||
        copy_symbol(w, lib, "guest_pthread_failed_create_guarded", "iFp",
                    &api->guest_pthread_failed_create_guarded,
                    sizeof(api->guest_pthread_failed_create_guarded),
                    case_name) != 0 ||
        copy_symbol(w, lib, "guest_spawn_slow_worker", "iFpppi",
                    &api->guest_spawn_slow_worker,
                    sizeof(api->guest_spawn_slow_worker), case_name) != 0 ||
        copy_symbol(w, lib, "guest_sleep_with_start", "iFip",
                    &api->guest_sleep_with_start,
                    sizeof(api->guest_sleep_with_start), case_name) != 0 ||
        copy_symbol(w, lib, "guest_register_tls_dtor_in_fini", "iFp",
                    &api->guest_register_tls_dtor_in_fini,
                    sizeof(api->guest_register_tls_dtor_in_fini), case_name) !=
            0) {
        return -1;
    }
    return 0;
}

static int unload_guest(weft_ctx *w, void *lib, const char *case_name)
{
    int rc;
    if (lib != NULL) {
        rc = weft_dlclose(w, lib);
        if (rc != 0)
            TEST_FAIL(case_name, "weft_dlclose failed: %d", rc);
    }
    rc = weft_unload(w);
    if (rc != 0) {
        TEST_FAIL(case_name, "weft_unload failed: %d", rc);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Case 1: 8 host threads concurrently call the same guest function 10k */
/* ------------------------------------------------------------------ */

struct concurrent_arg {
    struct guest_api *api;
    int tid;
    int iterations;
    int work_expected;
    int failures;
};

static void *concurrent_worker(void *opaque)
{
    struct concurrent_arg *arg = (struct concurrent_arg *)opaque;
    int i;

    for (i = 0; i < arg->iterations; i++) {
        int a = (arg->tid + 1) * 100000 + i;
        int b = i * 3 - arg->tid * 7;
        int got = arg->api->thread_add(a, b);
        if (got != a + b) {
            arg->failures++;
            break;
        }
        if (arg->api->thread_work(100) != arg->work_expected) {
            arg->failures++;
            break;
        }
    }
    return NULL;
}

static int case_host_concurrent(void)
{
    const char *name = "threads.host_concurrent";
    weft_ctx *w;
    void *lib;
    struct guest_api api;
    pthread_t threads[8];
    struct concurrent_arg args[8];
    int i, rc = 0;

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;

    /* Sanity check deterministic work function before concurrency. */
    ASSERT_EQ(api.thread_add(2, 3), 5, name);
    ASSERT_EQ(api.thread_work(-1), -1, name);
    int work_expected = api.thread_work(100);
    ASSERT_TRUE(work_expected >= 0, name);

    for (i = 0; i < 8; i++) {
        args[i].api = &api;
        args[i].tid = i;
        args[i].iterations = 10000;
        args[i].work_expected = work_expected;
        args[i].failures = 0;
        if (pthread_create(&threads[i], NULL, concurrent_worker, &args[i]) != 0) {
            TEST_FAIL(name, "pthread_create failed for worker %d", i);
            rc = 1;
            break;
        }
    }
    for (int j = 0; j < i; j++)
        pthread_join(threads[j], NULL);

    for (int j = 0; j < i; j++) {
        if (args[j].failures != 0) {
            TEST_FAIL(name, "worker %d had %d bad results", j, args[j].failures);
            rc = 1;
        }
    }

    if (unload_guest(w, lib, name) != 0)
        rc = 1;
    return rc != 0 || weft_test_failures != 0;
}

/* ------------------------------------------------------------------ */
/* Case 2: host threads each have independent guest TLS               */
/* ------------------------------------------------------------------ */

struct tls_thread_arg {
    struct guest_api *api;
    int tid;
    int failures;
};

static void *tls_thread_worker(void *opaque)
{
    struct tls_thread_arg *arg = (struct tls_thread_arg *)opaque;
    long base = 1000L + (long)arg->tid * 37L;
    int i;

    /* A fresh host thread must start with guest TLS zeroed. */
    if (arg->api->tls_get_set(base) != 0) {
        arg->failures++;
        return NULL;
    }
    if (arg->api->tls_get() != base) {
        arg->failures++;
        return NULL;
    }
    for (i = 0; i < 1000; i++) {
        long want = base + i;
        long old = arg->api->tls_get_set(want);
        if (old != (i == 0 ? base : want - 1)) {
            arg->failures++;
            return NULL;
        }
        if (arg->api->tls_get() != want) {
            arg->failures++;
            return NULL;
        }
    }
    return NULL;
}

static int case_host_tls_threads(void)
{
    const char *name = "threads.host_tls_threads";
    weft_ctx *w;
    void *lib;
    struct guest_api api;
    pthread_t threads[8];
    struct tls_thread_arg args[8];
    int i, rc = 0;

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;

    for (i = 0; i < 8; i++) {
        args[i].api = &api;
        args[i].tid = i;
        args[i].failures = 0;
        if (pthread_create(&threads[i], NULL, tls_thread_worker, &args[i]) != 0) {
            TEST_FAIL(name, "pthread_create failed for worker %d", i);
            rc = 1;
            break;
        }
    }
    for (int j = 0; j < i; j++)
        pthread_join(threads[j], NULL);
    for (int j = 0; j < i; j++) {
        if (args[j].failures != 0) {
            TEST_FAIL(name, "TLS worker %d failed (%d)", j, args[j].failures);
            rc = 1;
        }
    }

    /* Main thread's TLS must be independent from all workers. */
    ASSERT_EQ(api.tls_get_set(7777), 0, name);
    ASSERT_EQ(api.tls_get(), 7777, name);

    if (unload_guest(w, lib, name) != 0)
        rc = 1;
    return rc != 0 || weft_test_failures != 0;
}

/* ------------------------------------------------------------------ */
/* Case 3: thread pool exists before weft_load, then calls guest       */
/* ------------------------------------------------------------------ */

struct pool_state {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int started;
    int stop;
    struct guest_api *api;
    int iterations;
    int failures[8];
};

struct pool_worker {
    struct pool_state *state;
    int tid;
};

static void *pool_worker_fn(void *opaque)
{
    struct pool_worker *pw = (struct pool_worker *)opaque;
    struct pool_state *st = pw->state;
    int i;

    pthread_mutex_lock(&st->mu);
    while (!st->started && !st->stop)
        pthread_cond_wait(&st->cv, &st->mu);
    pthread_mutex_unlock(&st->mu);
    if (st->stop)
        return NULL;

    for (i = 0; i < st->iterations; i++) {
        int a = pw->tid * 1000 + i;
        int b = (i % 97) - 40;
        if (st->api->thread_add(a, b) != a + b) {
            st->failures[pw->tid]++;
            break;
        }
    }
    return NULL;
}

static int case_pool_before_load(void)
{
    const char *name = "threads.pool_before_load";
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
    struct pool_state state;
    struct pool_worker workers[8];
    pthread_t threads[8];
    weft_ctx *w;
    void *lib;
    struct guest_api api;
    int i, rc = 0;

    memset(&state, 0, sizeof(state));
    state.mu = mu;
    state.cv = cv;
    state.iterations = 10000;

    /* Create the host thread pool before Weft is initialized. */
    for (i = 0; i < 8; i++) {
        workers[i].state = &state;
        workers[i].tid = i;
        if (pthread_create(&threads[i], NULL, pool_worker_fn, &workers[i]) != 0) {
            TEST_FAIL(name, "pthread_create failed for pool worker %d", i);
            state.stop = 1;
            pthread_mutex_lock(&state.mu);
            pthread_cond_broadcast(&state.cv);
            pthread_mutex_unlock(&state.mu);
            for (int j = 0; j < i; j++)
                pthread_join(threads[j], NULL);
            return 1;
        }
    }

    /* Give the pre-existing threads a moment to block in the condvar. */
    usleep(20000);

    if (load_guest(NULL, name, &w, &lib, &api) != 0) {
        state.stop = 1;
        pthread_mutex_lock(&state.mu);
        pthread_cond_broadcast(&state.cv);
        pthread_mutex_unlock(&state.mu);
        for (i = 0; i < 8; i++)
            pthread_join(threads[i], NULL);
        return 1;
    }

    state.api = &api;
    pthread_mutex_lock(&state.mu);
    state.started = 1;
    pthread_cond_broadcast(&state.cv);
    pthread_mutex_unlock(&state.mu);

    for (i = 0; i < 8; i++)
        pthread_join(threads[i], NULL);

    for (i = 0; i < 8; i++) {
        if (state.failures[i] != 0) {
            TEST_FAIL(name, "pool worker %d had %d bad results",
                      i, state.failures[i]);
            rc = 1;
        }
    }

    if (unload_guest(w, lib, name) != 0)
        rc = 1;
    return rc != 0 || weft_test_failures != 0;
}

/* ------------------------------------------------------------------ */
/* Task 2.7 red contract: persistent pool across unload/reload         */
/* ------------------------------------------------------------------ */

static void groom_threads_heap(void);

struct reload_pool_state {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    struct guest_api *api;
    int phase;
    int stop;
    int ready;
    int done;
    int errors[4];
    int nthreads;
};

struct reload_pool_worker {
    struct reload_pool_state *state;
    int tid;
};

static void *reload_pool_worker_fn(void *opaque)
{
    struct reload_pool_worker *pw = (struct reload_pool_worker *)opaque;
    struct reload_pool_state *st = pw->state;
    struct guest_api api;
    int tid = pw->tid;
    int bad = 0;
    long tls_value = 0x4000L + (long)tid;

    pthread_mutex_lock(&st->mu);
    while (st->phase < 1 && !st->stop)
        pthread_cond_wait(&st->cv, &st->mu);
    if (st->stop) {
        pthread_mutex_unlock(&st->mu);
        return NULL;
    }
    api = *st->api;
    pthread_mutex_unlock(&st->mu);

    if (api.thread_add(tid, 5) != tid + 5)
        bad = 1;
    if (api.tls_get_set(tls_value) != 0)
        bad = 1;
    if (api.tls_get() != tls_value)
        bad = 1;

    pthread_mutex_lock(&st->mu);
    if (bad)
        st->errors[tid]++;
    st->ready++;
    pthread_cond_broadcast(&st->cv);
    while (st->phase < 2 && !st->stop)
        pthread_cond_wait(&st->cv, &st->mu);
    if (st->stop) {
        pthread_mutex_unlock(&st->mu);
        return NULL;
    }
    api = *st->api;
    pthread_mutex_unlock(&st->mu);

    /* New engine generation: this long-lived host thread must get a fresh
     * emu bound to the new context, so guest TLS must start at zero. */
    bad = 0;
    if (api.tls_get() != 0)
        bad = 1;
    if (api.thread_add(tid, 5) != tid + 5)
        bad = 1;

    pthread_mutex_lock(&st->mu);
    if (bad)
        st->errors[tid]++;
    st->done++;
    pthread_cond_broadcast(&st->cv);
    while (st->phase < 3 && !st->stop)
        pthread_cond_wait(&st->cv, &st->mu);
    pthread_mutex_unlock(&st->mu);
    /* Exit after the reloaded generation is also unloaded. */
    return NULL;
}

static int case_pool_reload_after_unload(void)
{
    const char *name = "threads.pool_reload_after_unload";
    struct reload_pool_state st;
    struct reload_pool_worker workers[2];
    pthread_t threads[2];
    struct guest_api api1, api2;
    weft_ctx *w1 = NULL, *w2 = NULL;
    void *lib1 = NULL, *lib2 = NULL;
    int i, rc = 0;
    int created = 0;

    if (load_guest(NULL, name, &w1, &lib1, &api1) != 0)
        return 1;

    memset(&st, 0, sizeof(st));
    pthread_mutex_init(&st.mu, NULL);
    pthread_cond_init(&st.cv, NULL);
    st.api = &api1;
    st.nthreads = 2;

    for (i = 0; i < st.nthreads; i++) {
        workers[i].state = &st;
        workers[i].tid = i;
        if (pthread_create(&threads[i], NULL, reload_pool_worker_fn,
                           &workers[i]) != 0) {
            TEST_FAIL(name, "pthread_create failed for reload worker %d", i);
            rc = 1;
            break;
        }
        created++;
    }

    if (created == st.nthreads) {
        pthread_mutex_lock(&st.mu);
        st.phase = 1;
        pthread_cond_broadcast(&st.cv);
        while (st.ready < st.nthreads)
            pthread_cond_wait(&st.cv, &st.mu);
        pthread_mutex_unlock(&st.mu);

        if (unload_guest(w1, lib1, name) != 0)
            rc = 1;
        memset(&api1, 0, sizeof(api1));
        w1 = NULL;
        lib1 = NULL;

        if (load_guest(NULL, name, &w2, &lib2, &api2) != 0) {
            rc = 1;
        } else {
            pthread_mutex_lock(&st.mu);
            st.api = &api2;
            st.phase = 2;
            pthread_cond_broadcast(&st.cv);
            pthread_mutex_unlock(&st.mu);

            pthread_mutex_lock(&st.mu);
            while (st.done < st.nthreads)
                pthread_cond_wait(&st.cv, &st.mu);
            pthread_mutex_unlock(&st.mu);
            if (unload_guest(w2, lib2, name) != 0)
                rc = 1;
            groom_threads_heap();
            w2 = NULL;
            lib2 = NULL;
        }
    }

    pthread_mutex_lock(&st.mu);
    if (w2 == NULL)
        st.stop = 1;
    st.phase = 3;
    pthread_cond_broadcast(&st.cv);
    pthread_mutex_unlock(&st.mu);
    for (i = 0; i < created; i++)
        pthread_join(threads[i], NULL);
    for (i = 0; i < st.nthreads; i++) {
        if (st.errors[i] != 0) {
            TEST_FAIL(name, "reload worker %d failed (%d)", i, st.errors[i]);
            rc = 1;
        }
    }
    if (lib2 != NULL && w2 != NULL && unload_guest(w2, lib2, name) != 0)
        rc = 1;
    pthread_cond_destroy(&st.cv);
    pthread_mutex_destroy(&st.mu);
    return rc != 0 || weft_test_failures != 0;
}

/* ------------------------------------------------------------------ */
/* Task 2.7 red contract: worker exit after final unload               */
/* ------------------------------------------------------------------ */

static void groom_threads_heap(void)
{
    static const size_t sizes[] = {
        256, 512, 1024, 2048, 4096, 8192, 12288, 13584, 16384, 32768, 65536
    };
    size_t round;

    for (round = 0; round < sizeof(sizes) / sizeof(sizes[0]); ++round) {
        int i;
        for (i = 0; i < 64; ++i) {
            void *p = malloc(sizes[round]);
            if (p != NULL)
                memset(p, 0xA5, sizes[round]);
        }
    }
}

struct exit_pool_state {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    struct guest_api *api;
    int phase;
    int entered;
    int errors[4];
    int nthreads;
};

struct exit_pool_worker {
    struct exit_pool_state *state;
    int tid;
};

static void *exit_pool_worker_fn(void *opaque)
{
    struct exit_pool_worker *pw = (struct exit_pool_worker *)opaque;
    struct exit_pool_state *st = pw->state;
    struct guest_api api;
    int tid = pw->tid;
    int bad = 0;

    pthread_mutex_lock(&st->mu);
    while (st->phase < 1)
        pthread_cond_wait(&st->cv, &st->mu);
    api = *st->api;
    pthread_mutex_unlock(&st->mu);

    if (api.thread_add(tid, 5) != tid + 5)
        bad = 1;

    pthread_mutex_lock(&st->mu);
    if (bad)
        st->errors[tid]++;
    st->entered++;
    pthread_cond_broadcast(&st->cv);
    while (st->phase < 2)
        pthread_cond_wait(&st->cv, &st->mu);
    pthread_mutex_unlock(&st->mu);

    /* Thread exits after the engine context was released. */
    return NULL;
}

static int case_worker_exit_after_unload(void)
{
    const char *name = "threads.worker_exit_after_unload";
    struct exit_pool_state st;
    struct exit_pool_worker workers[2];
    pthread_t threads[2];
    struct guest_api api;
    weft_ctx *w = NULL;
    void *lib = NULL;
    int i, rc = 0;

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;

    memset(&st, 0, sizeof(st));
    pthread_mutex_init(&st.mu, NULL);
    pthread_cond_init(&st.cv, NULL);
    st.api = &api;
    st.nthreads = 2;

    for (i = 0; i < st.nthreads; i++) {
        workers[i].state = &st;
        workers[i].tid = i;
        if (pthread_create(&threads[i], NULL, exit_pool_worker_fn,
                           &workers[i]) != 0) {
            TEST_FAIL(name, "pthread_create failed for exit worker %d", i);
            st.phase = 2;
            pthread_cond_broadcast(&st.cv);
            for (int j = 0; j < i; j++)
                pthread_join(threads[j], NULL);
            pthread_cond_destroy(&st.cv);
            pthread_mutex_destroy(&st.mu);
            if (unload_guest(w, lib, name) != 0)
                return 1;
            return 1;
        }
    }

    pthread_mutex_lock(&st.mu);
    st.phase = 1;
    pthread_cond_broadcast(&st.cv);
    while (st.entered < st.nthreads)
        pthread_cond_wait(&st.cv, &st.mu);
    pthread_mutex_unlock(&st.mu);

    if (unload_guest(w, lib, name) != 0)
        rc = 1;
    groom_threads_heap();

    pthread_mutex_lock(&st.mu);
    st.phase = 2;
    pthread_cond_broadcast(&st.cv);
    pthread_mutex_unlock(&st.mu);
    for (i = 0; i < st.nthreads; i++)
        pthread_join(threads[i], NULL);
    for (i = 0; i < st.nthreads; i++) {
        if (st.errors[i] != 0) {
            TEST_FAIL(name, "exit worker %d failed (%d)", i, st.errors[i]);
            rc = 1;
        }
    }
    pthread_cond_destroy(&st.cv);
    pthread_mutex_destroy(&st.mu);
    return rc != 0 || weft_test_failures != 0;
}

/* ------------------------------------------------------------------ */
/* Case 4: guest creates/joins 100 pthreads with independent TLS       */
/* ------------------------------------------------------------------ */

static int case_guest_tls_100(void)
{
    const char *name = "threads.guest_tls_100";
    weft_ctx *w;
    void *lib;
    struct guest_api api;
    int rc = 0;

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;

    ASSERT_EQ(api.guest_threads_tls(100), 0, name);
    /* Main guest thread TLS remains its own zero value. */
    ASSERT_EQ(api.tls_get(), 0, name);

    if (unload_guest(w, lib, name) != 0)
        rc = 1;
    return rc != 0 || weft_test_failures != 0;
}

/* ------------------------------------------------------------------ */
/* Case 5: repeated guest thread create/exit cleanup                   */
/* ------------------------------------------------------------------ */

static int case_guest_thread_churn(void)
{
    const char *name = "threads.guest_thread_churn";
    weft_ctx *w;
    void *lib;
    struct guest_api api;
    int rc = 0;

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;

    ASSERT_EQ(api.guest_threads_churn(50, 4), 0, name);
    ASSERT_EQ(api.guest_threads_churn(1, 16), 0, name);

    if (unload_guest(w, lib, name) != 0)
        rc = 1;
    return rc != 0 || weft_test_failures != 0;
}

/* ------------------------------------------------------------------ */
/* Case 6: minimal reentrancy (nested guest->guest calls)              */
/* ------------------------------------------------------------------ */

static int expected_reentrant(int depth)
{
    unsigned char local[64];
    int acc = 0;
    int i;

    while (depth > 0) {
        local[0] = (unsigned char)depth;
        for (i = 1; i < 64; i++)
            local[i] = (unsigned char)((unsigned int)local[i - 1] * 31u +
                                       (unsigned int)i);
        acc = acc * 3 + depth + (int)local[63];
        depth--;
    }
    return acc;
}

static int case_reentrant(void)
{
    const char *name = "threads.reentrant";
    weft_ctx *w;
    void *lib;
    struct guest_api api;
    int depths[] = {0, 1, 2, 5, 16, 32};
    int rc = 0;

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;

    {
        size_t i;
        for (i = 0; i < sizeof(depths) / sizeof(depths[0]); i++) {
            int got = api.guest_reentrant(depths[i]);
            int want = expected_reentrant(depths[i]);
            ASSERT_EQ(got, want, name);
        }
    }
    ASSERT_EQ(api.guest_reentrant(-1), -1, name);

    if (unload_guest(w, lib, name) != 0)
        rc = 1;
    return rc != 0 || weft_test_failures != 0;
}

/* ------------------------------------------------------------------ */
/* Case 7: configurable guest stack size                               */
/* ------------------------------------------------------------------ */

static void stack_probe_sig_handler(int sig)
{
    _exit(70 + (sig & 0x3f));
}

static double monotonic_seconds(void);

static int env_case_timeout_sec(void)
{
    const char *env = getenv("WEFT_CASE_TIMEOUT");
    if (env != NULL && env[0] != '\0') {
        int v = atoi(env);
        if (v > 0 && v <= 120)
            return v;
    }
    return CASE_TIMEOUT_SEC;
}

/* Returns 0 on child exit/timeout (see *timed_out), -1 on wait error. */
static int wait_child_group_timeout(pid_t pid, int *status, int timeout_sec,
                                    int *timed_out)
{
    double deadline = monotonic_seconds() + (double)timeout_sec;
    *timed_out = 0;
    for (;;) {
        pid_t got = waitpid(pid, status, WNOHANG);
        if (got == pid) {
            if (WIFSIGNALED(*status))
                (void)kill(-pid, SIGKILL);
            return 0;
        }
        if (got < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (monotonic_seconds() >= deadline) {
            *timed_out = 1;
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, status, 0) < 0 && errno == EINTR)
                ;
            (void)kill(-pid, SIGKILL);
            return 0;
        }
        struct timespec ts = {0, 10 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
}

/* Run a deep stack probe in a fresh child (fork before weft_load) so a guest
 * stack overflow is observed without requiring fork-after-engine support and
 * without killing the test runner. Returns 0 on clean success, or a non-zero
 * failure marker (128+signal, or child exit status). */
static int run_stack_probe_child(size_t stack_size, int depth)
{
    pid_t pid = fork();
    int status = 0;

    if (pid < 0)
        return -1;
    if (pid == 0) {
        weft_config cfg;
        weft_ctx *w = NULL;
        void *lib = NULL;
        struct guest_api api;
        struct sigaction sa;
        int rc;

        (void)setpgid(0, 0);
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = stack_probe_sig_handler;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, NULL);
        sigaction(SIGBUS, &sa, NULL);
        sigaction(SIGABRT, &sa, NULL);
        alarm((unsigned int)env_case_timeout_sec());

        memset(&cfg, 0, sizeof(cfg));
        cfg.struct_size = sizeof(cfg);
        cfg.abi_version = WEFT_ABI_VERSION;
        cfg.dynarec = -1;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        cfg.guest_stack_size = stack_size;
        if (load_guest(&cfg, "threads.stack_size_config", &w, &lib, &api) != 0)
            _exit(2);
        rc = api.guest_stack_depth_probe(depth);
        if (unload_guest(w, lib, "threads.stack_size_config") != 0)
            _exit(3);
        _exit(rc >= 0 ? 0 : 4);
    }
    (void)setpgid(pid, pid);
    {
        int timed_out = 0;
        if (wait_child_group_timeout(pid, &status, env_case_timeout_sec(),
                                     &timed_out) < 0)
            return -1;
        if (timed_out)
            return 128 + SIGKILL;
    }
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

static int case_stack_size_config(void)
{
    const char *name = "threads.stack_size_config";
    int rc;

    /* 1 MiB stack: shallow recursion (32 * ~8 KiB) succeeds, deep recursion
     * (300 * ~8 KiB = ~2.4 MiB) must overflow/fail. */
    rc = run_stack_probe_child(1024 * 1024, 32);
    ASSERT_EQ(rc, 0, name);
    rc = run_stack_probe_child(1024 * 1024, 300);
    ASSERT_TRUE(rc != 0, name);
    if (rc == 0)
        TEST_FAIL(name,
                  "guest_stack_size=1MiB did not limit deep guest stack usage");

    /* 8 MiB stack: the same 2.4 MiB recursion must succeed. */
    rc = run_stack_probe_child(8 * 1024 * 1024, 300);
    ASSERT_EQ(rc, 0, name);

    return weft_test_failures != 0;
}

/* ------------------------------------------------------------------ */
/* Task 6.5 red contract: huge guest pthread stack sizes               */
/* ------------------------------------------------------------------ */

static int case_huge_stack_attr(void)
{
    const char *name = "threads.huge_stack_attr";
    static const uint64_t sizes[] = {
        (uint64_t)3 << 30,
        (uint64_t)4 << 30,
        ((uint64_t)4 << 30) + (64u << 10),
        ((uint64_t)4 << 30) + (1024u << 10),
        UINT64_MAX,
    };
    weft_ctx *w;
    void *lib;
    struct guest_api api;
    int rc = 0;
    size_t i;

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;

    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        int err = api.guest_pthread_huge_stack(sizes[i]);
        if (err == 0) {
            TEST_FAIL(name,
                      "pthread_create accepted/truncated huge stacksize "
                      "0x%llx and ran the worker",
                      (unsigned long long)sizes[i]);
            rc = 1;
        } else if (err != EINVAL && err != ENOMEM && err != EAGAIN) {
            TEST_FAIL(name,
                      "huge stacksize 0x%llx returned unexpected error %d "
                      "(expected EINVAL/ENOMEM/EAGAIN)",
                      (unsigned long long)sizes[i], err);
            rc = 1;
        }
    }

    if (unload_guest(w, lib, name) != 0)
        rc = 1;
    return rc != 0 || weft_test_failures != 0;
}

/* ------------------------------------------------------------------ */
/* Task 6.7 review fixes: concurrent exit/TLS dtor, guest worker       */
/* cleanup, stack boundary and pthread_create failure rollback.        */
/* ------------------------------------------------------------------ */

struct mt_dtor_state {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    struct guest_api *api;
    int phase;
    int registered;
    int errors;
    int nt;
    int markers[8];
};

struct mt_dtor_arg {
    struct mt_dtor_state *st;
    int idx;
};

static void *mt_dtor_worker(void *opaque)
{
    struct mt_dtor_arg *a = (struct mt_dtor_arg *)opaque;
    struct mt_dtor_state *st = a->st;
    int rc;

    pthread_mutex_lock(&st->mu);
    while (st->phase < 1)
        pthread_cond_wait(&st->cv, &st->mu);
    pthread_mutex_unlock(&st->mu);

    rc = st->api->guest_register_tls_dtor(&st->markers[a->idx]);
    pthread_mutex_lock(&st->mu);
    if (rc != 0 || st->markers[a->idx] != 0)
        st->errors++;
    st->registered++;
    pthread_cond_broadcast(&st->cv);
    while (st->phase < 2)
        pthread_cond_wait(&st->cv, &st->mu);
    pthread_mutex_unlock(&st->mu);
    return NULL;
}

static int case_mt_tls_cleanup_race(void)
{
    const char *name = "threads.mt_tls_cleanup_race";
    struct mt_dtor_state st;
    struct mt_dtor_arg args[4];
    pthread_t tids[4];
    struct guest_api api;
    weft_ctx *w = NULL;
    void *lib = NULL;
    int rc = 0;
    int i;
    enum { NT = 4 };

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;
    memset(&st, 0, sizeof(st));
    pthread_mutex_init(&st.mu, NULL);
    pthread_cond_init(&st.cv, NULL);
    st.api = &api;
    st.nt = NT;
    for (i = 0; i < NT; i++) {
        args[i].st = &st;
        args[i].idx = i;
        st.markers[i] = -1;
        if (pthread_create(&tids[i], NULL, mt_dtor_worker, &args[i]) != 0) {
            TEST_FAIL(name, "pthread_create failed for worker %d", i);
            rc = 1;
            st.phase = 2;
            pthread_cond_broadcast(&st.cv);
            while (--i >= 0)
                pthread_join(tids[i], NULL);
            goto done;
        }
    }
    pthread_mutex_lock(&st.mu);
    st.phase = 1;
    pthread_cond_broadcast(&st.cv);
    while (st.registered < NT)
        pthread_cond_wait(&st.cv, &st.mu);
    pthread_mutex_unlock(&st.mu);

    /* Release workers to exit while unload/cleanup tears down DSOs. */
    pthread_mutex_lock(&st.mu);
    st.phase = 2;
    pthread_cond_broadcast(&st.cv);
    pthread_mutex_unlock(&st.mu);
    if (unload_guest(w, lib, name) != 0)
        rc = 1;
    w = NULL;
    lib = NULL;
    for (i = 0; i < NT; i++)
        pthread_join(tids[i], NULL);
    if (st.errors != 0) {
        TEST_FAIL(name, "worker errors=%d", st.errors);
        rc = 1;
    }
    for (i = 0; i < NT; i++) {
        if (st.markers[i] != 0x5a5a) {
            TEST_FAIL(name, "worker %d TLS dtor marker 0x%x", i,
                      st.markers[i]);
            rc = 1;
        }
    }
done:
    pthread_cond_destroy(&st.cv);
    pthread_mutex_destroy(&st.mu);
    if (w != NULL || lib != NULL) {
        if (lib != NULL)
            weft_dlclose(w, lib);
        weft_unload(w);
    }
    return rc != 0 || weft_test_failures != 0;
}

static int case_guest_worker_cleanup(void)
{
    const char *name = "threads.guest_worker_cleanup";
    struct guest_api api;
    weft_ctx *w = NULL;
    void *lib = NULL;
    int markers[3] = {-1, -1, -1};
    int rc = 0;
    int i;

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;
    if (api.guest_spawn_detached_dtors(&markers[0], &markers[1],
                                       &markers[2], 5000) != 0) {
        TEST_FAIL(name, "failed to spawn guest pthread workers");
        rc = 1;
    } else if (unload_guest(w, lib, name) != 0) {
        rc = 1;
    } else {
        for (i = 0; i < 3; i++) {
            if (markers[i] != 0x6b6b) {
                TEST_FAIL(name, "guest worker %d TLS dtor marker 0x%x", i,
                          markers[i]);
                rc = 1;
            }
        }
    }
    return rc != 0 || weft_test_failures != 0;
}

static int case_stack_attr_boundary(void)
{
    const char *name = "threads.stack_attr_boundary";
    struct guest_api api;
    weft_ctx *w;
    void *lib;
    uint64_t got = 0;
    const uint64_t one_gib = (uint64_t)1024u * 1024u * 1024u;
    int rc = 0;

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;
    ASSERT_EQ(api.guest_pthread_attr_setstack_boundary(one_gib, &got), 0,
              name);
    ASSERT_TRUE(got == one_gib, name);
    got = 0x1234;
    ASSERT_EQ(api.guest_pthread_attr_setstack_boundary((uint64_t)INT_MAX,
                                                       &got),
              EINVAL, name);
    ASSERT_TRUE(got == 0x1234, name);
    ASSERT_EQ(api.guest_pthread_attr_setstack_boundary((uint64_t)4 << 30,
                                                       NULL),
              EINVAL, name);
    ASSERT_EQ(api.guest_pthread_attr_setstack_boundary(
                  ((uint64_t)4 << 30) + (64u << 10), NULL),
              EINVAL, name);
    ASSERT_EQ(api.guest_pthread_attr_setstacksize_rc(one_gib), 0, name);
    ASSERT_EQ(api.guest_pthread_attr_setstacksize_rc((uint64_t)INT_MAX),
              EINVAL, name);
    ASSERT_EQ(api.guest_pthread_attr_setstacksize_rc((uint64_t)4 << 30),
              EINVAL, name);
    if (unload_guest(w, lib, name) != 0)
        rc = 1;
    return rc != 0 || weft_test_failures != 0;
}

static long long host_vm_size_bytes(void)
{
    FILE *fp = fopen("/proc/self/statm", "r");
    long pages = 0;
    long ps;
    if (fp == NULL)
        return -1;
    if (fscanf(fp, "%ld", &pages) != 1)
        pages = -1;
    fclose(fp);
    if (pages < 0)
        return -1;
    ps = sysconf(_SC_PAGESIZE);
    return (long long)pages * (long long)(ps > 0 ? ps : 4096);
}

static int case_failed_create_rollback(void)
{
    const char *name = "threads.failed_create_rollback";
    struct guest_api api;
    weft_ctx *w;
    void *lib;
    struct rlimit old_lim, low_lim;
    long long vm;
    int rc = 0;
    int i;

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;
    if (getrlimit(RLIMIT_AS, &old_lim) != 0) {
        rc = 1;
        goto out;
    }
    vm = host_vm_size_bytes();
    if (vm <= 0) {
        rc = 1;
        goto out;
    }
    low_lim = old_lim;
    low_lim.rlim_cur = (rlim_t)vm + (rlim_t)(128u * 1024u * 1024u);
    if (old_lim.rlim_max != RLIM_INFINITY &&
        low_lim.rlim_cur > old_lim.rlim_max)
        low_lim.rlim_cur = old_lim.rlim_max;
    if (low_lim.rlim_cur <= (rlim_t)vm || setrlimit(RLIMIT_AS, &low_lim) != 0) {
        rc = 1;
        goto out;
    }
    for (i = 0; i < 4; i++) {
        int ran = -1;
        int create_rc = api.guest_pthread_failed_create(&ran);
        if (create_rc == 0 || ran != 0) {
            TEST_FAIL(name,
                      "forced pthread_create failure unexpectedly succeeded "
                      "(rc=%d ran=%d)", create_rc, ran);
            rc = 1;
            break;
        }
    }
    (void)setrlimit(RLIMIT_AS, &old_lim);
    ASSERT_EQ(api.guest_pthread_huge_stack(2u * 1024u * 1024u), 0, name);
out:
    if (unload_guest(w, lib, name) != 0)
        rc = 1;
    return rc != 0 || weft_test_failures != 0;
}

static int wait_test_flag(volatile int *flag, int expected, int timeout_ms)
{
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        if (__atomic_load_n(flag, __ATOMIC_ACQUIRE) == expected)
            return 0;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long long elapsed = (long long)(now.tv_sec - start.tv_sec) * 1000LL +
                            (long long)(now.tv_nsec - start.tv_nsec) / 1000000LL;
        if (elapsed >= timeout_ms)
            return -1;
        struct timespec ts = {0, 5 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
}

static int case_failed_create_guarded_rollback(void)
{
    const char *name = "threads.failed_create_guarded_rollback";
    struct guest_api api;
    weft_ctx *w;
    void *lib;
    struct rlimit old_lim, low_lim;
    long long baseline;
    int rc = 0;

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;
    if (getrlimit(RLIMIT_AS, &old_lim) != 0)
        rc = 1;
    baseline = host_vm_size_bytes();
    if (baseline <= 0)
        rc = 1;
    if (rc == 0) {
        low_lim = old_lim;
        low_lim.rlim_cur = (rlim_t)baseline + (rlim_t)(96u * 1024u * 1024u);
        if (old_lim.rlim_max != RLIM_INFINITY &&
            low_lim.rlim_cur > old_lim.rlim_max)
            low_lim.rlim_cur = old_lim.rlim_max;
        if (low_lim.rlim_cur <= (rlim_t)baseline)
            rc = 1;
    }
    for (int i = 0; i < 3 && rc == 0; ++i) {
        int ran = -1;
        if (setrlimit(RLIMIT_AS, &low_lim) != 0) {
            rc = 1;
            break;
        }
        int create_rc = api.guest_pthread_failed_create_guarded(&ran);
        (void)setrlimit(RLIMIT_AS, &old_lim);
        if (create_rc == 0 || ran != 0) {
            TEST_FAIL(name,
                      "guarded failure unexpectedly succeeded (rc=%d ran=%d)",
                      create_rc, ran);
            rc = 1;
            break;
        }
        long long after = host_vm_size_bytes();
        if (after <= 0 || after > baseline + 8LL * 1024LL * 1024LL) {
            TEST_FAIL(name, "guarded failure leaked VM (baseline=%lld after=%lld)",
                      baseline, after);
            rc = 1;
            break;
        }
    }
    (void)setrlimit(RLIMIT_AS, &old_lim);
    ASSERT_EQ(api.guest_pthread_huge_stack(2u * 1024u * 1024u), 0, name);
    if (unload_guest(w, lib, name) != 0)
        rc = 1;
    return rc != 0 || weft_test_failures != 0;
}

static int case_slow_worker_busy_dlclose(void)
{
    const char *name = "threads.slow_worker_busy_dlclose";
    struct guest_api api;
    weft_ctx *w;
    void *lib;
    volatile int started = 0, finished = 0;
    int dtor_count = 0;
    int rc = 0;

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;
    if (api.guest_spawn_slow_worker(&dtor_count, &started, &finished, 3000) != 0) {
        TEST_FAIL(name, "failed to spawn slow guest worker");
        unload_guest(w, lib, name);
        return 1;
    }
    if (wait_test_flag(&started, 1, 3000) != 0) {
        TEST_FAIL(name, "slow worker did not start");
        unload_guest(w, lib, name);
        return 1;
    }
    ASSERT_EQ(weft_dlclose(w, lib), WEFT_ERR_BUSY, name);
    ASSERT_EQ(dtor_count, 0, name);
    ASSERT_EQ(api.thread_add(20, 21), 41, name);
    if (wait_test_flag(&finished, 1, 7000) != 0 ||
        wait_test_flag(&dtor_count, 1, 3000) != 0 || dtor_count != 1) {
        TEST_FAIL(name, "worker did not finish/destruct once (finished=%d dtor=%d)",
                  finished, dtor_count);
        rc = 1;
    } else {
        struct timespec ts = {0, 20 * 1000 * 1000};
        nanosleep(&ts, NULL);
        ASSERT_EQ(weft_dlclose(w, lib), WEFT_OK, name);
        ASSERT_EQ(dtor_count, 1, name);
        ASSERT_EQ(weft_unload(w), WEFT_OK, name);
    }
    return rc != 0 || weft_test_failures != 0;
}

static int case_slow_worker_busy_unload(void)
{
    const char *name = "threads.slow_worker_busy_unload";
    struct guest_api api;
    weft_ctx *w;
    void *lib;
    volatile int started = 0, finished = 0;
    int dtor_count = 0;
    int rc = 0;

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;
    if (api.guest_spawn_slow_worker(&dtor_count, &started, &finished, 3000) != 0) {
        TEST_FAIL(name, "failed to spawn slow guest worker");
        unload_guest(w, lib, name);
        return 1;
    }
    if (wait_test_flag(&started, 1, 3000) != 0) {
        TEST_FAIL(name, "slow worker did not start");
        unload_guest(w, lib, name);
        return 1;
    }
    ASSERT_EQ(weft_unload(w), WEFT_ERR_BUSY, name);
    ASSERT_EQ(dtor_count, 0, name);
    /* Context must remain valid/usable after BUSY rollback. */
    ASSERT_EQ(api.thread_add(20, 22), 42, name);
    if (wait_test_flag(&finished, 1, 7000) != 0 ||
        wait_test_flag(&dtor_count, 1, 3000) != 0 || dtor_count != 1) {
        TEST_FAIL(name, "worker did not finish/destruct once (finished=%d dtor=%d)",
                  finished, dtor_count);
        rc = 1;
    } else {
        struct timespec ts = {0, 20 * 1000 * 1000};
        nanosleep(&ts, NULL);
        ASSERT_EQ(weft_unload(w), WEFT_OK, name);
        ASSERT_EQ(dtor_count, 1, name);
    }
    return rc != 0 || weft_test_failures != 0;
}

static int case_dlopen_refcount_nodelete_tls(void)
{
    const char *name = "threads.dlopen_refcount_nodelete_tls";
    struct guest_api api;
    weft_ctx *w;
    void *lib;
    void *lib2;
    int marker = -1;
    int rc = 0;

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;
    lib2 = weft_dlopen(w, g_guest_path, RTLD_NOW);
    if (!lib2) {
        TEST_FAIL(name, "second dlopen failed");
        unload_guest(w, lib, name);
        return 1;
    }
    ASSERT_EQ(api.guest_register_tls_dtor(&marker), 0, name);
    ASSERT_EQ(marker, 0, name);
    ASSERT_EQ(weft_dlclose(w, lib2), WEFT_OK, name);
    ASSERT_EQ(marker, 0, name);
    ASSERT_EQ(api.thread_add(1, 2), 3, name);
    ASSERT_EQ(weft_dlclose(w, lib), WEFT_OK, name);
    ASSERT_EQ(marker, 0x5a5a, name);
    ASSERT_EQ(weft_unload(w), WEFT_OK, name);

    /* NODELETE path: public dlclose must not execute TLS dtor early; unload
     * must execute it exactly once before unmapping. */
    w = weft_load(NULL);
    if (!w)
        return 1;
    void *hn = weft_dlopen(w, g_guest_path, RTLD_NOW | RTLD_NODELETE);
    if (!hn) {
        TEST_FAIL(name, "NODELETE dlopen failed");
        weft_unload(w);
        return 1;
    }
    void *p = weft_dlsym_with_signature(w, hn, "guest_register_tls_dtor", "iFp");
    if (!p) {
        TEST_FAIL(name, "dlsym failed");
        weft_dlclose(w, hn);
        weft_unload(w);
        return 1;
    }
    int (*dtor_reg)(int *) = NULL;
    memcpy(&dtor_reg, &p, sizeof(dtor_reg));
    marker = -1;
    ASSERT_EQ(dtor_reg(&marker), 0, name);
    ASSERT_EQ(marker, 0, name);
    ASSERT_EQ(weft_dlclose(w, hn), WEFT_OK, name);
    ASSERT_EQ(marker, 0, name);
    ASSERT_EQ(weft_unload(w), WEFT_OK, name);
    ASSERT_EQ(marker, 0x5a5a, name);
    return rc != 0 || weft_test_failures != 0;
}

struct active_stub_arg {
    struct guest_api *api;
    volatile int *started;
    int ret;
    int rc;
};

static void *active_stub_worker(void *opaque)
{
    struct active_stub_arg *a = (struct active_stub_arg *)opaque;
    a->ret = a->api->guest_sleep_with_start(3000, a->started);
    a->rc = 0;
    return NULL;
}

static int case_active_call_busy_dlclose(void)
{
    const char *name = "threads.active_call_busy_dlclose";
    struct guest_api api;
    weft_ctx *w;
    void *lib;
    volatile int started = 0;
    struct active_stub_arg a;
    pthread_t tid;
    int rc = 0;

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;
    memset(&a, 0, sizeof(a));
    a.api = &api;
    a.started = &started;
    if (pthread_create(&tid, NULL, active_stub_worker, &a) != 0) {
        TEST_FAIL(name, "failed to start active guest call");
        unload_guest(w, lib, name);
        return 1;
    }
    if (wait_test_flag(&started, 1, 3000) != 0) {
        TEST_FAIL(name, "active guest call did not start");
        pthread_cancel(tid);
        pthread_join(tid, NULL);
        return 1;
    }
    ASSERT_EQ(weft_dlclose(w, lib), WEFT_ERR_BUSY, name);
    ASSERT_EQ(api.thread_add(20, 1), 21, name);
    pthread_join(tid, NULL);
    ASSERT_EQ(a.ret, 321, name);
    {
        struct timespec ts = {0, 20 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    ASSERT_EQ(weft_dlclose(w, lib), WEFT_OK, name);
    ASSERT_EQ(weft_unload(w), WEFT_OK, name);
    return rc != 0 || weft_test_failures != 0;
}

static int case_active_call_busy_unload(void)
{
    const char *name = "threads.active_call_busy_unload";
    struct guest_api api;
    weft_ctx *w;
    void *lib;
    volatile int started = 0;
    struct active_stub_arg a;
    pthread_t tid;
    int rc = 0;

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;
    memset(&a, 0, sizeof(a));
    a.api = &api;
    a.started = &started;
    if (pthread_create(&tid, NULL, active_stub_worker, &a) != 0) {
        TEST_FAIL(name, "failed to start active guest call");
        unload_guest(w, lib, name);
        return 1;
    }
    if (wait_test_flag(&started, 1, 3000) != 0) {
        TEST_FAIL(name, "active guest call did not start");
        pthread_cancel(tid);
        pthread_join(tid, NULL);
        return 1;
    }
    ASSERT_EQ(weft_unload(w), WEFT_ERR_BUSY, name);
    pthread_join(tid, NULL);
    ASSERT_EQ(a.ret, 321, name);
    {
        struct timespec ts = {0, 20 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    ASSERT_EQ(weft_unload(w), WEFT_OK, name);
    return rc != 0 || weft_test_failures != 0;
}

static int case_fini_tls_cleanup(void)
{
    const char *name = "threads.fini_tls_cleanup";
    struct guest_api api;
    weft_ctx *w;
    void *lib;
    int marker = -1;
    int rc = 0;

    /* explicit weft_dlclose path (fini registers TLS dtor, must run before unmap) */
    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;
    ASSERT_EQ(api.guest_register_tls_dtor_in_fini(&marker), 0, name);
    ASSERT_EQ(marker, 0, name);
    ASSERT_EQ(weft_dlclose(w, lib), WEFT_OK, name);
    ASSERT_EQ(marker, 1, name);
    ASSERT_EQ(weft_unload(w), WEFT_OK, name);
    ASSERT_EQ(marker, 1, name);

    /* public weft_unload path closes handles during loader teardown */
    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;
    marker = -1;
    ASSERT_EQ(api.guest_register_tls_dtor_in_fini(&marker), 0, name);
    ASSERT_EQ(marker, 0, name);
    ASSERT_EQ(weft_unload(w), WEFT_OK, name);
    ASSERT_EQ(marker, 1, name);
    return rc != 0 || weft_test_failures != 0;
}

/* ------------------------------------------------------------------ */
/* Frame-aware reservation: host callbacks / nested engine calls from   */
/* active guest frames and fini/TLS dtors must complete; loader APIs on */
/* another handle must not deadlock against callback execution.         */
/* ------------------------------------------------------------------ */

static pthread_mutex_t g_cb_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cb_cv = PTHREAD_COND_INITIALIZER;
static int g_cb_entered = 0;
static int g_cb_release = 0;
static int g_cb_block_mode = 0;
static int g_cb_count = 0;
static int g_cb_last_arg = -1;
static int g_cb_last_ret = -1;
static int (*g_nested_add)(int, int) = NULL;
static int g_nested_ret = -1;
static int g_nested_calls = 0;
static int g_cb_do_loader = 0;
static weft_ctx *g_cb_loader_ctx = NULL;
static const char *g_cb_loader_path = NULL;
static int g_cb_other_ok = 0;
static void *g_cb_opened_handle = NULL;
static int g_cb_do_reentrant_close = 0;
static void *g_cb_reentrant_close_handle = NULL;
static int g_cb_reentrant_close_rc = -999;

static pthread_mutex_t g_slow_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_slow_cv = PTHREAD_COND_INITIALIZER;
static int g_slow_block_mode = 0;
static int g_slow_entered = 0;
static int g_slow_release = 0;
static int g_slow_count = 0;

static int slow_init_host_cb(int x)
{
    if (g_slow_block_mode) {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += 2;
        pthread_mutex_lock(&g_slow_mu);
        g_slow_entered = 1;
        pthread_cond_broadcast(&g_slow_cv);
        while (!g_slow_release) {
            if (pthread_cond_timedwait(&g_slow_cv, &g_slow_mu, &deadline) ==
                ETIMEDOUT)
                break;
        }
        pthread_mutex_unlock(&g_slow_mu);
    }
    g_slow_count++;
    return x + 1;
}

static void reset_slow_state(void)
{
    pthread_mutex_lock(&g_slow_mu);
    g_slow_block_mode = 0;
    g_slow_entered = 0;
    g_slow_release = 0;
    g_slow_count = 0;
    pthread_mutex_unlock(&g_slow_mu);
}

static int host_probe_cb(int x)
{
    if (g_cb_do_reentrant_close && g_cb_loader_ctx &&
        g_cb_reentrant_close_handle) {
        void *rh = g_cb_reentrant_close_handle;
        g_cb_reentrant_close_handle = NULL;
        g_cb_reentrant_close_rc = weft_dlclose(g_cb_loader_ctx, rh);
    }
    if (g_cb_block_mode) {
        pthread_mutex_lock(&g_cb_mu);
        g_cb_entered = 1;
        pthread_cond_broadcast(&g_cb_cv);
        while (!g_cb_release)
            pthread_cond_wait(&g_cb_cv, &g_cb_mu);
        pthread_mutex_unlock(&g_cb_mu);
    }
    g_cb_count++;
    g_cb_last_arg = x;
    if (g_cb_do_loader && g_cb_loader_ctx && g_cb_loader_path) {
        void *h = weft_dlopen(g_cb_loader_ctx, g_cb_loader_path, RTLD_NOW);
        if (h != NULL) {
            void *p = weft_dlsym(g_cb_loader_ctx, h, "thread_add");
            if (p != NULL) {
                g_cb_other_ok = 1;
                g_cb_opened_handle = h;
            } else {
                weft_dlclose(g_cb_loader_ctx, h);
            }
        }
    }
    if (g_nested_add != NULL) {
        g_nested_ret = g_nested_add(3, 4);
        g_nested_calls++;
    }
    g_cb_last_ret = x + 1;
    return g_cb_last_ret;
}

static void reset_cb_state(void)
{
    pthread_mutex_lock(&g_cb_mu);
    g_cb_entered = 0;
    g_cb_release = 0;
    g_cb_block_mode = 0;
    g_cb_count = 0;
    g_cb_last_arg = -1;
    g_cb_last_ret = -1;
    g_nested_add = NULL;
    g_nested_ret = -1;
    g_nested_calls = 0;
    g_cb_do_loader = 0;
    g_cb_loader_ctx = NULL;
    g_cb_loader_path = NULL;
    g_cb_other_ok = 0;
    g_cb_opened_handle = NULL;
    g_cb_do_reentrant_close = 0;
    g_cb_reentrant_close_handle = NULL;
    g_cb_reentrant_close_rc = -999;
    pthread_mutex_unlock(&g_cb_mu);
}

struct probe_cb_arg {
    int (*fn)(int, volatile int *);
    volatile int *started;
    int ret;
};

static void *probe_cb_worker(void *opaque)
{
    struct probe_cb_arg *a = (struct probe_cb_arg *)opaque;
    a->ret = a->fn(500, a->started);
    return NULL;
}

static int case_active_call_host_cb_busy_dlclose(void)
{
    const char *name = "threads.active_call_host_cb_busy_dlclose";
    weft_ctx *w;
    void *other = NULL, *target = NULL;
    void *p_nested = NULL, *p_sleep = NULL;
    pthread_t tid;
    volatile int started = 0;
    struct probe_cb_arg arg;
    int (*nested_add)(int, int) = NULL;
    int (*sleep_fn)(int, volatile int *) = NULL;
    int rc = 0;

    if (!g_guest_cb_path) {
        TEST_FAIL(name, "WEFT_THREADS_GUEST_CB_SO missing");
        return 1;
    }
    reset_cb_state();
    w = weft_load(NULL);
    if (!w)
        return 1;
    if (weft_register_hostfunc(w, (const void *)host_probe_cb,
                               "probe_host_cb", "iFi") != WEFT_OK) {
        TEST_FAIL(name, "register_hostfunc failed");
        weft_unload(w);
        return 1;
    }
    other = weft_dlopen(w, g_guest_path, RTLD_NOW);
    if (!other) {
        TEST_FAIL(name, "dlopen other guest failed");
        weft_unload(w);
        return 1;
    }
    p_nested = weft_dlsym_with_signature(w, other, "thread_add", "iFii");
    if (!p_nested) {
        TEST_FAIL(name, "dlsym other add failed");
        weft_unload(w);
        return 1;
    }
    memcpy(&nested_add, &p_nested, sizeof(nested_add));
    g_nested_add = nested_add;
    g_cb_do_loader = 1;
    g_cb_loader_ctx = w;
    g_cb_loader_path = g_guest_path;
    target = weft_dlopen(w, g_guest_cb_path, RTLD_NOW);
    if (!target) {
        TEST_FAIL(name, "dlopen callback guest failed: %s",
                  weft_dlerror(w) ? weft_dlerror(w) : "(null)");
        weft_unload(w);
        return 1;
    }
    p_sleep = weft_dlsym_with_signature(w, target,
                                        "guest_sleep_then_host_cb", "iFip");
    if (!p_sleep) {
        TEST_FAIL(name, "dlsym guest_sleep_then_host_cb failed");
        weft_unload(w);
        return 1;
    }
    memcpy(&sleep_fn, &p_sleep, sizeof(sleep_fn));
    memset(&arg, 0, sizeof(arg));
    arg.fn = sleep_fn;
    arg.started = &started;
    if (pthread_create(&tid, NULL, probe_cb_worker, &arg) != 0) {
        TEST_FAIL(name, "pthread_create failed");
        weft_unload(w);
        return 1;
    }
    if (wait_test_flag(&started, 1, 3000) != 0) {
        TEST_FAIL(name, "active callback guest did not start");
        pthread_cancel(tid);
        pthread_join(tid, NULL);
        weft_unload(w);
        return 1;
    }
    /* dlclose must wait active guest call; its host callback and nested guest
     * call must complete during reservation instead of being rejected. */
    ASSERT_EQ(weft_dlclose(w, target), WEFT_OK, name);
    pthread_join(tid, NULL);
    ASSERT_EQ(arg.ret, 8, name);
    ASSERT_EQ(g_cb_count, 1, name);
    ASSERT_EQ(g_cb_last_arg, 7, name);
    ASSERT_EQ(g_cb_last_ret, 8, name);
    ASSERT_EQ(g_nested_calls, 1, name);
    ASSERT_EQ(g_nested_ret, 7, name);
    ASSERT_EQ(g_cb_other_ok, 1, name);
    if (g_cb_opened_handle != NULL) {
        ASSERT_EQ(weft_dlclose(w, g_cb_opened_handle), WEFT_OK, name);
        g_cb_opened_handle = NULL;
    }
    ASSERT_EQ(weft_unload(w), WEFT_OK, name);
    return rc != 0 || weft_test_failures != 0;
}

static int run_fini_tls_host_cb_phase(const char *name, int use_tls,
                                      int via_dlclose)
{
    weft_ctx *w;
    void *h;
    void *p_reg = NULL;
    int (*reg_fn)(int *) = NULL;
    int marker = -1;
    int rc = 0;

    reset_cb_state();
    w = weft_load(NULL);
    if (!w)
        return 1;
    if (weft_register_hostfunc(w, (const void *)host_probe_cb,
                               "probe_host_cb", "iFi") != WEFT_OK) {
        weft_unload(w);
        return 1;
    }
    h = weft_dlopen(w, g_guest_cb_path, RTLD_NOW);
    if (!h) {
        weft_unload(w);
        return 1;
    }
    p_reg = weft_dlsym_with_signature(
        w, h, use_tls ? "guest_register_tls_host_cb"
                      : "guest_register_fini_host_cb",
        "iFp");
    if (!p_reg) {
        weft_unload(w);
        return 1;
    }
    memcpy(&reg_fn, &p_reg, sizeof(reg_fn));
    ASSERT_EQ(reg_fn(&marker), 0, name);
    ASSERT_EQ(marker, 0, name);
    if (via_dlclose)
        ASSERT_EQ(weft_dlclose(w, h), WEFT_OK, name);
    ASSERT_EQ(weft_unload(w), WEFT_OK, name);
    ASSERT_EQ(marker, 6, name);
    ASSERT_EQ(g_cb_count, 1, name);
    ASSERT_EQ(g_cb_last_arg, 5, name);
    return rc != 0 || weft_test_failures != 0;
}

static int case_fini_tls_host_cb(void)
{
    const char *name = "threads.fini_tls_host_cb";
    int rc = 0;
    if (!g_guest_cb_path) {
        TEST_FAIL(name, "WEFT_THREADS_GUEST_CB_SO missing");
        return 1;
    }
    if (run_fini_tls_host_cb_phase(name, 0, 1) != 0)
        rc = 1;
    if (run_fini_tls_host_cb_phase(name, 0, 0) != 0)
        rc = 1;
    if (run_fini_tls_host_cb_phase(name, 1, 1) != 0)
        rc = 1;
    if (run_fini_tls_host_cb_phase(name, 1, 0) != 0)
        rc = 1;
    return rc != 0 || weft_test_failures != 0;
}

struct loader_sync_arg {
    weft_ctx *w;
    void *other_handle;
    int ok;
};

static void *loader_sync_worker(void *opaque)
{
    struct loader_sync_arg *a = (struct loader_sync_arg *)opaque;
    pthread_mutex_lock(&g_cb_mu);
    while (!g_cb_entered)
        pthread_cond_wait(&g_cb_cv, &g_cb_mu);
    pthread_mutex_unlock(&g_cb_mu);
    /* Must not deadlock on engine op_lock/lib-loader lock held by callback. */
    void *p = weft_dlsym_with_signature(a->w, a->other_handle,
                                        "thread_add", "iFii");
    a->ok = (p != NULL);
    pthread_mutex_lock(&g_cb_mu);
    g_cb_release = 1;
    pthread_cond_broadcast(&g_cb_cv);
    pthread_mutex_unlock(&g_cb_mu);
    return NULL;
}

static int run_loader_lock_sync_phase(const char *name, int use_tls)
{
    weft_ctx *w;
    void *other = NULL, *target = NULL, *p_reg = NULL;
    int (*reg_fn)(int *) = NULL;
    int marker = -1;
    pthread_t tid;
    struct loader_sync_arg sa;
    int rc = 0;

    reset_cb_state();
    g_cb_block_mode = 1;
    w = weft_load(NULL);
    if (!w)
        return 1;
    if (weft_register_hostfunc(w, (const void *)host_probe_cb,
                               "probe_host_cb", "iFi") != WEFT_OK) {
        weft_unload(w);
        return 1;
    }
    other = weft_dlopen(w, g_guest_path, RTLD_NOW);
    target = weft_dlopen(w, g_guest_cb_path, RTLD_NOW);
    if (!other || !target) {
        TEST_FAIL(name, "dlopen failed for loader sync phase");
        weft_unload(w);
        return 1;
    }
    p_reg = weft_dlsym_with_signature(
        w, target, use_tls ? "guest_register_tls_host_cb"
                           : "guest_register_fini_host_cb",
        "iFp");
    if (!p_reg) {
        weft_unload(w);
        return 1;
    }
    memcpy(&reg_fn, &p_reg, sizeof(reg_fn));
    ASSERT_EQ(reg_fn(&marker), 0, name);
    memset(&sa, 0, sizeof(sa));
    sa.w = w;
    sa.other_handle = other;
    if (pthread_create(&tid, NULL, loader_sync_worker, &sa) != 0) {
        TEST_FAIL(name, "pthread_create failed");
        weft_unload(w);
        return 1;
    }
    ASSERT_EQ(weft_dlclose(w, target), WEFT_OK, name);
    pthread_join(tid, NULL);
    ASSERT_TRUE(sa.ok, name);
    ASSERT_EQ(g_cb_count, 1, name);
    ASSERT_EQ(g_cb_last_ret, 6, name);
    ASSERT_EQ(marker, 6, name);
    ASSERT_EQ(weft_unload(w), WEFT_OK, name);
    return rc != 0 || weft_test_failures != 0;
}

static int case_callback_loader_lock_sync(void)
{
    const char *name = "threads.callback_loader_lock_sync";
    int rc = 0;
    if (!g_guest_cb_path) {
        TEST_FAIL(name, "WEFT_THREADS_GUEST_CB_SO missing");
        return 1;
    }
    if (run_loader_lock_sync_phase(name, 0) != 0)
        rc = 1; /* fini dtor callback */
    if (run_loader_lock_sync_phase(name, 1) != 0)
        rc = 1; /* TLS dtor callback */
    return rc != 0 || weft_test_failures != 0;
}

/* Fini/TLS host callback blocks while a helper thread probes the unloading
 * target path (dlopen + RTLD_DEFAULT resolution must fail closed) and an
 * unrelated handle/path (must still succeed without loader-lock deadlock). */
struct target_isolation_arg {
    weft_ctx *w;
    const char *target_path;
    const char *other_path;
    void *other_handle;
    int target_open_rejected;
    int target_sym_rejected;
    int other_sym_ok;
    int other_open_ok;
    void *other_open_handle;
};

static void target_isolation_release(void)
{
    pthread_mutex_lock(&g_cb_mu);
    g_cb_release = 1;
    pthread_cond_broadcast(&g_cb_cv);
    pthread_mutex_unlock(&g_cb_mu);
}

static void *target_isolation_worker(void *opaque)
{
    struct target_isolation_arg *a = (struct target_isolation_arg *)opaque;
    void *h;
    void *p;

    pthread_mutex_lock(&g_cb_mu);
    while (!g_cb_entered)
        pthread_cond_wait(&g_cb_cv, &g_cb_mu);
    pthread_mutex_unlock(&g_cb_mu);

    h = weft_dlopen(a->w, a->target_path, RTLD_NOW);
    a->target_open_rejected = (h == NULL);
    if (h != NULL) {
        (void)weft_dlclose(a->w, h);
    }
    p = weft_dlsym_with_signature(a->w, RTLD_DEFAULT, "target_fn", "iFi");
    a->target_sym_rejected = (p == NULL);

    p = weft_dlsym_with_signature(a->w, a->other_handle, "thread_add",
                                  "iFii");
    a->other_sym_ok = (p != NULL);
    h = weft_dlopen(a->w, a->other_path, RTLD_NOW);
    a->other_open_ok = (h != NULL);
    a->other_open_handle = h;

    target_isolation_release();
    return NULL;
}

static int run_target_isolation_phase(const char *name, int use_tls)
{
    weft_ctx *w;
    void *other = NULL, *target = NULL, *p_reg = NULL;
    void *p_fn = NULL;
    int (*reg_fn)(int *) = NULL;
    int (*target_fn)(int) = NULL;
    int marker = -1;
    pthread_t tid;
    struct target_isolation_arg a;
    int rc = 0;

    reset_cb_state();
    g_cb_block_mode = 1;
    w = weft_load(NULL);
    if (!w)
        return 1;
    if (weft_register_hostfunc(w, (const void *)host_probe_cb,
                               "probe_host_cb", "iFi") != WEFT_OK) {
        weft_unload(w);
        return 1;
    }
    other = weft_dlopen(w, g_guest_path, RTLD_NOW);
    target = weft_dlopen(w, g_guest_cb_path, RTLD_NOW | RTLD_GLOBAL);
    if (!other || !target) {
        TEST_FAIL(name, "dlopen failed for target isolation phase");
        weft_unload(w);
        return 1;
    }
    p_reg = weft_dlsym_with_signature(
        w, target, use_tls ? "guest_register_tls_host_cb"
                           : "guest_register_fini_host_cb",
        "iFp");
    if (!p_reg) {
        weft_unload(w);
        return 1;
    }
    memcpy(&reg_fn, &p_reg, sizeof(reg_fn));
    ASSERT_EQ(reg_fn(&marker), 0, name);
    memset(&a, 0, sizeof(a));
    a.w = w;
    a.target_path = g_guest_cb_path;
    a.other_path = g_guest_path;
    a.other_handle = other;
    if (pthread_create(&tid, NULL, target_isolation_worker, &a) != 0) {
        TEST_FAIL(name, "pthread_create failed");
        target_isolation_release();
        weft_unload(w);
        return 1;
    }
    ASSERT_EQ(weft_dlclose(w, target), WEFT_OK, name);
    pthread_join(tid, NULL);
    ASSERT_TRUE(a.target_open_rejected, name);
    ASSERT_TRUE(a.target_sym_rejected, name);
    ASSERT_TRUE(a.other_sym_ok, name);
    ASSERT_TRUE(a.other_open_ok, name);
    ASSERT_EQ(g_cb_count, 1, name);
    ASSERT_EQ(g_cb_last_ret, 6, name);
    ASSERT_EQ(marker, 6, name);
    if (a.other_open_handle != NULL)
        ASSERT_EQ(weft_dlclose(w, a.other_open_handle), WEFT_OK, name);

    /* After the unload commits the same path can be loaded afresh and used. */
    void *fresh = weft_dlopen(w, g_guest_cb_path, RTLD_NOW);
    ASSERT_NOT_NULL(fresh, name);
    if (fresh != NULL) {
        p_fn = weft_dlsym_with_signature(w, fresh, "target_fn", "iFi");
        ASSERT_NOT_NULL(p_fn, name);
        if (p_fn != NULL) {
            memcpy(&target_fn, &p_fn, sizeof(target_fn));
            ASSERT_EQ(target_fn(5), 15, name);
        }
        ASSERT_EQ(weft_dlclose(w, fresh), WEFT_OK, name);
    }
    ASSERT_EQ(weft_unload(w), WEFT_OK, name);
    return rc != 0 || weft_test_failures != 0;
}

static int case_target_unloading_isolation(void)
{
    const char *name = "threads.target_unloading_isolation";
    int rc = 0;
    if (!g_guest_cb_path) {
        TEST_FAIL(name, "WEFT_THREADS_GUEST_CB_SO missing");
        return 1;
    }
    if (run_target_isolation_phase(name, 0) != 0)
        rc = 1;
    if (run_target_isolation_phase(name, 1) != 0)
        rc = 1;
    return rc != 0 || weft_test_failures != 0;
}

static int case_global_stub_unload_lifetime(void)
{
    const char *name = "threads.global_stub_unload_lifetime";
    weft_ctx *w;
    void *other = NULL, *target = NULL;
    void *stub = NULL;
    int (*target_fn)(int) = NULL;
    int (*other_add)(int, int) = NULL;
    int rc = 0;

    if (!g_guest_cb_path) {
        TEST_FAIL(name, "WEFT_THREADS_GUEST_CB_SO missing");
        return 1;
    }
    reset_cb_state();
    w = weft_load(NULL);
    if (!w)
        return 1;
    if (weft_register_hostfunc(w, (const void *)host_probe_cb,
                               "probe_host_cb", "iFi") != WEFT_OK) {
        weft_unload(w);
        return 1;
    }
    other = weft_dlopen(w, g_guest_path, RTLD_NOW);
    target = weft_dlopen(w, g_guest_cb_path, RTLD_NOW | RTLD_GLOBAL);
    if (!other || !target) {
        TEST_FAIL(name, "dlopen failed");
        weft_unload(w);
        return 1;
    }
    stub = weft_dlsym_with_signature(w, RTLD_DEFAULT, "target_fn", "iFi");
    ASSERT_NOT_NULL(stub, name);
    if (stub != NULL) {
        memcpy(&target_fn, &stub, sizeof(target_fn));
        ASSERT_EQ(target_fn(5), 15, name);
    }
    ASSERT_EQ(weft_dlclose(w, target), WEFT_OK, name);
    if (target_fn != NULL)
        ASSERT_TRUE(target_fn(5) != 15, name);
    ASSERT_NULL(weft_dlsym(w, RTLD_DEFAULT, "target_fn"), name);
    stub = weft_dlsym_with_signature(w, other, "thread_add", "iFii");
    ASSERT_NOT_NULL(stub, name);
    if (stub != NULL) {
        memcpy(&other_add, &stub, sizeof(other_add));
        ASSERT_EQ(other_add(4, 5), 9, name);
    }
    target = weft_dlopen(w, g_guest_cb_path, RTLD_NOW);
    ASSERT_NOT_NULL(target, name);
    if (target != NULL) {
        stub = weft_dlsym_with_signature(w, target, "target_fn", "iFi");
        ASSERT_NOT_NULL(stub, name);
        if (stub != NULL) {
            memcpy(&target_fn, &stub, sizeof(target_fn));
            ASSERT_EQ(target_fn(7), 17, name);
        }
        ASSERT_EQ(weft_dlclose(w, target), WEFT_OK, name);
    }
    ASSERT_EQ(weft_unload(w), WEFT_OK, name);
    return rc != 0 || weft_test_failures != 0;
}

struct close_call_arg {
    weft_ctx *w;
    void *handle;
    int rc;
};

static void *close_call_worker(void *opaque)
{
    struct close_call_arg *a = (struct close_call_arg *)opaque;
    a->rc = weft_dlclose(a->w, a->handle);
    return NULL;
}

static int case_committing_nonfinal_busy_retry(void)
{
    const char *name = "threads.committing_nonfinal_busy_retry";
    weft_ctx *w;
    void *target_a = NULL, *b1 = NULL, *b2 = NULL;
    void *p_reg = NULL, *stub_b = NULL;
    int (*reg_fn)(int *) = NULL;
    int (*b_add)(int, int) = NULL;
    int marker = -1;
    pthread_t tid;
    struct close_call_arg ca;
    int rc = 0;

    if (!g_guest_cb_path) {
        TEST_FAIL(name, "WEFT_THREADS_GUEST_CB_SO missing");
        return 1;
    }
    reset_cb_state();
    g_cb_block_mode = 1;
    w = weft_load(NULL);
    if (!w)
        return 1;
    if (weft_register_hostfunc(w, (const void *)host_probe_cb,
                               "probe_host_cb", "iFi") != WEFT_OK) {
        target_isolation_release();
        weft_unload(w);
        return 1;
    }
    target_a = weft_dlopen(w, g_guest_cb_path, RTLD_NOW);
    if (!target_a) {
        TEST_FAIL(name, "dlopen target A failed");
        target_isolation_release();
        weft_unload(w);
        return 1;
    }
    p_reg = weft_dlsym_with_signature(w, target_a,
                                      "guest_register_fini_host_cb", "iFp");
    if (!p_reg) {
        TEST_FAIL(name, "dlsym register failed");
        target_isolation_release();
        weft_unload(w);
        return 1;
    }
    memcpy(&reg_fn, &p_reg, sizeof(reg_fn));
    ASSERT_EQ(reg_fn(&marker), 0, name);
    b1 = weft_dlopen(w, g_guest_path, RTLD_NOW);
    b2 = weft_dlopen(w, g_guest_path, RTLD_NOW);
    if (!b1 || !b2 || b1 != b2) {
        TEST_FAIL(name, "dlopen B refcount setup failed");
        target_isolation_release();
        weft_unload(w);
        return 1;
    }
    stub_b = weft_dlsym_with_signature(w, b1, "thread_add", "iFii");
    ASSERT_NOT_NULL(stub_b, name);
    if (stub_b != NULL) {
        memcpy(&b_add, &stub_b, sizeof(b_add));
        ASSERT_EQ(b_add(4, 5), 9, name);
    }
    g_cb_do_reentrant_close = 1;
    g_cb_loader_ctx = w;
    g_cb_reentrant_close_handle = b1;
    g_cb_reentrant_close_rc = -999;
    memset(&ca, 0, sizeof(ca));
    ca.w = w;
    ca.handle = target_a;
    if (pthread_create(&tid, NULL, close_call_worker, &ca) != 0) {
        TEST_FAIL(name, "pthread_create A close failed");
        target_isolation_release();
        weft_unload(w);
        return 1;
    }
    if (wait_test_flag(&g_cb_entered, 1, 3000) != 0) {
        TEST_FAIL(name, "A fini callback did not enter");
        target_isolation_release();
        pthread_join(tid, NULL);
        weft_unload(w);
        return 1;
    }
    /* B is a non-final close (nelfs==0) while A is committing: preflight
     * must return BUSY before tombstoning B's stub or altering refcounts. */
    ASSERT_EQ(weft_dlclose(w, b1), WEFT_ERR_BUSY, name);
    if (b_add != NULL)
        ASSERT_EQ(b_add(10, 20), 30, name);
    target_isolation_release();
    pthread_join(tid, NULL);
    ASSERT_EQ(ca.rc, WEFT_OK, name);
    ASSERT_EQ(marker, 6, name);
    ASSERT_EQ(g_cb_reentrant_close_rc, WEFT_ERR_BUSY, name);
    if (b_add != NULL)
        ASSERT_EQ(b_add(1, 2), 3, name);
    ASSERT_EQ(weft_dlclose(w, b1), WEFT_OK, name);
    if (b_add != NULL)
        ASSERT_EQ(b_add(5, 6), 11, name);
    ASSERT_EQ(weft_dlclose(w, b1), WEFT_OK, name);
    if (b_add != NULL)
        ASSERT_TRUE(b_add(5, 6) != 11, name);
    ASSERT_EQ(weft_unload(w), WEFT_OK, name);
    return rc != 0 || weft_test_failures != 0;
}

struct unload_call_arg {
    weft_ctx *w;
    int rc;
};

static void *unload_call_worker(void *opaque)
{
    struct unload_call_arg *a = (struct unload_call_arg *)opaque;
    a->rc = weft_unload(a->w);
    return NULL;
}

static int case_unload_commit_no_late_busy(void)
{
    const char *name = "threads.unload_commit_no_late_busy";
    weft_ctx *w, *w2;
    void *other = NULL, *target = NULL, *p_reg = NULL, *stub = NULL;
    int (*reg_fn)(int *) = NULL;
    int (*other_add)(int, int) = NULL;
    int marker = -1;
    pthread_t tid;
    struct unload_call_arg ua;
    int rc = 0;

    if (!g_guest_cb_path) {
        TEST_FAIL(name, "WEFT_THREADS_GUEST_CB_SO missing");
        return 1;
    }
    reset_cb_state();
    g_cb_block_mode = 1;
    w = weft_load(NULL);
    if (!w)
        return 1;
    if (weft_register_hostfunc(w, (const void *)host_probe_cb,
                               "probe_host_cb", "iFi") != WEFT_OK) {
        target_isolation_release();
        weft_unload(w);
        return 1;
    }
    other = weft_dlopen(w, g_guest_path, RTLD_NOW);
    target = weft_dlopen(w, g_guest_cb_path, RTLD_NOW);
    if (!other || !target) {
        TEST_FAIL(name, "dlopen failed");
        target_isolation_release();
        weft_unload(w);
        return 1;
    }
    p_reg = weft_dlsym_with_signature(w, target,
                                      "guest_register_fini_host_cb", "iFp");
    if (!p_reg) {
        target_isolation_release();
        weft_unload(w);
        return 1;
    }
    memcpy(&reg_fn, &p_reg, sizeof(reg_fn));
    ASSERT_EQ(reg_fn(&marker), 0, name);
    stub = weft_dlsym_with_signature(w, other, "thread_add", "iFii");
    ASSERT_NOT_NULL(stub, name);
    if (stub != NULL) {
        memcpy(&other_add, &stub, sizeof(other_add));
        ASSERT_EQ(other_add(2, 3), 5, name);
    }
    memset(&ua, 0, sizeof(ua));
    ua.w = w;
    ua.rc = -999;
    if (pthread_create(&tid, NULL, unload_call_worker, &ua) != 0) {
        TEST_FAIL(name, "pthread_create unload failed");
        target_isolation_release();
        weft_unload(w);
        return 1;
    }
    if (wait_test_flag(&g_cb_entered, 1, 3000) != 0) {
        TEST_FAIL(name, "unload fini callback did not enter");
        target_isolation_release();
        pthread_join(tid, NULL);
        return 1;
    }
    /* While cleanup is committing, new root APIs/stubs are gated and must not
     * resurrect work or leave the engine half-unloaded. */
    ASSERT_NULL(weft_dlopen(w, g_guest_path, RTLD_NOW), name);
    ASSERT_NULL(weft_dlsym_with_signature(w, other, "thread_add", "iFii"),
                name);
    if (other_add != NULL)
        ASSERT_TRUE(other_add(2, 3) != 5, name);
    target_isolation_release();
    pthread_join(tid, NULL);
    ASSERT_EQ(ua.rc, WEFT_OK, name);
    ASSERT_EQ(marker, 6, name);
    ASSERT_EQ(g_cb_count, 1, name);

    /* Commit completed cleanly: reload must succeed with no leaked engine. */
    w2 = weft_load(NULL);
    ASSERT_NOT_NULL(w2, name);
    if (w2 != NULL) {
        void *h2 = weft_dlopen(w2, g_guest_path, RTLD_NOW);
        ASSERT_NOT_NULL(h2, name);
        if (h2 != NULL) {
            void *s2 = weft_dlsym_with_signature(w2, h2, "thread_add", "iFii");
            ASSERT_NOT_NULL(s2, name);
            if (s2 != NULL) {
                int (*add2)(int, int) = NULL;
                memcpy(&add2, &s2, sizeof(add2));
                ASSERT_EQ(add2(6, 7), 13, name);
            }
            ASSERT_EQ(weft_dlclose(w2, h2), WEFT_OK, name);
        }
        ASSERT_EQ(weft_unload(w2), WEFT_OK, name);
    }
    return rc != 0 || weft_test_failures != 0;
}

static int case_dlclose_unrelated_dlopen_gated(void)
{
    const char *name = "threads.dlclose_unrelated_dlopen_gated";
    weft_ctx *w;
    void *target = NULL, *p_sleep = NULL, *slow_h = NULL;
    void *p_probe = NULL;
    int (*sleep_fn)(int, volatile int *) = NULL;
    int (*slow_probe)(void) = NULL;
    volatile int started = 0;
    pthread_t cb_tid, close_tid;
    struct probe_cb_arg cb_arg;
    struct close_call_arg ca;
    int rc = 0;

    if (!g_guest_cb_path || !g_guest_slow_init_path) {
        TEST_FAIL(name, "thread fixture paths missing");
        return 1;
    }
    reset_cb_state();
    reset_slow_state();
    g_slow_block_mode = 1;
    w = weft_load(NULL);
    if (!w)
        return 1;
    if (weft_register_hostfunc(w, (const void *)host_probe_cb,
                               "probe_host_cb", "iFi") != WEFT_OK ||
        weft_register_hostfunc(w, (const void *)slow_init_host_cb,
                               "slow_init_host_cb", "iFi") != WEFT_OK) {
        TEST_FAIL(name, "register_hostfunc failed");
        weft_unload(w);
        return 1;
    }
    target = weft_dlopen(w, g_guest_cb_path, RTLD_NOW);
    if (!target) {
        TEST_FAIL(name, "dlopen target failed");
        weft_unload(w);
        return 1;
    }
    p_sleep = weft_dlsym_with_signature(w, target,
                                        "guest_sleep_then_host_cb", "iFip");
    if (!p_sleep) {
        TEST_FAIL(name, "dlsym sleep failed");
        weft_unload(w);
        return 1;
    }
    memcpy(&sleep_fn, &p_sleep, sizeof(sleep_fn));
    memset(&cb_arg, 0, sizeof(cb_arg));
    cb_arg.fn = sleep_fn;
    cb_arg.started = &started;
    if (pthread_create(&cb_tid, NULL, probe_cb_worker, &cb_arg) != 0) {
        TEST_FAIL(name, "pthread_create active call failed");
        weft_unload(w);
        return 1;
    }
    if (wait_test_flag(&started, 1, 3000) != 0) {
        TEST_FAIL(name, "active call did not start");
        pthread_cancel(cb_tid);
        pthread_join(cb_tid, NULL);
        weft_unload(w);
        return 1;
    }
    memset(&ca, 0, sizeof(ca));
    ca.w = w;
    ca.handle = target;
    ca.rc = -999;
    if (pthread_create(&close_tid, NULL, close_call_worker, &ca) != 0) {
        TEST_FAIL(name, "pthread_create dlclose failed");
        pthread_join(cb_tid, NULL);
        weft_unload(w);
        return 1;
    }
    /* Give final dlclose time to install its preflight reservation while it
     * waits for the 500ms active call. */
    {
        struct timespec ts = {0, 80 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    slow_h = weft_dlopen(w, g_guest_slow_init_path, RTLD_NOW);
    ASSERT_NULL(slow_h, name);
    ASSERT_EQ(g_slow_entered, 0, name);
    pthread_join(cb_tid, NULL);
    pthread_join(close_tid, NULL);
    ASSERT_EQ(ca.rc, WEFT_OK, name);
    ASSERT_EQ(cb_arg.ret, 8, name);
    ASSERT_EQ(g_cb_count, 1, name);

    /* After commit the unrelated DSO opens normally (no stale gate). */
    g_slow_block_mode = 0;
    slow_h = weft_dlopen(w, g_guest_slow_init_path, RTLD_NOW);
    ASSERT_NOT_NULL(slow_h, name);
    if (slow_h != NULL) {
        p_probe = weft_dlsym_with_signature(w, slow_h, "slow_init_probe",
                                            "iFv");
        ASSERT_NOT_NULL(p_probe, name);
        if (p_probe != NULL) {
            memcpy(&slow_probe, &p_probe, sizeof(slow_probe));
            ASSERT_EQ(slow_probe(), 99, name);
        }
        ASSERT_EQ(weft_dlclose(w, slow_h), WEFT_OK, name);
    }
    ASSERT_EQ(weft_unload(w), WEFT_OK, name);
    return rc != 0 || weft_test_failures != 0;
}

struct race_arg {
    weft_ctx *w;
    pthread_barrier_t *barrier;
    void *stub;
};

static void *global_race_worker(void *opaque)
{
    struct race_arg *a = (struct race_arg *)opaque;
    (void)pthread_barrier_wait(a->barrier);
    a->stub = weft_dlsym_with_signature(a->w, RTLD_DEFAULT, "target_fn",
                                        "iFi");
    return NULL;
}

static int case_global_owner_race(void)
{
    const char *name = "threads.global_owner_race";
    weft_ctx *w;
    int rc = 0;

    if (!g_guest_cb_path) {
        TEST_FAIL(name, "WEFT_THREADS_GUEST_CB_SO missing");
        return 1;
    }
    reset_cb_state();
    w = weft_load(NULL);
    if (!w)
        return 1;
    if (weft_register_hostfunc(w, (const void *)host_probe_cb,
                               "probe_host_cb", "iFi") != WEFT_OK) {
        weft_unload(w);
        return 1;
    }
    for (int i = 0; i < 120 && rc == 0; ++i) {
        void *h = weft_dlopen(w, g_guest_cb_path, RTLD_NOW | RTLD_GLOBAL);
        if (!h) {
            TEST_FAIL(name, "iteration %d dlopen failed", i);
            rc = 1;
            break;
        }
        pthread_barrier_t bar;
        if (pthread_barrier_init(&bar, NULL, 2) != 0) {
            TEST_FAIL(name, "barrier init failed");
            (void)weft_dlclose(w, h);
            rc = 1;
            break;
        }
        struct race_arg ra;
        memset(&ra, 0, sizeof(ra));
        ra.w = w;
        ra.barrier = &bar;
        pthread_t tid;
        if (pthread_create(&tid, NULL, global_race_worker, &ra) != 0) {
            TEST_FAIL(name, "pthread_create race failed");
            pthread_barrier_destroy(&bar);
            (void)weft_dlclose(w, h);
            rc = 1;
            break;
        }
        (void)pthread_barrier_wait(&bar);
        int drc = weft_dlclose(w, h);
        pthread_join(tid, NULL);
        pthread_barrier_destroy(&bar);
        while (drc == WEFT_ERR_BUSY) {
            drc = weft_dlclose(w, h);
        }
        if (drc != WEFT_OK) {
            TEST_FAIL(name, "iteration %d dlclose rc=%d", i, drc);
            rc = 1;
            break;
        }
        if (ra.stub != NULL) {
            int (*fn)(int) = NULL;
            memcpy(&fn, &ra.stub, sizeof(fn));
            int r = fn(1);
            if (r == 11) {
                TEST_FAIL(name,
                          "iteration %d stale global stub executed unmapped "
                          "target (r=%d)", i, r);
                rc = 1;
                break;
            }
        }
    }
    ASSERT_EQ(weft_unload(w), WEFT_OK, name);
    return rc != 0 || weft_test_failures != 0;
}

struct many_thread_arg {
    struct guest_api *api;
    pthread_mutex_t *mu;
    pthread_cond_t *cv;
    int *ready;
    int *release;
    int ret;
};

static void *many_thread_worker(void *opaque)
{
    struct many_thread_arg *a = (struct many_thread_arg *)opaque;
    a->ret = a->api->thread_add(20, 22);
    pthread_mutex_lock(a->mu);
    (*a->ready)++;
    pthread_cond_broadcast(a->cv);
    while (!*a->release)
        pthread_cond_wait(a->cv, a->mu);
    pthread_mutex_unlock(a->mu);
    return NULL;
}

static int case_unload_commit_many_threads(void)
{
    const char *name = "threads.unload_commit_many_threads";
    enum { NTHREADS = 40 };
    struct guest_api api;
    weft_ctx *w, *w2;
    void *lib;
    pthread_t tids[NTHREADS];
    struct many_thread_arg args[NTHREADS];
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
    int ready = 0, release = 0;
    int rc = 0;

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;
    for (int i = 0; i < NTHREADS; ++i) {
        args[i].api = &api;
        args[i].mu = &mu;
        args[i].cv = &cv;
        args[i].ready = &ready;
        args[i].release = &release;
        args[i].ret = 0;
        if (pthread_create(&tids[i], NULL, many_thread_worker, &args[i]) !=
            0) {
            TEST_FAIL(name, "pthread_create %d failed", i);
            pthread_mutex_lock(&mu);
            release = 1;
            pthread_cond_broadcast(&cv);
            pthread_mutex_unlock(&mu);
            for (int j = 0; j < i; ++j)
                pthread_join(tids[j], NULL);
            unload_guest(w, lib, name);
            return 1;
        }
    }
    pthread_mutex_lock(&mu);
    while (ready < NTHREADS)
        pthread_cond_wait(&cv, &mu);
    pthread_mutex_unlock(&mu);
    for (int i = 0; i < NTHREADS; ++i) {
        if (args[i].ret != 42) {
            TEST_FAIL(name, "thread %d ret=%d", i, args[i].ret);
            rc = 1;
        }
    }
    /* Public unload detaches all idle host emus without allocation-failure
     * BUSY and commits fully while the host threads remain alive. */
    ASSERT_EQ(weft_unload(w), WEFT_OK, name);
    pthread_mutex_lock(&mu);
    release = 1;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    for (int i = 0; i < NTHREADS; ++i)
        pthread_join(tids[i], NULL);
    w2 = weft_load(NULL);
    ASSERT_NOT_NULL(w2, name);
    if (w2 != NULL)
        ASSERT_EQ(weft_unload(w2), WEFT_OK, name);
    return rc != 0 || weft_test_failures != 0;
}

static int case_hostfunc_global_and_pseudo_stub(void)
{
    const char *name = "threads.hostfunc_global_and_pseudo_stub";
    weft_ctx *w;
    void *h = NULL, *g = NULL;
    void *s_def_host = NULL, *s_p_host = NULL, *s_p_guest = NULL;
    void *s_h = NULL, *s_g = NULL;
    int (*host_fn)(int) = NULL;
    int (*guest_fn)(int) = NULL;
    int rc = 0;

    if (!g_guest_cb_path) {
        TEST_FAIL(name, "WEFT_THREADS_GUEST_CB_SO missing");
        return 1;
    }
    reset_cb_state();
    w = weft_load(NULL);
    if (!w)
        return 1;
    if (weft_register_hostfunc(w, (const void *)host_probe_cb,
                               "probe_host_cb", "iFi") != WEFT_OK) {
        weft_unload(w);
        return 1;
    }
    h = weft_dlopen(w, g_guest_cb_path, RTLD_NOW | RTLD_GLOBAL);
    ASSERT_NOT_NULL(h, name);
    if (!h) {
        weft_unload(w);
        return 1;
    }
    s_def_host = weft_dlsym_with_signature(w, RTLD_DEFAULT, "probe_host_cb",
                                           "iFi");
    ASSERT_NOT_NULL(s_def_host, name);
    if (s_def_host != NULL) {
        memcpy(&host_fn, &s_def_host, sizeof(host_fn));
        ASSERT_EQ(host_fn(5), 6, name);
    }
    g = weft_dlopen(w, NULL, RTLD_NOW);
    ASSERT_NOT_NULL(g, name);
    if (!g) {
        weft_unload(w);
        return 1;
    }
    s_p_guest = weft_dlsym_with_signature(w, g, "target_fn", "iFi");
    s_p_host = weft_dlsym_with_signature(w, g, "probe_host_cb", "iFi");
    ASSERT_NOT_NULL(s_p_guest, name);
    ASSERT_NOT_NULL(s_p_host, name);
    if (s_p_guest != NULL) {
        memcpy(&guest_fn, &s_p_guest, sizeof(guest_fn));
        ASSERT_EQ(guest_fn(5), 15, name);
    }
    if (s_p_host != NULL) {
        memcpy(&host_fn, &s_p_host, sizeof(host_fn));
        ASSERT_EQ(host_fn(5), 6, name);
    }
    ASSERT_EQ(weft_dlclose(w, g), WEFT_OK, name);
    if (s_p_guest != NULL) {
        memcpy(&guest_fn, &s_p_guest, sizeof(guest_fn));
        ASSERT_TRUE(guest_fn(5) != 15, name);
    }
    if (s_p_host != NULL) {
        memcpy(&host_fn, &s_p_host, sizeof(host_fn));
        ASSERT_TRUE(host_fn(5) != 6, name);
    }
    memcpy(&host_fn, &s_def_host, sizeof(host_fn));
    ASSERT_EQ(host_fn(5), 6, name);
    s_h = weft_dlsym_with_signature(w, h, "target_fn", "iFi");
    s_g = weft_dlsym_with_signature(w, RTLD_DEFAULT, "target_fn", "iFi");
    ASSERT_NOT_NULL(s_h, name);
    ASSERT_NOT_NULL(s_g, name);
    if (s_h != NULL) {
        memcpy(&guest_fn, &s_h, sizeof(guest_fn));
        ASSERT_EQ(guest_fn(5), 15, name);
    }
    if (s_g != NULL) {
        memcpy(&guest_fn, &s_g, sizeof(guest_fn));
        ASSERT_EQ(guest_fn(5), 15, name);
    }
    ASSERT_EQ(weft_dlclose(w, h), WEFT_OK, name);
    if (s_h != NULL) {
        memcpy(&guest_fn, &s_h, sizeof(guest_fn));
        ASSERT_TRUE(guest_fn(5) != 15, name);
    }
    if (s_g != NULL) {
        memcpy(&guest_fn, &s_g, sizeof(guest_fn));
        ASSERT_TRUE(guest_fn(5) != 15, name);
    }
    memcpy(&host_fn, &s_def_host, sizeof(host_fn));
    ASSERT_EQ(host_fn(5), 6, name);
    ASSERT_EQ(weft_unload(w), WEFT_OK, name);
    return rc != 0 || weft_test_failures != 0;
}

static int case_dlclose_concurrent_same_path_dlopen(void)
{
    const char *name = "threads.dlclose_concurrent_same_path_dlopen";
    int rc = 0;

    if (!g_guest_cb_path) {
        TEST_FAIL(name, "WEFT_THREADS_GUEST_CB_SO missing");
        return 1;
    }
    for (int round = 0; round < 3 && rc == 0; ++round) {
        weft_ctx *w;
        void *target = NULL, *p_sleep = NULL, *p_reg = NULL;
        void *concurrent = NULL, *fresh = NULL, *p_fn = NULL;
        int (*sleep_fn)(int, volatile int *) = NULL;
        int (*reg_fn)(int *) = NULL;
        int (*target_fn)(int) = NULL;
        volatile int started = 0;
        pthread_t active_tid, close_tid;
        struct probe_cb_arg cb_arg;
        struct close_call_arg ca;
        int marker = -1;

        reset_cb_state();
        w = weft_load(NULL);
        if (!w) {
            rc = 1;
            break;
        }
        if (weft_register_hostfunc(w, (const void *)host_probe_cb,
                                   "probe_host_cb", "iFi") != WEFT_OK) {
            weft_unload(w);
            rc = 1;
            break;
        }
        target = weft_dlopen(w, g_guest_cb_path, RTLD_NOW);
        if (!target) {
            TEST_FAIL(name, "round %d dlopen target failed", round);
            weft_unload(w);
            rc = 1;
            break;
        }
        p_reg = weft_dlsym_with_signature(w, target,
                                          "guest_register_fini_host_cb",
                                          "iFp");
        p_sleep = weft_dlsym_with_signature(w, target,
                                            "guest_sleep_then_host_cb", "iFip");
        if (!p_reg || !p_sleep) {
            TEST_FAIL(name, "round %d dlsym failed", round);
            weft_unload(w);
            rc = 1;
            break;
        }
        memcpy(&reg_fn, &p_reg, sizeof(reg_fn));
        memcpy(&sleep_fn, &p_sleep, sizeof(sleep_fn));
        ASSERT_EQ(reg_fn(&marker), 0, name);
        memset(&cb_arg, 0, sizeof(cb_arg));
        cb_arg.fn = sleep_fn;
        cb_arg.started = &started;
        if (pthread_create(&active_tid, NULL, probe_cb_worker, &cb_arg) != 0) {
            TEST_FAIL(name, "round %d active thread create failed", round);
            weft_unload(w);
            rc = 1;
            break;
        }
        if (wait_test_flag(&started, 1, 3000) != 0) {
            TEST_FAIL(name, "round %d active call did not start", round);
            pthread_cancel(active_tid);
            pthread_join(active_tid, NULL);
            weft_unload(w);
            rc = 1;
            break;
        }
        memset(&ca, 0, sizeof(ca));
        ca.w = w;
        ca.handle = target;
        ca.rc = -999;
        if (pthread_create(&close_tid, NULL, close_call_worker, &ca) != 0) {
            TEST_FAIL(name, "round %d close thread create failed", round);
            pthread_join(active_tid, NULL);
            weft_unload(w);
            rc = 1;
            break;
        }
        {
            struct timespec ts = {0, 100 * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
        /* Concurrent public same-path dlopen must fail closed before touching
         * engine dllib count/refcount (no rollback failure/leak). */
        concurrent = weft_dlopen(w, g_guest_cb_path, RTLD_NOW);
        ASSERT_NULL(concurrent, name);
        pthread_join(active_tid, NULL);
        pthread_join(close_tid, NULL);
        ASSERT_EQ(ca.rc, WEFT_OK, name);
        ASSERT_EQ(cb_arg.ret, 8, name);
        ASSERT_EQ(marker, 6, name);
        ASSERT_EQ(g_cb_count, 2, name);
        ASSERT_EQ(g_cb_last_arg, 5, name);
        ASSERT_EQ(g_cb_last_ret, 6, name);

        fresh = weft_dlopen(w, g_guest_cb_path, RTLD_NOW);
        ASSERT_NOT_NULL(fresh, name);
        if (fresh == NULL) {
            weft_unload(w);
            rc = 1;
            break;
        }
        p_fn = weft_dlsym_with_signature(w, fresh, "target_fn", "iFi");
        ASSERT_NOT_NULL(p_fn, name);
        if (p_fn != NULL) {
            memcpy(&target_fn, &p_fn, sizeof(target_fn));
            ASSERT_EQ(target_fn(5), 15, name);
        }
        ASSERT_EQ(weft_dlclose(w, fresh), WEFT_OK, name);
        ASSERT_EQ(weft_unload(w), WEFT_OK, name);
    }
    return rc != 0 || weft_test_failures != 0;
}

/* ------------------------------------------------------------------ */
/* Case 8: negative symbol lookup does not poison the context           */
/* ------------------------------------------------------------------ */

static int case_negative_symbol(void)
{
    const char *name = "threads.negative_symbol";
    weft_ctx *w;
    void *lib;
    struct guest_api api;
    void *missing;
    const char *err;
    int rc = 0;

    if (load_guest(NULL, name, &w, &lib, &api) != 0)
        return 1;

    missing = weft_dlsym_with_signature(w, lib, "no_such_thread_symbol", "iFii");
    ASSERT_NULL(missing, name);
    err = weft_dlerror(w);
    ASSERT_NOT_NULL(err, name);
    ASSERT_TRUE(err == NULL || err[0] != '\0', name);

    /* Context must still work after a failed lookup. */
    ASSERT_EQ(api.thread_add(20, 22), 42, name);

    if (unload_guest(w, lib, name) != 0)
        rc = 1;
    return rc != 0 || weft_test_failures != 0;
}

/* ------------------------------------------------------------------ */
/* Case table and fork-isolated driver                                 */
/* ------------------------------------------------------------------ */

struct test_case {
    const char *name;
    int (*fn)(void);
};

static const struct test_case g_cases[] = {
    {"host_concurrent", case_host_concurrent},
    {"host_tls_threads", case_host_tls_threads},
    {"pool_before_load", case_pool_before_load},
    {"pool_reload_after_unload", case_pool_reload_after_unload},
    {"worker_exit_after_unload", case_worker_exit_after_unload},
    {"guest_tls_100", case_guest_tls_100},
    {"guest_thread_churn", case_guest_thread_churn},
    {"reentrant", case_reentrant},
    {"stack_size_config", case_stack_size_config},
    {"huge_stack_attr", case_huge_stack_attr},
    {"mt_tls_cleanup_race", case_mt_tls_cleanup_race},
    {"guest_worker_cleanup", case_guest_worker_cleanup},
    {"stack_attr_boundary", case_stack_attr_boundary},
    {"failed_create_rollback", case_failed_create_rollback},
    {"failed_create_guarded_rollback", case_failed_create_guarded_rollback},
    {"slow_worker_busy_dlclose", case_slow_worker_busy_dlclose},
    {"slow_worker_busy_unload", case_slow_worker_busy_unload},
    {"dlopen_refcount_nodelete_tls", case_dlopen_refcount_nodelete_tls},
    {"active_call_busy_dlclose", case_active_call_busy_dlclose},
    {"active_call_busy_unload", case_active_call_busy_unload},
    {"fini_tls_cleanup", case_fini_tls_cleanup},
    {"active_call_host_cb_busy_dlclose",
     case_active_call_host_cb_busy_dlclose},
    {"fini_tls_host_cb", case_fini_tls_host_cb},
    {"callback_loader_lock_sync", case_callback_loader_lock_sync},
    {"target_unloading_isolation", case_target_unloading_isolation},
    {"global_stub_unload_lifetime", case_global_stub_unload_lifetime},
    {"committing_nonfinal_busy_retry", case_committing_nonfinal_busy_retry},
    {"unload_commit_no_late_busy", case_unload_commit_no_late_busy},
    {"dlclose_unrelated_dlopen_gated",
     case_dlclose_unrelated_dlopen_gated},
    {"global_owner_race", case_global_owner_race},
    {"unload_commit_many_threads", case_unload_commit_many_threads},
    {"hostfunc_global_and_pseudo_stub",
     case_hostfunc_global_and_pseudo_stub},
    {"dlclose_concurrent_same_path_dlopen",
     case_dlclose_concurrent_same_path_dlopen},
    {"negative_symbol", case_negative_symbol},
};

static double monotonic_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int run_case(const struct test_case *tc, int use_fork)
{
    char label[128];
    snprintf(label, sizeof(label), "threads.%s", tc->name);

    if (!use_fork) {
        weft_test_failures = 0;
        int rc = tc->fn();
        if (rc != 0 || weft_test_failures != 0) {
            if (weft_test_failures == 0)
                TEST_FAIL(label, "case returned %d", rc);
            return 1;
        }
        TEST_PASS(label);
        return 0;
    }

    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        TEST_FAIL(label, "fork failed: %s", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        weft_test_failures = 0;
        int rc = tc->fn();
        fflush(stdout);
        fflush(stderr);
        _exit((rc == 0 && weft_test_failures == 0) ? 0 : 1);
    }
    (void)setpgid(pid, pid);

    int status = 0;
    int timed_out = 0;
    int timeout_sec = env_case_timeout_sec();
    if (wait_child_group_timeout(pid, &status, timeout_sec, &timed_out) < 0) {
        TEST_FAIL(label, "waitpid failed: %s", strerror(errno));
        return 1;
    }
    if (timed_out) {
        TEST_FAIL(label, "timed out after %d seconds (ordinary child killed)",
                  timeout_sec);
        return 1;
    }

    if (WIFSIGNALED(status)) {
        TEST_FAIL(label, "child terminated by signal %d", WTERMSIG(status));
        return 1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        TEST_FAIL(label, "child exited with status %d",
                  WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        return 1;
    }
    TEST_PASS(label);
    return 0;
}

int main(int argc, char **argv)
{
    int use_fork = 1;
    const char *only = NULL;
    const char *guest = getenv("WEFT_THREADS_GUEST_SO");
    g_guest_cb_path = getenv("WEFT_THREADS_GUEST_CB_SO");
    g_guest_slow_init_path = getenv("WEFT_THREADS_GUEST_SLOW_INIT_SO");
    int i;
    int failed = 0;
    int ran = 0;
    size_t c;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-fork") == 0) {
            use_fork = 0;
        } else if (strcmp(argv[i], "--guest") == 0 && i + 1 < argc) {
            guest = argv[++i];
        } else if (strcmp(argv[i], "--case") == 0 && i + 1 < argc) {
            only = argv[++i];
        } else {
            fprintf(stderr, "[FAIL] threads.host: unknown argument: %s\n",
                    argv[i]);
            return 2;
        }
    }

    if (guest == NULL || guest[0] == '\0') {
        fprintf(stderr,
                "[FAIL] threads.host: guest .so path missing "
                "(set WEFT_THREADS_GUEST_SO or pass --guest)\n");
        return 2;
    }
    g_guest_path = guest;

    for (c = 0; c < sizeof(g_cases) / sizeof(g_cases[0]); c++) {
        if (only != NULL && strcmp(only, g_cases[c].name) != 0)
            continue;
        ran++;
        if (run_case(&g_cases[c], use_fork) != 0)
            failed++;
    }

    if (only != NULL && ran == 0) {
        fprintf(stderr, "[FAIL] threads.host: unknown case: %s\n", only);
        return 2;
    }
    return failed == 0 ? 0 : 1;
}
