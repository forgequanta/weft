/*
 * Callback state/registry lifecycle tests (tasks 2.3/2.4).
 *
 * Engine loading is deterministic from $ORIGIN/libweft-engine.so. The test
 * re-executes itself from a temporary directory containing the compiled mock
 * engine fixture, then exercises legal lifecycle behavior:
 *   - hostfunc registration installs resolver/dispatcher hooks and unregister
 *     removes visibility and invalidates the engine bridge record;
 *   - CIF cache cleanup on unregister/context destroy/unload/fork;
 *   - context reload with fresh registry state;
 *   - legal concurrent register/unregister of distinct hostfunc entries.
 *
 * Post-unregister old pointers and concurrent destroy/dispatch races are
 * caller UB and are intentionally not asserted as safe-fail behavior.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "weft.h"
#include "registry/weft_registry.h"
#include "runtime/weft_runtime.h"
#include "sig/weft_sig.h"
#include "stub/weft_stub.h"
#include "../../fixtures/mock_engine/mock_engine_test_helpers.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (cond) {                                                        \
            g_pass++;                                                      \
        } else {                                                           \
            g_fail++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,        \
                    #cond);                                                \
        }                                                                  \
    } while (0)

#define CHECK_RC(expr, expected)                                           \
    do {                                                                   \
        int _rc = (expr);                                                  \
        if (_rc == (expected)) {                                           \
            g_pass++;                                                      \
        } else {                                                           \
            g_fail++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s = %d, expected %d\n",          \
                    __FILE__, __LINE__, #expr, _rc, (expected));           \
        }                                                                  \
    } while (0)

typedef int (*mock_counter_fn)(void);

typedef struct mock_control {
    void *lib;
    mock_counter_fn set_resolver_calls;
    mock_counter_fn set_dispatcher_calls;
    mock_counter_fn invalidate_calls;
    mock_counter_fn cleanup_calls;
} mock_control;

static int mock_control_open(mock_control *mc)
{
    const char *dir = getenv("WEFT_LIFECYCLE_DIR");
    char path[1024];

    memset(mc, 0, sizeof(*mc));
    if (dir == NULL || dir[0] == '\0')
        return -1;
    snprintf(path, sizeof(path), "%s/libweft-engine.so", dir);
    mc->lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (mc->lib == NULL)
        return -1;
    mc->set_resolver_calls =
        (mock_counter_fn)dlsym(mc->lib, "mock_engine_set_resolver_calls");
    mc->set_dispatcher_calls =
        (mock_counter_fn)dlsym(mc->lib, "mock_engine_set_dispatcher_calls");
    mc->invalidate_calls =
        (mock_counter_fn)dlsym(mc->lib, "mock_engine_invalidate_calls");
    mc->cleanup_calls =
        (mock_counter_fn)dlsym(mc->lib, "mock_engine_cleanup_calls");
    if (mc->set_resolver_calls == NULL || mc->set_dispatcher_calls == NULL ||
        mc->invalidate_calls == NULL || mc->cleanup_calls == NULL) {
        dlclose(mc->lib);
        mc->lib = NULL;
        return -1;
    }
    return 0;
}

static void mock_control_close(mock_control *mc)
{
    if (mc->lib != NULL)
        dlclose(mc->lib);
    mc->lib = NULL;
}

/* ------------------------------------------------------------------------- */
/* Fork isolation helper                                                     */
/* ------------------------------------------------------------------------- */

typedef int (*probe_fn)(void);

