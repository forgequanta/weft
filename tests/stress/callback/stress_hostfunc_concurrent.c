/*
 * Task 7.2 stress fixture: concurrent hostfunc register/unregister/dispatch.
 *
 * Runs from a temp directory whose sibling libweft-engine.so is a compiled
 * mock engine (captures the production resolver/dispatcher hooks and tracks
 * per-entry bridge tokens). Threads own distinct hostfunc entries and each
 * iteration registers its entry, resolves its name, dispatches its own token
 * while still registered, then unregisters it. Other threads concurrently
 * mutate different entries; no same-entry dispatch/unregister race is used.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "weft.h"
#include "weft_engine.h"
#include "../../fixtures/mock_engine/mock_engine_test_helpers.h"

#define NHOST 4

typedef int (*ctrl_void_fn)(void);
typedef void (*ctrl_reset_fn)(void);
typedef int (*ctrl_get_resolver_fn)(weft_engine_symbol_resolver_fn *, void **);
typedef int (*ctrl_get_dispatcher_fn)(weft_engine_callback_dispatch_fn *,
                                      void **);
typedef int (*ctrl_get_token_fn)(const void *, uint32_t *);

typedef struct mock_ctrl {
    void *lib;
    ctrl_reset_fn reset;
    ctrl_get_resolver_fn get_resolver;
    ctrl_get_dispatcher_fn get_dispatcher;
    ctrl_get_token_fn get_token;
    ctrl_void_fn make_bridge_calls;
    ctrl_void_fn invalidate_calls;
    ctrl_void_fn cleanup_calls;
} mock_ctrl;

static mock_ctrl g_ctrl;
static int g_failures;

static int ctrl_open(void)
{
    const char *dir = getenv("WEFT_MOCK_ENGINE_DIR");
    char path[1024];

    memset(&g_ctrl, 0, sizeof(g_ctrl));
    if (dir == NULL || dir[0] == '\0')
        return -1;
    snprintf(path, sizeof(path), "%s/libweft-engine.so", dir);
    g_ctrl.lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (g_ctrl.lib == NULL)
        return -1;
    g_ctrl.reset = (ctrl_reset_fn)dlsym(g_ctrl.lib, "stress_mock_engine_reset");
    g_ctrl.get_resolver =
        (ctrl_get_resolver_fn)dlsym(g_ctrl.lib, "stress_mock_get_resolver");
    g_ctrl.get_dispatcher =
        (ctrl_get_dispatcher_fn)dlsym(g_ctrl.lib, "stress_mock_get_dispatcher");
    g_ctrl.get_token =
        (ctrl_get_token_fn)dlsym(g_ctrl.lib, "stress_mock_get_token");
    g_ctrl.make_bridge_calls =
        (ctrl_void_fn)dlsym(g_ctrl.lib, "stress_mock_make_bridge_calls");
    g_ctrl.invalidate_calls =
        (ctrl_void_fn)dlsym(g_ctrl.lib, "stress_mock_invalidate_calls");
    g_ctrl.cleanup_calls =
        (ctrl_void_fn)dlsym(g_ctrl.lib, "stress_mock_cleanup_calls");
    if (g_ctrl.reset == NULL || g_ctrl.get_resolver == NULL ||
        g_ctrl.get_dispatcher == NULL || g_ctrl.get_token == NULL ||
        g_ctrl.make_bridge_calls == NULL || g_ctrl.invalidate_calls == NULL ||
        g_ctrl.cleanup_calls == NULL) {
        dlclose(g_ctrl.lib);
        g_ctrl.lib = NULL;
        return -1;
    }
    return 0;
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
    return 120;
}

static int hf0(int x) { return x + 11; }
static int hf1(int x) { return x + 22; }
static int hf2(int x) { return x + 33; }
static int hf3(int x) { return x + 44; }
static int hf_offset(int i)
{
    switch (i) {
    case 0: return 11;
    case 1: return 22;
    case 2: return 33;
    default: return 44;
    }
}

static const void *g_hosts[NHOST] = {
    (const void *)&hf0, (const void *)&hf1, (const void *)&hf2,
    (const void *)&hf3
};
static const char *g_names[NHOST] = {
    "stress_hf_0", "stress_hf_1", "stress_hf_2", "stress_hf_3"
};

struct worker_arg {
    weft_ctx *w;
    int index;
    long iterations;
    atomic_llong *registers;
    atomic_llong *unregisters;
    atomic_llong *dispatches;
    atomic_llong *resolves;
    atomic_int *errors;
};

static void *host_worker(void *opaque)
{
    struct worker_arg *a = (struct worker_arg *)opaque;
    int idx = a->index;

    for (long i = 0; i < a->iterations; i++) {
        const void *host = g_hosts[idx];
        const char *name = g_names[idx];
        uint32_t token = 0;
        weft_engine_symbol_resolver_fn resolver = NULL;
        weft_engine_callback_dispatch_fn dispatcher = NULL;
        void *res_user = NULL;
        void *disp_user = NULL;
        int rc;

        rc = weft_register_hostfunc(a->w, host, name, "iFi");
        if (rc != WEFT_OK) {
            if (atomic_fetch_add_explicit(a->errors, 1,
                                          memory_order_relaxed) < 8)
                fprintf(stderr,
                        "stress.hostfunc_concurrent: register %s rc=%d\n",
                        name, rc);
            continue;
        }
        atomic_fetch_add_explicit(a->registers, 1, memory_order_relaxed);
        if (g_ctrl.get_token(host, &token) != 0 || token == 0 ||
            g_ctrl.get_resolver(&resolver, &res_user) != 0 ||
            g_ctrl.get_dispatcher(&dispatcher, &disp_user) != 0) {
            if (atomic_fetch_add_explicit(a->errors, 1,
                                          memory_order_relaxed) < 8)
                fprintf(stderr,
                        "stress.hostfunc_concurrent: missing hooks/token for "
                        "%s\n", name);
            (void)weft_unregister_hostfunc(a->w, host, name);
            continue;
        }

        {
            uintptr_t addr = 0;
            char err[160];
            err[0] = '\0';
            rc = resolver(res_user, name, "stress", WEFT_SYMBOL_KIND_FUNC,
                          &addr, NULL, NULL, err, sizeof(err));
            if (rc == WEFT_OK && addr != 0) {
                atomic_fetch_add_explicit(a->resolves, 1,
                                          memory_order_relaxed);
            } else {
                if (atomic_fetch_add_explicit(a->errors, 1,
                                              memory_order_relaxed) < 8)
                    fprintf(stderr,
                            "stress.hostfunc_concurrent: resolve %s rc=%d "
                            "err=%s\n", name, rc, err);
            }
        }

        {
            weft_guest_regs in, out;
            unsigned char x87[16];
            uint32_t flags = 0;
            char err[160];
            int value = (int)(i % 97) + 5;
            memset(&in, 0, sizeof(in));
            memset(&out, 0, sizeof(out));
            memset(x87, 0, sizeof(x87));
            err[0] = '\0';
            in.rdi = (uint64_t)(int64_t)value;
            rc = dispatcher(disp_user, host, "iFi", token, &in, &out, x87,
                            &flags, err, sizeof(err));
            if (rc == WEFT_OK && (int)out.rax == value + hf_offset(idx)) {
                atomic_fetch_add_explicit(a->dispatches, 1,
                                          memory_order_relaxed);
            } else {
                if (atomic_fetch_add_explicit(a->errors, 1,
                                              memory_order_relaxed) < 8)
                    fprintf(stderr,
                            "stress.hostfunc_concurrent: dispatch %s rc=%d "
                            "rax=%d expected=%d err=%s\n", name, rc,
                            (int)out.rax, value + hf_offset(idx), err);
            }
        }

        rc = weft_unregister_hostfunc(a->w, host, name);
        if (rc != WEFT_OK) {
            if (atomic_fetch_add_explicit(a->errors, 1,
                                          memory_order_relaxed) < 8)
                fprintf(stderr,
                        "stress.hostfunc_concurrent: unregister %s rc=%d\n",
                        name, rc);
        } else {
            atomic_fetch_add_explicit(a->unregisters, 1,
                                      memory_order_relaxed);
        }
    }
    return NULL;
}

static int run_stress_child(void)
{
    long iterations = stress_iterations();
    weft_ctx *w;
    pthread_t th[NHOST];
    struct worker_arg args[NHOST];
    atomic_llong registers = 0;
    atomic_llong unregisters = 0;
    atomic_llong dispatches = 0;
    atomic_llong resolves = 0;
    atomic_int errors = 0;
    int i;

    if (ctrl_open() != 0) {
        fprintf(stderr, "[FAIL] stress.hostfunc_concurrent: mock engine ctrl\n");
        return 1;
    }
    g_ctrl.reset();
    w = weft_load(NULL);
    if (w == NULL) {
        fprintf(stderr, "[FAIL] stress.hostfunc_concurrent: weft_load: %s\n",
                weft_dlerror(NULL) ? weft_dlerror(NULL) : "(null)");
        dlclose(g_ctrl.lib);
        return 1;
    }
    for (i = 0; i < NHOST; i++) {
        memset(&args[i], 0, sizeof(args[i]));
        args[i].w = w;
        args[i].index = i;
        args[i].iterations = iterations;
        args[i].registers = &registers;
        args[i].unregisters = &unregisters;
        args[i].dispatches = &dispatches;
        args[i].resolves = &resolves;
        args[i].errors = &errors;
        if (pthread_create(&th[i], NULL, host_worker, &args[i]) != 0) {
            fprintf(stderr, "[FAIL] stress.hostfunc_concurrent: pthread_create "
                            "%d\n", i);
            return 1;
        }
    }
    for (i = 0; i < NHOST; i++)
        pthread_join(th[i], NULL);

    if (weft_unload(w) != WEFT_OK) {
        fprintf(stderr, "[FAIL] stress.hostfunc_concurrent: unload failed\n");
        g_failures++;
    }
    if (atomic_load(&errors) != 0 || atomic_load(&registers) == 0 ||
        atomic_load(&unregisters) == 0 || atomic_load(&dispatches) == 0 ||
        atomic_load(&resolves) == 0) {
        fprintf(stderr,
                "[FAIL] stress.hostfunc_concurrent: errors=%d registers=%lld "
                "unregisters=%lld dispatches=%lld resolves=%lld\n",
                atomic_load(&errors), (long long)atomic_load(&registers),
                (long long)atomic_load(&unregisters),
                (long long)atomic_load(&dispatches),
                (long long)atomic_load(&resolves));
        g_failures++;
    }
    if (g_ctrl.cleanup_calls() == 0) {
        fprintf(stderr, "[FAIL] stress.hostfunc_concurrent: engine cleanup "
                        "not called\n");
        g_failures++;
    }
    dlclose(g_ctrl.lib);
    if (g_failures != 0)
        return 1;
    printf("[PASS] stress.callback.hostfunc_concurrent: iterations=%ld "
           "registers=%lld unregisters=%lld dispatches_ok=%lld "
           "resolves_ok=%lld\n",
           iterations, (long long)atomic_load(&registers),
           (long long)atomic_load(&unregisters),
           (long long)atomic_load(&dispatches),
           (long long)atomic_load(&resolves));
    fflush(stdout);
    return 0;
}

int main(void)
{
    char tmpdir[512];
    char mock_src[1200];
    char engine_so[1200];
    char bin_path[1200];
    const char *root = mock_repo_root();
    pid_t pid;
    int status = 0;

    if (getenv("WEFT_MOCK_ENGINE_DIR") != NULL)
        return run_stress_child();

    alarm(120);
    if (!mock_make_tmpdir("weft_stress_hf", tmpdir, sizeof(tmpdir))) {
        fprintf(stderr, "[FAIL] stress.hostfunc_concurrent: tmpdir\n");
        return 1;
    }
    snprintf(mock_src, sizeof(mock_src),
             "%s/tests/stress/callback/mock_callback_engine.c", root);
    snprintf(engine_so, sizeof(engine_so), "%s/libweft-engine.so", tmpdir);
    snprintf(bin_path, sizeof(bin_path), "%s/stress_child", tmpdir);
    if (mock_compile_shared(mock_src, engine_so, "") != 0 ||
        mock_copy_file("/proc/self/exe", bin_path) != 0 ||
        chmod(bin_path, 0755) != 0) {
        fprintf(stderr, "[FAIL] stress.hostfunc_concurrent: setup\n");
        mock_remove_tree(tmpdir);
        return 1;
    }
    fflush(NULL);
    pid = fork();
    if (pid == 0) {
        setenv("WEFT_MOCK_ENGINE_DIR", tmpdir, 1);
        execl(bin_path, bin_path, (char *)NULL);
        _exit(127);
    }
    if (pid < 0) {
        mock_remove_tree(tmpdir);
        return 1;
    }
    status = mock_wait_child(pid, 120000);
    mock_remove_tree(tmpdir);
    if (status == -2) {
        fprintf(stderr, "[FAIL] stress.hostfunc_concurrent: timeout\n");
        return 1;
    }
    if (status < 0 || !mock_status_ok(status)) {
        if (status >= 0 && WIFSIGNALED(status))
            fprintf(stderr, "[FAIL] stress.hostfunc_concurrent: signal %d\n",
                    WTERMSIG(status));
        return 1;
    }
    return 0;
}
