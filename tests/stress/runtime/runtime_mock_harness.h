/*
 * Re-exec bootstrap and control binding for the runtime thread-pool reload
 * stress fixture. Mirrors signal_mock_harness.h: compile runtime_mock_engine.c
 * into a temporary libweft-engine.so, copy this binary beside it, re-exec, and
 * bind control symbols from the loaded shared object.
 */
#ifndef WEFT_RUNTIME_MOCK_HARNESS_H
#define WEFT_RUNTIME_MOCK_HARNESS_H

#include "weft_engine.h"
#include "../../fixtures/mock_engine/mock_engine_test_helpers.h"

static void (*g_stress_mock_set_hosts_fn)(const void *const *, int);
static void (*g_stress_mock_get_hooks_fn)(
    weft_engine_symbol_resolver_fn *, void **,
    weft_engine_callback_dispatch_fn *, void **);
static uint32_t (*g_stress_mock_host_token_fn)(int);
static int (*g_stress_mock_host_bridge_calls_fn)(int);
static int (*g_stress_mock_cleanup_calls_fn)(void);
static int (*g_stress_mock_make_bridge_calls_fn)(void);

static int runtime_mock_bind_controls(const char *dir)
{
    char path[1024];
    void *lib;

    snprintf(path, sizeof(path), "%s/libweft-engine.so", dir);
    lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!lib)
        return 0;
    g_stress_mock_set_hosts_fn =
        (void (*)(const void *const *, int))dlsym(lib,
                                                   "stress_mock_set_hosts");
    g_stress_mock_get_hooks_fn =
        (void (*)(weft_engine_symbol_resolver_fn *, void **,
                  weft_engine_callback_dispatch_fn *, void **))
            dlsym(lib, "stress_mock_get_hooks");
    g_stress_mock_host_token_fn =
        (uint32_t(*)(int))dlsym(lib, "stress_mock_host_token");
    g_stress_mock_host_bridge_calls_fn =
        (int (*)(int))dlsym(lib, "stress_mock_host_bridge_calls");
    g_stress_mock_cleanup_calls_fn =
        (int (*)(void))dlsym(lib, "stress_mock_cleanup_calls");
    g_stress_mock_make_bridge_calls_fn =
        (int (*)(void))dlsym(lib, "stress_mock_make_bridge_calls");
    return g_stress_mock_set_hosts_fn && g_stress_mock_get_hooks_fn &&
           g_stress_mock_host_token_fn &&
           g_stress_mock_host_bridge_calls_fn &&
           g_stress_mock_cleanup_calls_fn &&
           g_stress_mock_make_bridge_calls_fn;
}

static inline void stress_mock_set_hosts(const void *const *entries, int count)
{
    g_stress_mock_set_hosts_fn(entries, count);
}

static inline void stress_mock_get_hooks(
    weft_engine_symbol_resolver_fn *resolver, void **resolver_user,
    weft_engine_callback_dispatch_fn *dispatcher, void **dispatcher_user)
{
    g_stress_mock_get_hooks_fn(resolver, resolver_user, dispatcher,
                               dispatcher_user);
}

static inline uint32_t stress_mock_host_token(int index)
{
    return g_stress_mock_host_token_fn(index);
}

static inline int stress_mock_host_bridge_calls(int index)
{
    return g_stress_mock_host_bridge_calls_fn(index);
}

static inline int stress_mock_cleanup_calls(void)
{
    return g_stress_mock_cleanup_calls_fn();
}

static inline int stress_mock_make_bridge_calls(void)
{
    return g_stress_mock_make_bridge_calls_fn();
}

static int runtime_mock_harness_reexec(const char *tag, int *exit_code)
{
    const char *dir_env = getenv("WEFT_RUNTIME_MOCK_DIR");
    char tmpdir[1024], src[1200], so[1200], bin[1200];
    char root[1024];
    int status = 0;

    if (dir_env != NULL && dir_env[0] != '\0') {
        if (!runtime_mock_bind_controls(dir_env))
            return -1;
        return 0;
    }
    if (!mock_make_tmpdir(tag, tmpdir, sizeof(tmpdir)))
        return -1;
    snprintf(root, sizeof(root), "%s", mock_repo_root());
    snprintf(src, sizeof(src), "%s/tests/stress/runtime/runtime_mock_engine.c",
             root);
    snprintf(so, sizeof(so), "%s/libweft-engine.so", tmpdir);
    snprintf(bin, sizeof(bin), "%s/%s", tmpdir, tag);
    if (mock_compile_shared(src, so, "") != 0 ||
        mock_copy_file("/proc/self/exe", bin) != 0) {
        mock_remove_tree(tmpdir);
        return -1;
    }
    fflush(NULL);
    {
        pid_t pid = fork();
        if (pid < 0) {
            mock_remove_tree(tmpdir);
            return -1;
        }
        if (pid == 0) {
            setenv("WEFT_RUNTIME_MOCK_DIR", tmpdir, 1);
            execl(bin, bin, (char *)NULL);
            _exit(127);
        }
        status = mock_wait_child(pid, 120000);
    }
    mock_remove_tree(tmpdir);
    if (status == -1 || status == -2) {
        *exit_code = 2;
        return 1;
    }
    if (WIFEXITED(status))
        *exit_code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status))
        *exit_code = 128 + WTERMSIG(status);
    else
        *exit_code = 2;
    return 1;
}

#endif /* WEFT_RUNTIME_MOCK_HARNESS_H */
