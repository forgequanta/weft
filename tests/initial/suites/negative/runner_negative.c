/*
 * Negative-path end-to-end host runner for Weft.
 *
 * Covers unknown symbols, missing libraries, invalid signatures, NULL/forged
 * handles, invalid configuration and reuses tests/initial/guest_basic.c.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "common.h"
#include "weft.h"

typedef int (*case_fn)(const char *guest_so);

static int count_open_fds(void)
{
    DIR *dir = opendir("/proc/self/fd");
    struct dirent *ent;
    int count = 0;

    if (dir == NULL) {
        return -1;
    }
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        count++;
    }
    closedir(dir);
    return count;
}

static int case_done(void)
{
    return weft_test_failures == 0 ? 0 : 1;
}

static void assert_error_nonempty(weft_ctx *w, const char *name)
{
    const char *err = weft_dlerror(w);
    ASSERT_NOT_NULL(err, name);
    if (err != NULL) {
        ASSERT_TRUE(err[0] != '\0', name);
    }
}

static int case_unknown_symbol(const char *guest_so)
{
    weft_ctx *w;
    void *h;
    void *sym;

    w = weft_load(NULL);
    ASSERT_NOT_NULL(w, "negative.unknown_symbol");
    if (w == NULL) {
        return case_done();
    }
    h = weft_dlopen(w, guest_so, RTLD_NOW);
    ASSERT_NOT_NULL(h, "negative.unknown_symbol");
    if (h == NULL) {
        assert_error_nonempty(w, "negative.unknown_symbol.dlopen_error");
        weft_unload(w);
        return case_done();
    }

    sym = weft_dlsym(w, h, "weft_no_such_symbol_xyz");
    ASSERT_NULL(sym, "negative.unknown_symbol.dlsym");
    assert_error_nonempty(w, "negative.unknown_symbol.dlsym_error");

    sym = weft_dlsym_with_signature(w, h, "weft_no_such_symbol_xyz", "iFii");
    ASSERT_NULL(sym, "negative.unknown_symbol.signature_dlsym");
    assert_error_nonempty(w, "negative.unknown_symbol.signature_error");

    ASSERT_EQ(weft_dlclose(w, h), WEFT_OK, "negative.unknown_symbol");
    ASSERT_EQ(weft_unload(w), WEFT_OK, "negative.unknown_symbol");
    return case_done();
}

static int case_missing_library(const char *guest_so)
{
    weft_ctx *w;
    void *h;

    (void)guest_so;
    w = weft_load(NULL);
    ASSERT_NOT_NULL(w, "negative.missing_library");
    if (w == NULL) {
        return case_done();
    }
    h = weft_dlopen(w, "/nonexistent/weft/definitely_missing.so", RTLD_NOW);
    ASSERT_NULL(h, "negative.missing_library");
    assert_error_nonempty(w, "negative.missing_library.error");
    ASSERT_EQ(weft_unload(w), WEFT_OK, "negative.missing_library");
    return case_done();
}

static int case_invalid_signature(const char *guest_so)
{
    weft_ctx *w;
    void *h;
    void *sym;

    w = weft_load(NULL);
    ASSERT_NOT_NULL(w, "negative.invalid_signature");
    if (w == NULL) {
        return case_done();
    }
    h = weft_dlopen(w, guest_so, RTLD_NOW);
    ASSERT_NOT_NULL(h, "negative.invalid_signature");
    if (h == NULL) {
        assert_error_nonempty(w, "negative.invalid_signature.dlopen_error");
        weft_unload(w);
        return case_done();
    }

    sym = weft_dlsym_with_signature(w, h, "add", "qFq");
    ASSERT_NULL(sym, "negative.invalid_signature.unknown_type");
    assert_error_nonempty(w, "negative.invalid_signature.unknown_type_error");

    sym = weft_dlsym_with_signature(w, h, "add", "F");
    ASSERT_NULL(sym, "negative.invalid_signature.missing_ret_and_args");
    assert_error_nonempty(w, "negative.invalid_signature.missing_error");

    sym = weft_dlsym_with_signature(w, h, "add", "iFii{");
    ASSERT_NULL(sym, "negative.invalid_signature.unclosed_brace");
    assert_error_nonempty(w, "negative.invalid_signature.unclosed_error");

    sym = weft_method_stub(w, "qFq", (const void *)(uintptr_t)0x1000);
    ASSERT_NULL(sym, "negative.invalid_signature.method_stub");
    assert_error_nonempty(w, "negative.invalid_signature.method_stub_error");

    ASSERT_EQ(weft_dlclose(w, h), WEFT_OK, "negative.invalid_signature");
    ASSERT_EQ(weft_unload(w), WEFT_OK, "negative.invalid_signature");
    return case_done();
}

static int case_null_arguments(const char *guest_so)
{
    weft_ctx *w;
    void *h;

    w = weft_load(NULL);
    ASSERT_NOT_NULL(w, "negative.null_arguments");
    if (w == NULL) {
        return case_done();
    }

    /* POSIX/NBL: dlopen(NULL or "") returns a pseudo-handle for the global
     * scope (see docs/api.md handle rules). */
    {
        void *global = weft_dlopen(w, NULL, RTLD_NOW);
        ASSERT_NOT_NULL(global, "negative.null_arguments.dlopen_null_global");
        if (global != NULL) {
            ASSERT_EQ(weft_dlclose(w, global), WEFT_OK,
                      "negative.null_arguments.dlclose_global");
        }
        global = weft_dlopen(w, "", RTLD_NOW);
        ASSERT_NOT_NULL(global, "negative.null_arguments.dlopen_empty_global");
        if (global != NULL) {
            ASSERT_EQ(weft_dlclose(w, global), WEFT_OK,
                      "negative.null_arguments.dlclose_empty_global");
        }
    }

    ASSERT_NULL(weft_dlopen(NULL, guest_so, RTLD_NOW),
                "negative.null_arguments.dlopen_ctx");

    h = weft_dlopen(w, guest_so, RTLD_NOW);
    ASSERT_NOT_NULL(h, "negative.null_arguments");
    if (h != NULL) {
        ASSERT_NULL(weft_dlsym(w, h, NULL), "negative.null_arguments.dlsym_name");
        assert_error_nonempty(w, "negative.null_arguments.dlsym_name_error");

        ASSERT_NULL(weft_dlsym_with_signature(w, h, "add", NULL),
                    "negative.null_arguments.signature");
        assert_error_nonempty(w, "negative.null_arguments.signature_error");

        ASSERT_NULL(weft_dlsym_with_signature(w, h, NULL, "iFii"),
                    "negative.null_arguments.dlsym_signature_name");
        assert_error_nonempty(w, "negative.null_arguments.dlsym_signature_name_error");

        /* A forged non-NULL handle is invalid; NULL is RTLD_DEFAULT. */
        ASSERT_NULL(weft_dlsym_with_signature(
                        w, (void *)(uintptr_t)0xdeadbeefcafef00dULL,
                        "add", "iFii"),
                    "negative.null_arguments.signature_handle");
        assert_error_nonempty(w, "negative.null_arguments.signature_handle_error");

        ASSERT_NE(weft_dlclose(w, NULL), WEFT_OK,
                  "negative.null_arguments.dlclose_null");
        ASSERT_EQ(weft_dlclose(w, h), WEFT_OK, "negative.null_arguments");
    }
    ASSERT_NE(weft_unload(NULL), WEFT_OK, "negative.null_arguments.unload_null");
    ASSERT_EQ(weft_unload(w), WEFT_OK, "negative.null_arguments");
    return case_done();
}

