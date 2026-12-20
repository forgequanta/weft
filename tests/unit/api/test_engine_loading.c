/*
 * Deterministic engine loading tests (task 1.2).
 *
 * Verifies that libweft.so always loads libweft-engine.so from its own $ORIGIN
 * directory, ignoring host LD_LIBRARY_PATH/LD_PRELOAD, supports bare-soname
 * and relative-path loading, and rejects loading when the sibling engine is
 * missing even if a complete engine is reachable through LD_LIBRARY_PATH or
 * LD_PRELOAD. Child modes run in an exec'd self to control startup loader
 * environment variables.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <link.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "weft.h"

#include "../../fixtures/mock_engine/mock_engine_test_helpers.h"

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                            \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__,  \
                    #cond);                                                    \
        }                                                                      \
    } while (0)

typedef weft_ctx *(*load_fn_t)(const weft_config *);
typedef int (*unload_fn_t)(weft_ctx *);
typedef const char *(*dlerror_fn_t)(const weft_ctx *);

static char g_expected_engine_dir[PATH_MAX];
static int g_found_expected_engine;

static void dir_of(const char *path, char *out, size_t outcap)
{
    const char *slash = strrchr(path, '/');
    size_t len;

    if (slash == NULL) {
        snprintf(out, outcap, ".");
        return;
    }
    len = (size_t)(slash - path);
    if (len == 0) {
        snprintf(out, outcap, "/");
        return;
    }
    if (len >= outcap)
        len = outcap - 1;
    memcpy(out, path, len);
    out[len] = '\0';
}

static int find_engine_dir_cb(struct dl_phdr_info *info, size_t size,
                              void *data)
{
    char resolved[PATH_MAX];
    char dir[PATH_MAX];

    (void)size;
    (void)data;
    if (info->dlpi_name == NULL ||
        strstr(info->dlpi_name, "libweft-engine.so") == NULL)
        return 0;
    if (realpath(info->dlpi_name, resolved) == NULL)
        return 0;
    dir_of(resolved, dir, sizeof(dir));
    if (strcmp(dir, g_expected_engine_dir) == 0)
        g_found_expected_engine = 1;
    return 0;
}

static int run_child_mode(void)
{
    const char *mode = getenv("WEFT_ENGINE_LOAD_TEST_MODE");
    const char *libpath = getenv("WEFT_ENGINE_LOAD_TEST_LIB");
    const char *edir = getenv("WEFT_ENGINE_LOAD_TEST_DIR");
    void *lib;
    load_fn_t load_fn;
    unload_fn_t unload_fn;
    dlerror_fn_t error_fn;
    weft_ctx *w;
    const char *err;

    if (mode == NULL || libpath == NULL)
        return 126;
    alarm(30);
    lib = dlopen(libpath, RTLD_NOW | RTLD_LOCAL);
    if (lib == NULL) {
        fprintf(stderr, "engine_loading child: dlopen(%s) failed: %s\n",
                libpath, dlerror());
        return 2;
    }
    load_fn = (load_fn_t)(uintptr_t)dlsym(lib, "weft_load");
    unload_fn = (unload_fn_t)(uintptr_t)dlsym(lib, "weft_unload");
    error_fn = (dlerror_fn_t)(uintptr_t)dlsym(lib, "weft_dlerror");
    if (load_fn == NULL || unload_fn == NULL || error_fn == NULL) {
        fprintf(stderr, "engine_loading child: missing libweft API symbols\n");
        dlclose(lib);
        return 3;
    }
    if (strcmp(mode, "success") == 0) {
        if (edir == NULL)
            return 4;
        if (realpath(edir, g_expected_engine_dir) == NULL)
            return 5;
        w = load_fn(NULL);
        if (w == NULL) {
            err = error_fn(NULL);
            fprintf(stderr,
                    "engine_loading child: weft_load failed: %s\n",
                    err ? err : "(no error)");
            dlclose(lib);
            return 6;
        }
        g_found_expected_engine = 0;
        dl_iterate_phdr(find_engine_dir_cb, NULL);
        if (!g_found_expected_engine) {
            fprintf(stderr,
                    "engine_loading child: expected sibling engine under %s "
                    "was not loaded\n",
                    g_expected_engine_dir);
            unload_fn(w);
            dlclose(lib);
            return 7;
        }
        if (unload_fn(w) != 0) {
            fprintf(stderr, "engine_loading child: weft_unload failed\n");
            dlclose(lib);
            return 8;
        }
    } else if (strcmp(mode, "expect_fail") == 0) {
        w = load_fn(NULL);
        if (w != NULL) {
            fprintf(stderr,
                    "engine_loading child: weft_load succeeded without a "
                    "sibling engine\n");
            unload_fn(w);
            dlclose(lib);
            return 9;
        }
        err = error_fn(NULL);
        if (err == NULL || err[0] == '\0') {
            fprintf(stderr,
                    "engine_loading child: missing sibling engine produced "
                    "no diagnostic\n");
            dlclose(lib);
            return 10;
        }
    } else {
        dlclose(lib);
        return 126;
    }
    dlclose(lib);
    return 0;
}

static int run_exec_child(const char *mode, const char *libpath,
                          const char *engine_dir, const char *library_path,
                          const char *preload, const char *chdir_path)
{
    pid_t pid = fork();
    int status;

    if (pid < 0)
        return -1;
    if (pid == 0) {
        setenv("WEFT_ENGINE_LOAD_TEST_MODE", mode, 1);
        setenv("WEFT_ENGINE_LOAD_TEST_LIB", libpath, 1);
        if (engine_dir != NULL)
            setenv("WEFT_ENGINE_LOAD_TEST_DIR", engine_dir, 1);
        else
            unsetenv("WEFT_ENGINE_LOAD_TEST_DIR");
        if (library_path != NULL)
            setenv("LD_LIBRARY_PATH", library_path, 1);
        else
            unsetenv("LD_LIBRARY_PATH");
        if (preload != NULL)
            setenv("LD_PRELOAD", preload, 1);
        else
            unsetenv("LD_PRELOAD");
        if (chdir_path != NULL && chdir(chdir_path) != 0)
            _exit(125);
        execl("/proc/self/exe", "weft-unit-engine-loading", (char *)NULL);
        _exit(127);
    }
    return mock_wait_child(pid, 30000);
}

static void report_status(const char *label, int status)
{
    if (status == -2) {
        fprintf(stderr, "engine_loading %s: child timed out\n", label);
    } else if (status < 0 || !mock_status_ok(status)) {
        if (status >= 0 && WIFSIGNALED(status))
            fprintf(stderr, "engine_loading %s: child died by signal %d\n",
                    label, WTERMSIG(status));
        else if (status >= 0 && WIFEXITED(status))
            fprintf(stderr, "engine_loading %s: child exited %d\n", label,
                    WEXITSTATUS(status));
    }
}

int main(void)
{
    char tmpdir[512];
    char good_dir[1200];
    char no_origin_dir[1200];
    char poison_dir[1200];
    char complete_dir[1200];
    char libweft_src[1024];
    char good_engine[1200];
    char poison_engine[1200];
    char complete_engine[1200];
    char dest[1200];
    char engine_src[1200];
    const char *root = mock_repo_root();
    int status;

    if (getenv("WEFT_ENGINE_LOAD_TEST_MODE") != NULL)
        return run_child_mode();

    if (!mock_make_tmpdir("weft_engine_loading", tmpdir, sizeof(tmpdir))) {
        fprintf(stderr, "engine_loading: cannot create temp dir\n");
        return 1;
    }
    snprintf(good_dir, sizeof(good_dir), "%s/good", tmpdir);
    snprintf(no_origin_dir, sizeof(no_origin_dir), "%s/no-origin", tmpdir);
    snprintf(poison_dir, sizeof(poison_dir), "%s/poison", tmpdir);
    snprintf(complete_dir, sizeof(complete_dir), "%s/complete", tmpdir);
    if (mkdir(good_dir, 0700) != 0 || mkdir(no_origin_dir, 0700) != 0 ||
        mkdir(poison_dir, 0700) != 0 || mkdir(complete_dir, 0700) != 0) {
        fprintf(stderr, "engine_loading: mkdir failed: %s\n", strerror(errno));
        mock_remove_tree(tmpdir);
        return 1;
    }
    if (!mock_find_build_file("libweft.so", libweft_src, sizeof(libweft_src))) {
        fprintf(stderr, "engine_loading: libweft.so not found\n");
        mock_remove_tree(tmpdir);
        return 1;
    }
    snprintf(good_engine, sizeof(good_engine), "%s/libweft-engine.so",
             good_dir);
    snprintf(poison_engine, sizeof(poison_engine), "%s/libweft-engine.so",
             poison_dir);
    snprintf(complete_engine, sizeof(complete_engine), "%s/libweft-engine.so",
             complete_dir);
    snprintf(engine_src, sizeof(engine_src),
             "%s/tests/fixtures/mock_engine/mock_engine.c", root);
    if (mock_compile_shared(engine_src, good_engine, "") != 0 ||
        mock_compile_shared(engine_src, poison_engine,
                            "-DMOCK_OMIT_CALL") != 0) {
        fprintf(stderr, "engine_loading: failed to compile mock engines\n");
        mock_remove_tree(tmpdir);
        return 1;
    }
    if (mock_copy_file(good_engine, complete_engine) != 0) {
        fprintf(stderr, "engine_loading: failed to copy complete engine\n");
        mock_remove_tree(tmpdir);
        return 1;
    }
    /* A sibling-less copy of libweft.so for the "must not search" scenarios. */
    snprintf(dest, sizeof(dest), "%s/libweft.so", good_dir);
    CHECK(mock_copy_file(libweft_src, dest) == 0);
    snprintf(dest, sizeof(dest), "%s/libweft.so", no_origin_dir);
    CHECK(mock_copy_file(libweft_src, dest) == 0);

    /* Sibling engine must win over an incomplete engine in LD_LIBRARY_PATH. */
    snprintf(dest, sizeof(dest), "%s/libweft.so", good_dir);
    status = run_exec_child("success", dest, good_dir, poison_dir, NULL, NULL);
    report_status("sibling over LD_LIBRARY_PATH", status);
    CHECK(mock_status_ok(status));

    /* LD_PRELOAD of a foreign engine must not replace the sibling engine. */
    status = run_exec_child("success", dest, good_dir, poison_dir,
                            poison_engine, NULL);
    report_status("sibling over LD_PRELOAD", status);
    CHECK(mock_status_ok(status));

    /* Bare-soname load resolves the engine from that library's directory. */
    status = run_exec_child("success", "libweft.so", good_dir, good_dir, NULL,
                            NULL);
    report_status("bare soname load", status);
    CHECK(mock_status_ok(status));

    /* Relative path with a slash resolves deterministically from the loaded
     * library's directory, not from an unrelated engine search path. */
    status = run_exec_child("success", "good/libweft.so", good_dir, NULL, NULL,
                            tmpdir);
    report_status("relative path load", status);
    CHECK(mock_status_ok(status));

    /* Missing sibling engine must fail even when LD_LIBRARY_PATH has one. */
    snprintf(dest, sizeof(dest), "%s/libweft.so", no_origin_dir);
    status = run_exec_child("expect_fail", dest, NULL, complete_dir, NULL,
                            NULL);
    report_status("missing sibling with LD_LIBRARY_PATH engine", status);
    CHECK(mock_status_ok(status));

    /* Missing sibling engine must fail even when LD_PRELOAD has one. */
    status = run_exec_child("expect_fail", dest, NULL, NULL, complete_engine,
                            NULL);
    report_status("missing sibling with LD_PRELOAD engine", status);
    CHECK(mock_status_ok(status));

    mock_remove_tree(tmpdir);
    if (g_failures) {
        fprintf(stderr, "engine_loading: %d/%d checks FAILED\n", g_failures,
                g_checks);
        return 1;
    }
    printf("engine_loading: all %d checks passed\n", g_checks);
    return 0;
}