static int run_child_probe(const char *name, probe_fn fn)
{
    pid_t pid = fork();
    int status = 0;

    if (pid < 0) {
        fprintf(stderr, "FAIL child probe %s: fork failed\n", name);
        return 0;
    }
    if (pid == 0) {
        int rc;
        alarm(30);
        rc = fn();
        _exit(rc);
    }
    status = mock_wait_child(pid, 30000);
    if (status == -2) {
        fprintf(stderr, "FAIL child probe %s: timed out\n", name);
        return 0;
    }
    if (status < 0) {
        fprintf(stderr, "FAIL child probe %s: waitpid failed\n", name);
        return 0;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return 1;
    if (WIFSIGNALED(status))
        fprintf(stderr, "FAIL child probe %s: signal=%d\n", name,
                WTERMSIG(status));
    else if (WIFEXITED(status))
        fprintf(stderr, "FAIL child probe %s: exit=%d\n", name,
                WEXITSTATUS(status));
    return 0;
}

/* ------------------------------------------------------------------------- */
/* CIF cache cleanup and reload                                              */
/* ------------------------------------------------------------------------- */

static int seed_cif_cache_once(void)
{
    weft_sig_parsed *p = NULL;
    weft_stub_cif *cif = NULL;
    char err[128];
    int rc;

    err[0] = '\0';
    rc = weft_sig_parse("iFii", &p, err, sizeof(err));
    if (rc != WEFT_OK)
        return -1;
    rc = weft_stub_cif_from_sig_cached(p, &cif, err, sizeof(err));
    weft_sig_free(p);
    if (rc != WEFT_OK)
        return -1;
    weft_stub_cif_destroy(cif);
    return 0;
}

static int cache_cleanup_child(void)
{
    weft_ctx *w;
    weft_stub_cif_cache_stats st;
    weft_stub_cif_cache_stats seeded;
    pid_t pid;
    int status = 0;

    weft_stub_cif_cache_clear();
    w = weft_load(NULL);
    if (w == NULL)
        return 1;
    if (weft_register_hostfunc(w, (const void *)&seed_cif_cache_once,
                               "cache_unreg", "iFi") != WEFT_OK) {
        weft_unload(w);
        return 2;
    }
    if (seed_cif_cache_once() != 0) {
        weft_unload(w);
        return 3;
    }
    weft_stub_cif_cache_stats_get(&seeded);
    if (seeded.entries != 1) {
        weft_unload(w);
        return 4;
    }
    if (weft_unregister_hostfunc(w, (const void *)&seed_cif_cache_once,
                                 "cache_unreg") != WEFT_OK) {
        weft_unload(w);
        return 5;
    }
    weft_stub_cif_cache_stats_get(&st);
    if (st.entries != 0 || st.clears != seeded.clears + 1) {
        weft_unload(w);
        return 6;
    }

    /* Explicit context-destroy teardown clears the CIF cache. */
    if (seed_cif_cache_once() != 0) {
        weft_unload(w);
        return 7;
    }
    weft_callback_ctx_destroy(w);
    weft_stub_cif_cache_stats_get(&st);
    if (st.entries != 0) {
        weft_unload(w);
        return 8;
    }

    /* Full unload clears the CIF cache too. */
    if (seed_cif_cache_once() != 0) {
        weft_unload(w);
        return 9;
    }
    if (weft_unload(w) != WEFT_OK)
        return 10;
    weft_stub_cif_cache_stats_get(&st);
    if (st.entries != 0)
        return 11;

    /* Fork child after_fork reset drops copied cache entries while leaving
     * the parent's cache intact. */
    w = weft_load(NULL);
    if (w == NULL)
        return 12;
    if (seed_cif_cache_once() != 0) {
        weft_unload(w);
        return 13;
    }
    weft_stub_cif_cache_stats_get(&seeded);
    if (seeded.entries != 1) {
        weft_unload(w);
        return 14;
    }
    pid = fork();
    if (pid < 0) {
        weft_unload(w);
        return 15;
    }
    if (pid == 0) {
        weft_stub_cif_cache_stats_get(&st);
        _exit((st.entries == 0 &&
               st.after_forks == seeded.after_forks + 1)
                  ? 0
                  : 20);
    }
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            weft_unload(w);
            return 16;
        }
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        weft_unload(w);
        return 17;
    }
    weft_stub_cif_cache_stats_get(&st);
    if (st.entries != 1) {
        weft_unload(w);
        return 18;
    }
    if (weft_unload(w) != WEFT_OK)
        return 19;
    weft_stub_cif_cache_stats_get(&st);
    if (st.entries != 0)
        return 21;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Basic register/unregister/reload lifecycle                                */
/* ------------------------------------------------------------------------- */