static void *forged_handle(void)
{
    return (void *)(uintptr_t)0xdeadbeefcafef00dULL;
}

static int case_bad_handles(const char *guest_so)
{
    weft_ctx *w;
    void *h;
    void *bad = forged_handle();
    struct link_map *lm = NULL;

    w = weft_load(NULL);
    ASSERT_NOT_NULL(w, "negative.bad_handles");
    if (w == NULL) {
        return case_done();
    }

    ASSERT_NE(weft_dlclose(w, bad), WEFT_OK, "negative.bad_handles.close_forged");
    ASSERT_NE(weft_dlclose(w, NULL), WEFT_OK, "negative.bad_handles.close_null");
    ASSERT_NE(weft_dlinfo(w, bad, RTLD_DI_LINKMAP, &lm), WEFT_OK,
              "negative.bad_handles.dlinfo_forged");
    ASSERT_NE(weft_dlinfo(w, NULL, RTLD_DI_LINKMAP, &lm), WEFT_OK,
              "negative.bad_handles.dlinfo_null");

    h = weft_dlopen(w, guest_so, RTLD_NOW);
    ASSERT_NOT_NULL(h, "negative.bad_handles");
    if (h != NULL) {
        ASSERT_EQ(weft_dlclose(w, h), WEFT_OK, "negative.bad_handles");
        /* Closed handle must be rejected afterwards. */
        ASSERT_NE(weft_dlclose(w, h), WEFT_OK, "negative.bad_handles.close_stale");
        ASSERT_NE(weft_dlinfo(w, h, RTLD_DI_LINKMAP, &lm), WEFT_OK,
                  "negative.bad_handles.dlinfo_stale");
        assert_error_nonempty(w, "negative.bad_handles.stale_error");
    }
    ASSERT_EQ(weft_unload(w), WEFT_OK, "negative.bad_handles");
    return case_done();
}

static int case_invalid_config(const char *guest_so)
{
    weft_config cfg;
    weft_ctx *w;
    const char *err;

    (void)guest_so;

    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.exit_policy = (weft_exit_policy)123;
    w = weft_load(&cfg);
    ASSERT_NULL(w, "negative.invalid_config.exit_policy");
    err = weft_dlerror(NULL);
    ASSERT_NOT_NULL(err, "negative.invalid_config.exit_policy_error");
    if (err != NULL) {
        ASSERT_TRUE(err[0] != '\0', "negative.invalid_config.exit_policy_error");
    }
    if (w != NULL) {
        weft_unload(w);
    }

    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.exit_policy = WEFT_EXIT_LINUX;
    cfg.dynarec = 99;
    w = weft_load(&cfg);
    ASSERT_NULL(w, "negative.invalid_config.dynarec");
    err = weft_dlerror(NULL);
    ASSERT_NOT_NULL(err, "negative.invalid_config.dynarec_error");
    if (err != NULL) {
        ASSERT_TRUE(err[0] != '\0', "negative.invalid_config.dynarec_error");
    }
    if (w != NULL) {
        weft_unload(w);
    }

    return case_done();
}

