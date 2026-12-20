/*
 * Re-exec bootstrap and control binding for signal stress fixtures.
 *
 * Deterministic $ORIGIN engine loading requires libweft-engine.so beside the
 * test executable. This helper compiles signal_mock_engine.c into a temporary
 * directory, copies this test binary there, and re-executes it. The child
 * binds the mock control symbols from the loaded shared object.
 */
#ifndef WEFT_SIGNAL_MOCK_HARNESS_H
#define WEFT_SIGNAL_MOCK_HARNESS_H

#include "signal_mock_engine.h"
#include "../../fixtures/mock_engine/mock_engine_test_helpers.h"

static void (*g_mock_sig_reset_counters_fn)(void);
static int (*g_mock_sig_cleanup_calls_fn)(void);
static int (*g_mock_sig_handle_calls_fn)(void);
static int (*g_mock_sig_violation_fn)(void);
static mock_signal_engine_state *(*g_mock_sig_state_fn)(void);

static int signal_mock_bind_controls(const char *dir)
{
    char path[1024];
    void *lib;

    snprintf(path, sizeof(path), "%s/libweft-engine.so", dir);
    lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!lib)
        return 0;
    g_mock_sig_reset_counters_fn =
        (void (*)(void))dlsym(lib, "mock_sig_reset_counters");
    g_mock_sig_cleanup_calls_fn =
        (int (*)(void))dlsym(lib, "mock_sig_cleanup_calls");
    g_mock_sig_handle_calls_fn =
        (int (*)(void))dlsym(lib, "mock_sig_handle_calls");
    g_mock_sig_violation_fn =
        (int (*)(void))dlsym(lib, "mock_sig_violation");
    g_mock_sig_state_fn =
        (mock_signal_engine_state * (*)(void)) dlsym(lib, "mock_sig_state");
    return g_mock_sig_reset_counters_fn && g_mock_sig_cleanup_calls_fn &&
           g_mock_sig_handle_calls_fn && g_mock_sig_violation_fn &&
           g_mock_sig_state_fn;
}

static inline void mock_sig_reset_counters(void)
{
    g_mock_sig_reset_counters_fn();
}

static inline int mock_sig_cleanup_calls(void)
{
    return g_mock_sig_cleanup_calls_fn();
}

static inline int mock_sig_handle_calls(void)
{
    return g_mock_sig_handle_calls_fn();
}

static inline int mock_sig_violation(void)
{
    return g_mock_sig_violation_fn();
}

static inline mock_signal_engine_state *mock_sig_state(void)
{
    return g_mock_sig_state_fn();
}

/* Returns 0 when the current process is the re-executed child and controls are
 * bound. Returns 1 when this parent already ran the child (*exit_code set) and
 * should terminate without running test bodies. Returns -1 on setup error. */
static int signal_mock_harness_reexec(const char *tag, int *exit_code)
{
    const char *dir_env = getenv("WEFT_SIGNAL_MOCK_DIR");
    char tmpdir[1024], src[1200], so[1200], bin[1200];
    char root[1024];
    int copy_status = 0;

    if (dir_env != NULL && dir_env[0] != '\0') {
        if (!signal_mock_bind_controls(dir_env))
            return -1;
        return 0;
    }
    if (!mock_make_tmpdir(tag, tmpdir, sizeof(tmpdir)))
        return -1;
    snprintf(root, sizeof(root), "%s", mock_repo_root());
    snprintf(src, sizeof(src), "%s/tests/stress/signal/signal_mock_engine.c",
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
            setenv("WEFT_SIGNAL_MOCK_DIR", tmpdir, 1);
            execl(bin, bin, (char *)NULL);
            _exit(127);
        }
        copy_status = mock_wait_child(pid, 120000);
    }
    mock_remove_tree(tmpdir);
    if (copy_status == -1 || copy_status == -2) {
        *exit_code = 2;
        return 1;
    }
    if (WIFEXITED(copy_status))
        *exit_code = WEXITSTATUS(copy_status);
    else if (WIFSIGNALED(copy_status))
        *exit_code = 128 + WTERMSIG(copy_status);
    else
        *exit_code = 2;
    return 1;
}

#endif /* WEFT_SIGNAL_MOCK_HARNESS_H */