static int life_host_a(int x) { return x + 1; }
static int life_host_b(int x) { return x + 2; }

static int basic_lifecycle_child(void)
{
    mock_control mc;
    weft_ctx *w;
    int before_inv;
    int before_res;
    int before_disp;
    int before_cleanup;

    if (mock_control_open(&mc) != 0)
        return 1;
    before_res = mc.set_resolver_calls();
    before_disp = mc.set_dispatcher_calls();
    before_inv = mc.invalidate_calls();
    before_cleanup = mc.cleanup_calls();

    w = weft_load(NULL);
    if (w == NULL) {
        mock_control_close(&mc);
        return 2;
    }
    if (weft_register_hostfunc(w, (const void *)&life_host_a, "life_a",
                               "iFi") != WEFT_OK ||
        weft_register_hostfunc(w, (const void *)&life_host_b, "life_b",
                               "iFi") != WEFT_OK) {
        weft_unload(w);
        mock_control_close(&mc);
        return 3;
    }
    if (mc.set_resolver_calls() <= before_res ||
        mc.set_dispatcher_calls() <= before_disp) {
        weft_unload(w);
        mock_control_close(&mc);
        return 4;
    }

    /* Unregister removes visibility and invalidates the engine bridge; the
     * other registered entry remains untouched. */
    if (weft_unregister_hostfunc(w, (const void *)&life_host_a, "life_a") !=
        WEFT_OK) {
        weft_unload(w);
        mock_control_close(&mc);
        return 5;
    }
    if (mc.invalidate_calls() <= before_inv) {
        weft_unload(w);
        mock_control_close(&mc);
        return 6;
    }
    if (weft_unregister_hostfunc(w, (const void *)&life_host_a, "life_a") !=
        WEFT_ERR_NOT_FOUND) {
        weft_unload(w);
        mock_control_close(&mc);
        return 7;
    }
    if (weft_unregister_hostfunc(w, (const void *)&life_host_b, "life_b") !=
        WEFT_OK) {
        weft_unload(w);
        mock_control_close(&mc);
        return 8;
    }
    if (weft_unload(w) != WEFT_OK) {
        mock_control_close(&mc);
        return 9;
    }
    if (mc.cleanup_calls() <= before_cleanup) {
        mock_control_close(&mc);
        return 10;
    }

    /* Reload starts with a fresh registry and can register again. */
    w = weft_load(NULL);
    if (w == NULL) {
        mock_control_close(&mc);
        return 11;
    }
    if (weft_register_hostfunc(w, (const void *)&life_host_a, "life_a",
                               "iFi") != WEFT_OK) {
        weft_unload(w);
        mock_control_close(&mc);
        return 12;
    }
    if (weft_unregister_hostfunc(w, (const void *)&life_host_a, "life_a") !=
        WEFT_OK) {
        weft_unload(w);
        mock_control_close(&mc);
        return 13;
    }
    if (weft_unload(w) != WEFT_OK) {
        mock_control_close(&mc);
        return 14;
    }
    mock_control_close(&mc);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Legal concurrent register/unregister of distinct hostfunc entries         */
/* ------------------------------------------------------------------------- */

#define LIFE_THREADS 6
#define LIFE_ITERS 80

typedef struct life_thread_arg {
    weft_ctx *w;
    int index;
    int errors;
} life_thread_arg;

static int life_thread_hosts[LIFE_THREADS];

static void *life_thread_worker(void *opaque)
{
    life_thread_arg *a = (life_thread_arg *)opaque;
    char name[64];
    const void *fn = (const void *)&life_thread_hosts[a->index];
    int i;

    snprintf(name, sizeof(name), "life_thread_%d", a->index);
    for (i = 0; i < LIFE_ITERS; i++) {
        if (weft_register_hostfunc(a->w, fn, name, "iFi") != WEFT_OK) {
            a->errors++;
            break;
        }
        if (weft_unregister_hostfunc(a->w, fn, name) != WEFT_OK) {
            a->errors++;
            break;
        }
        if (weft_unregister_hostfunc(a->w, fn, name) != WEFT_ERR_NOT_FOUND) {
            a->errors++;
            break;
        }
    }
    return NULL;
}

static int concurrent_distinct_entries_child(void)
{
    weft_ctx *w = weft_load(NULL);
    pthread_t th[LIFE_THREADS];
    life_thread_arg args[LIFE_THREADS];
    int i;
    int errors = 0;

    if (w == NULL)
        return 1;
    memset(args, 0, sizeof(args));
    for (i = 0; i < LIFE_THREADS; i++) {
        args[i].w = w;
        args[i].index = i;
        if (pthread_create(&th[i], NULL, life_thread_worker, &args[i]) != 0) {
            weft_unload(w);
            return 2;
        }
    }
    for (i = 0; i < LIFE_THREADS; i++) {
        pthread_join(th[i], NULL);
        errors += args[i].errors;
    }
    if (weft_unload(w) != WEFT_OK)
        return 3;
    return errors == 0 ? 0 : 4;
}

static void run_lifecycle_checks(void)
{
    CHECK(run_child_probe("cache_cleanup", cache_cleanup_child));
    CHECK(run_child_probe("basic_lifecycle", basic_lifecycle_child));
    CHECK(run_child_probe("concurrent_distinct_entries",
                          concurrent_distinct_entries_child));
}

/* ------------------------------------------------------------------------- */
/* Self re-exec with mock engine next to the executable ($ORIGIN layout)     */
/* ------------------------------------------------------------------------- */

int main(void)
{
    if (getenv("WEFT_LIFECYCLE_CHILD") != NULL) {
        run_lifecycle_checks();
        if (g_fail != 0) {
            fprintf(stderr, "callback lifecycle tests: %d passed, %d failed\n",
                    g_pass, g_fail);
            return 1;
        }
        printf("callback lifecycle tests: %d passed, %d failed\n", g_pass,
               g_fail);
        return 0;
    }

    {
        char tmpdir[512];
        char engine_src[1200];
        char engine_so[1200];
        char self_path[1200];
        char bin_path[1200];
        const char *root = mock_repo_root();
        pid_t pid;
        int status = 0;

        if (!mock_make_tmpdir("weft_cb_lifecycle", tmpdir, sizeof(tmpdir))) {
            fprintf(stderr, "callback lifecycle setup: tmpdir failed\n");
            return 1;
        }
        snprintf(engine_src, sizeof(engine_src),
                 "%s/tests/fixtures/mock_engine/mock_engine.c", root);
        snprintf(engine_so, sizeof(engine_so), "%s/libweft-engine.so", tmpdir);
        snprintf(self_path, sizeof(self_path), "/proc/self/exe");
        snprintf(bin_path, sizeof(bin_path), "%s/lifecycle_child", tmpdir);
        if (mock_compile_shared(engine_src, engine_so, "") != 0 ||
            mock_copy_file(self_path, bin_path) != 0 ||
            chmod(bin_path, 0755) != 0) {
            fprintf(stderr, "callback lifecycle setup: mock engine/self copy "
                            "failed\n");
            mock_remove_tree(tmpdir);
            return 1;
        }
        fflush(NULL);
        pid = fork();
        if (pid == 0) {
            setenv("WEFT_LIFECYCLE_CHILD", "1", 1);
            setenv("WEFT_LIFECYCLE_DIR", tmpdir, 1);
            execl(bin_path, bin_path, (char *)NULL);
            _exit(127);
        }
        if (pid < 0) {
            mock_remove_tree(tmpdir);
            return 1;
        }
        status = mock_wait_child(pid, 120000);
        if (status == -2) {
            fprintf(stderr, "callback lifecycle child timed out\n");
            mock_remove_tree(tmpdir);
            return 1;
        }
        if (status < 0) {
            mock_remove_tree(tmpdir);
            return 1;
        }
        mock_remove_tree(tmpdir);
        if (WIFEXITED(status))
            return WEXITSTATUS(status);
        if (WIFSIGNALED(status))
            fprintf(stderr, "callback lifecycle child died by signal %d\n",
                    WTERMSIG(status));
        return 1;
    }
}