static int case_timeout_ms(void)
{
    const char *v = getenv("WEFT_CASE_TIMEOUT");
    if (v != NULL && v[0] != '\0') {
        char *end = NULL;
        long sec = strtol(v, &end, 10);
        if (end != NULL && *end == '\0' && sec > 0)
            return (int)(sec * 1000);
    }
    return 10000;
}

static int wait_child_timeout(pid_t pid, int *status, int timeout_ms,
                              int *timed_out)
{
    int elapsed = 0;
    *timed_out = 0;
    for (;;) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r == pid) {
            if (WIFSIGNALED(*status))
                (void)kill(-pid, SIGKILL);
            return 0;
        }
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (elapsed >= timeout_ms) {
            *timed_out = 1;
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, status, 0) < 0 && errno == EINTR)
                ;
            return 0;
        }
        usleep(10000);
        elapsed += 10;
    }
}

static int run_case(const char *name, case_fn fn, const char *guest_so, int no_fork)
{
    weft_test_failures = 0;

    if (no_fork) {
        int rc = fn(guest_so);
        if (rc == 0 && weft_test_failures == 0) {
            TEST_PASS(name);
            return 0;
        }
        if (weft_test_failures == 0) {
            TEST_FAIL(name, "case returned %d", rc);
        }
        return 1;
    }

    {
        int fds_before = count_open_fds();
        pid_t pid;
        int status = 0;
        int failed = 0;
        int fds_after;

        pid = fork();
        if (pid < 0) {
            TEST_FAIL(name, "fork failed: %s", strerror(errno));
            return 1;
        }
        if (pid == 0) {
            (void)setpgid(0, 0);
            int rc = fn(guest_so);
            fflush(stdout);
            _exit((rc == 0 && weft_test_failures == 0) ? 0 : 1);
        }
        (void)setpgid(pid, pid);
        {
            int timed_out = 0;
            int timeout_ms = case_timeout_ms();
            if (wait_child_timeout(pid, &status, timeout_ms, &timed_out) != 0) {
                TEST_FAIL(name, "waitpid failed: %s", strerror(errno));
                return 1;
            }
            if (timed_out) {
                TEST_FAIL(name, "child timed out after %dms", timeout_ms);
                return 1;
            }
        }
        fds_after = count_open_fds();
        if (!WIFEXITED(status)) {
            if (WIFSIGNALED(status)) {
                TEST_FAIL(name, "child terminated by signal %d", WTERMSIG(status));
            } else {
                TEST_FAIL(name, "child did not exit normally (status=0x%x)", status);
            }
            failed = 1;
        } else if (WEXITSTATUS(status) != 0) {
            TEST_FAIL(name, "child exited with code %d", WEXITSTATUS(status));
            failed = 1;
        }
        if (fds_after >= 0 && fds_before >= 0 && fds_after != fds_before) {
            TEST_FAIL(name, "runner fd count changed: before=%d after=%d",
                      fds_before, fds_after);
            failed = 1;
        }
        if (!failed) {
            TEST_PASS(name);
            return 0;
        }
        return 1;
    }
}

struct test_case {
    const char *name;
    case_fn fn;
};

int main(int argc, char **argv)
{
    static const struct test_case cases[] = {
        {"negative.unknown_symbol", case_unknown_symbol},
        {"negative.missing_library", case_missing_library},
        {"negative.invalid_signature", case_invalid_signature},
        {"negative.null_arguments", case_null_arguments},
        {"negative.bad_handles", case_bad_handles},
        {"negative.invalid_config", case_invalid_config},
    };
    const char *guest_so = NULL;
    int no_fork = 0;
    int i;
    int failed = 0;
    int total = 0;
    const char *env_no_fork;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-fork") == 0) {
            no_fork = 1;
        } else if (guest_so == NULL) {
            guest_so = argv[i];
        } else {
            fprintf(stderr, "[FAIL] negative: unexpected argument: %s\n", argv[i]);
            return 2;
        }
    }
    env_no_fork = getenv("WEFT_NO_FORK");
    if (env_no_fork != NULL && env_no_fork[0] != '\0' &&
        strcmp(env_no_fork, "0") != 0) {
        no_fork = 1;
    }
    if (guest_so == NULL) {
        fprintf(stderr, "[FAIL] negative: missing guest shared library path\n");
        return 2;
    }

    for (i = 0; i < (int)(sizeof(cases) / sizeof(cases[0])); i++) {
        total++;
        failed += run_case(cases[i].name, cases[i].fn, guest_so, no_fork);
    }

    printf("negative summary: %d/%d cases passed\n", total - failed, total);
    return failed == 0 ? 0 : 1;
}
