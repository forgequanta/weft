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
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "weft.h"
#include "../../common.h"

#define CASE_TIMEOUT_SEC 60

static const char *g_guest_path = NULL;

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
                    sizeof(api->guest_stack_depth_probe), case_name) != 0) {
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

        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = stack_probe_sig_handler;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, NULL);
        sigaction(SIGBUS, &sa, NULL);
        sigaction(SIGABRT, &sa, NULL);
        alarm(20);

        memset(&cfg, 0, sizeof(cfg));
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
    if (waitpid(pid, &status, 0) != pid)
        return -1;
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
    {"guest_tls_100", case_guest_tls_100},
    {"guest_thread_churn", case_guest_thread_churn},
    {"reentrant", case_reentrant},
    {"stack_size_config", case_stack_size_config},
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
        weft_test_failures = 0;
        int rc = tc->fn();
        fflush(stdout);
        fflush(stderr);
        _exit((rc == 0 && weft_test_failures == 0) ? 0 : 1);
    }

    int status = 0;
    double deadline = monotonic_seconds() + (double)CASE_TIMEOUT_SEC;
    for (;;) {
        pid_t got = waitpid(pid, &status, WNOHANG);
        if (got == pid)
            break;
        if (got < 0) {
            if (errno == EINTR)
                continue;
            TEST_FAIL(label, "waitpid failed: %s", strerror(errno));
            return 1;
        }
        if (monotonic_seconds() >= deadline) {
            kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
                ;
            TEST_FAIL(label, "timed out after %d seconds", CASE_TIMEOUT_SEC);
            return 1;
        }
        struct timespec ts = {0, 10 * 1000 * 1000};
        nanosleep(&ts, NULL);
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
